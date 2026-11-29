#include "presenter/renderer.hpp"
#include "presenter/output_effects.hpp"
#include "presenter/pose.hpp"
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <d3dcompiler.h>
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

namespace fw {
std::atomic<std::int64_t> g_present_entered{0};  // (see renderer.hpp)
namespace {
// HUD learning: a point changing this share of the screen or more is no HUD (a stopgap: EDF6's HUD 9-17%, its menus 86%).
constexpr double kHudRepeatShareCpu = 0.85;  // (the HUD detection's frame guard - the shaders' kHudRepeatShare, see hud_update)

const char kShaders[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst4 : register(u0);
RWTexture2D<float> dst1 : register(u0);
cbuffer C : register(b0) { uint2 size; uint marker; uint counter; uint extra; uint extra2; };  // (extra, extra2: the frame counter's - set_fps_counter, set_generated_row)

[numthreads(8, 8, 1)] void cs_color(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= size)) return;
    // (marker, counter: the source's size when it differs - motion vectors at output resolution over the render
    // grid: the matching position; 0: the same pixel)
    const uint2 source = uint2(marker, counter);
    const uint2 at = all(source > 0) ? min(uint2((float2(id.xy) + 0.5) * float2(source) / float2(size)), source - 1) : id.xy;
    dst4[id.xy] = src.Load(int3(at, 0));
}
[numthreads(8, 8, 1)] void cs_depth(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= size)) return;
    dst1[id.xy] = src.Load(int3(id.xy, 0)).x;
}
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
static const uint kFpsGlyph[29 * 7] = {  // 5x7, a row a value, the leftmost pixel the highest of 5 bits: 0-9, G A M E O U T, space, L X P R - + F W I H :
    14, 17, 19, 21, 25, 17, 14,  // '0'
    4, 12, 4, 4, 4, 4, 14,  // '1'
    14, 17, 1, 2, 4, 8, 31,  // '2'
    30, 1, 1, 14, 1, 1, 30,  // '3'
    2, 6, 10, 18, 31, 2, 2,  // '4'
    31, 16, 30, 1, 1, 17, 14,  // '5'
    6, 8, 16, 30, 17, 17, 14,  // '6'
    31, 1, 2, 4, 8, 8, 8,  // '7'
    14, 17, 17, 14, 17, 17, 14,  // '8'
    14, 17, 17, 15, 1, 2, 12,  // '9'
    14, 17, 16, 23, 17, 17, 15,  // 'G'
    14, 17, 17, 31, 17, 17, 17,  // 'A'
    17, 27, 21, 21, 17, 17, 17,  // 'M'
    31, 16, 16, 30, 16, 16, 31,  // 'E'
    14, 17, 17, 17, 17, 17, 14,  // 'O'
    17, 17, 17, 17, 17, 17, 14,  // 'U'
    31, 4, 4, 4, 4, 4, 4,  // 'T'
    0, 0, 0, 0, 0, 0, 0,  // ' '
    16, 16, 16, 16, 16, 16, 31,  // 'L'
    17, 17, 10, 4, 10, 17, 17,  // 'X'
    30, 17, 17, 30, 16, 16, 16,  // 'P'
    30, 17, 17, 30, 20, 18, 17,  // 'R'
    0, 0, 0, 31, 0, 0, 0,  // '-'
    0, 4, 4, 31, 4, 4, 0,  // '+'
    31, 16, 16, 30, 16, 16, 16,  // 'F'
    17, 17, 17, 21, 21, 21, 10,  // 'W'
    14, 4, 4, 4, 4, 4, 14,  // 'I'
    17, 17, 17, 31, 17, 17, 17,  // 'H'
    0, 12, 12, 0, 12, 12, 0  // ':'
};
// The frame counter (marker bits 4-6 the corner, 1-4; 7-8 the text's brightness; 9-18 the game's frames a second, 19-28 the
// refreshes shown; extra: bits 0-1 its size - 1, bit 2 the latency rows, bit 3 XPAR known, 4-13 FT (the game's frame time),
// 14-23 XPAR's size, 24 XPAR negative, 25 FT known; extra2: bit 0 the frame generation row, 1 its value known, 2-11 the
// frames a second with the game's frame generation, generated images included - see Renderer::set_fps_counter,
// set_latency_rows, set_generated_row): "GAME nnn" (then "WITH FG: nnn" while the game's frame generation runs) over
// "OUT  nnn" (and "FT   nnn" over "XPAR-nnn"), light grey with a one-pixel shadow and no box - out of sight unless looked at
// (user 2026-11-11: the first, boxed at 3x, was too big and too noticeable). 8 characters wide (12 with the frame generation
// row), 6 units a character and 9 a row, of size.y / 2160 px times its size (1 up to 4K at 1x: 5 x 7 px characters), 6 units
// from the corner.
uint fps_rows() { return 2u + (extra2 & 1u) + ((extra & 4u) ? 2u : 0u); }
uint fps_cols() { return (extra2 & 1u) ? 12u : 8u; }
uint fps_digit_glyph(uint value, uint place) {  // (place 0 hundreds, 1 tens, 2 ones; no leading zeros: space)
    const uint digit = place == 0u ? value / 100u : place == 1u ? (value / 10u) % 10u : value % 10u;
    return (place == 0u && value < 100u) || (place == 1u && value < 10u) ? 17u : digit;
}
bool fps_lit(int2 u, uint game, uint shown) {  // (u: units from the text's top-left)
    if (any(u < 0)) return false;
    const uint shown_row = uint(u.y) / 9u, col = uint(u.x) / 6u, gx = uint(u.x) % 6u, gy = uint(u.y) % 9u;
    if (shown_row >= fps_rows() || col >= fps_cols() || gx > 4u || gy > 6u) return false;
    // (row as laid out with every row on: 0 GAME, 1 WITH FG, 2 OUT, 3 FT, 4 XPAR)
    const uint row = shown_row == 0u || (extra2 & 1u) ? shown_row : shown_row + 1u;
    uint glyph = 17u;
    if (row == 1u) {
        // WITH FG: (blank number while not known)
        static const uint kWithFg[8] = {25u, 26u, 16u, 27u, 17u, 24u, 10u, 28u};
        if (col < 8u) glyph = kWithFg[col];
        else if (col >= 9u && (extra2 & 2u)) glyph = fps_digit_glyph((extra2 >> 2) & 1023u, col - 9u);
    } else if (col > 7u) {
        return false;
    } else if (row < 3u) {
        const uint value = row == 0u ? game : shown;
        if (col < 4u) glyph = row == 0u ? 10u + col : (col < 3u ? 14u + col : 17u);
        else if (col >= 5u) glyph = fps_digit_glyph(value, col - 5u);
    } else {
        // FT / XPAR (blank numbers while not known)
        static const uint kFt[4] = {24u, 16u, 17u, 17u}, kXpar[4] = {19u, 20u, 11u, 21u};
        const bool known = (extra & (row == 3u ? (1u << 25) : 8u)) != 0u;
        const uint value = row == 3u ? (extra >> 4) & 1023u : (extra >> 14) & 1023u;
        if (col < 4u) glyph = row == 3u ? kFt[col] : kXpar[col];
        else if (known) {
            if (col >= 5u) glyph = fps_digit_glyph(value, col - 5u);
            // (XPAR's sign right before its first digit; none at 0)
            const uint first = value >= 100u ? 5u : value >= 10u ? 6u : 7u;
            if (row == 4u && value > 0u && col + 1u == first) glyph = (extra & (1u << 24)) ? 22u : 23u;
        }
    }
    return ((kFpsGlyph[glyph * 7u + gy] >> (4u - gx)) & 1u) != 0u;
}
float4 fps_counter(int2 p, float4 c) {
    const uint corner = (marker >> 4) & 7u;
    if (corner == 0) return c;
    const int s = int(max(1u, size.y / 2160u) * ((extra & 3u) + 1u));
    const int2 box = int2(int(fps_cols()) * 6, int(fps_rows()) * 9 - 1) * s;  // (the text and its shadow one unit right and down)
    const int m = 6 * s;
    const int2 o = int2((corner == 2u || corner == 4u) ? int(size.x) - m - box.x : m, corner >= 3u ? int(size.y) - m - box.y : m);
    const int2 q = p - o;
    if (any(q < 0) || any(q >= box)) return c;
    const uint game = (marker >> 9) & 1023u, shown = (marker >> 19) & 1023u;
    const int2 u = int2(uint2(q) / uint(s));  // (q is not negative here)
    if (fps_lit(u, game, shown)) {
        const uint kind = (marker >> 7) & 3u;
        // (light grey, about 100-120 nits in HDR: PQ 0.5, scRGB 1.5 - 1.0 there is 80 nits)
        c.rgb = kind == 1u ? 0.5 : kind == 2u ? 1.5 : 0.8;
    } else if (fps_lit(u - 1, game, shown)) {
        c.rgb *= 0.25;  // (the shadow: legible on a bright sky)
    }
    return c;
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    // Scale to fit when the frame and the window differ in size (1:1 when they match, as usual).
    uint sw, sh;
    src.GetDimensions(sw, sh);
    const int2 sp = min(int2(pos.xy * float2(sw, sh) / float2(size)), int2(sw, sh) - 1);
    float4 c = src.Load(int3(sp, 0));
    // Debug strip (top-left, 16 cells of 48x48 px): one white cell advances every presented frame,
    // the rest is green while warping / red while showing the original. Only exists in our output.
    const uint strip = marker & 3u;
    if (strip != 0 && p.y < 48 && p.x < 48 * 16) {
        const uint cell = uint(p.x) / 48;
        c = cell == (counter % 16) ? float4(1, 1, 1, 1) : (strip == 1 ? float4(0, 0.6, 0, 1) : float4(0.6, 0, 0, 1));
    }
    // A sequence recording (development, see SequenceRecorder): a red dot in the top-right corner while it records (marker
    // 4), amber and blinking while it is written out (8) - only in our output, never in the game's picture.
    if (marker & 12u) {
        const float r = max(10.0, float(size.y) / 90.0);
        const float d = length(pos.xy - float2(float(size.x) - 3.0 * r, 3.0 * r));
        const bool lit = (marker & 4u) || ((counter / 30u) & 1u) == 0;
        if (d < r * 1.25 && lit) c = d < r ? ((marker & 4u) ? float4(1, 0.05, 0.05, 1) : float4(1, 0.65, 0, 1)) : float4(0, 0, 0, 1);
    }
    c = fps_counter(p, c);
    return float4(c.rgb, 1);
}
)";

// Compute passes on the game's render-resolution grid (depth/motion size) and at output resolution;
// `rect` is the valid render region. Motion is stored towards the previous frame, like the game's.
const char kShadersX[] = R"(
cbuffer X : register(b0) {
    row_major float4x4 clip_to_prev;  // the game's clipToPrevClip (row vector: prev = clip * M)
    uint4 rect;                       // valid render region: x, y, w, h
    uint2 grid;                       // render texture size
    uint2 mv_size;                    // motion vector texture size
    uint2 out_size;                   // colour / output size
    float2 mv_scale;                  // game motion vector -> uv
    float alpha;                      // moving objects: game frames back towards the previous frame
    float threshold;                  // render px of own motion before a pixel counts as moving
    uint groups_x;                    // analyze: groups per row; reduce: total groups
    uint flags;                       // bit 0: mv_scale valid
};
// The game's picture for the HUD detections, on the scale their thresholds assume: values 0..1 roughly as bright as they
// look (SDR, HDR10 PQ). A linear scRGB picture (flag 32768, set for every pass while the game outputs scRGB: values up to
// 10-25, 1.0 = 80 nits) is encoded with the HDR10 curve (PQ) first - without it bright sky passed for HUD everywhere
// (Cyberpunk in scRGB: 40-58% of the screen "HUD", 2-13% in HDR10).
float3 seen(float3 c) {
    if (!(flags & 32768)) return c;
    const float3 l = pow(max(c, 0) * (80.0 / 10000.0), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * l) / (1.0 + 18.6875 * l), 78.84375);
}


Texture2D<float> depth_t : register(t0);
Texture2D<float2> motion_t : register(t1);
Texture2D<float4> analyze_flow_t : register(t2);  // (flag 2: XPAR's own motion, z = trusted)
RWTexture2D<float4> object_u : register(u0);        // xy: own motion (render px, to previous frame), z: depth, w: 1 moving, 2 attached to camera
RWStructuredBuffer<float4> partial_u : register(u1);
groupshared float4 gs_a[64], gs_b[64];
// A floor at p (reversed-Z depth): getting closer down the screen, evenly (a plane, not a bump or an edge), by at
// least 60% of its own depth value per screen height - the ground under a third-person camera looking down at it.
// An upright body facing the camera (a character) barely changes down the screen. k: render rows (~1/190 height).
bool floor_at(int2 p, int k) {
    const int2 lo = int2(rect.xy), hi = int2(rect.xy + rect.zw) - 1;
    const float a = depth_t.Load(int3(clamp(p - int2(0, k), lo, hi), 0));
    const float c = depth_t.Load(int3(clamp(p, lo, hi), 0));
    const float b = depth_t.Load(int3(clamp(p + int2(0, k), lo, hi), 0));
    const float slope = (b - a) / float(2 * k) * float(rect.w);
    return slope > 0 && slope > 0.6 * max(c, 1e-6) && abs(b - 2 * c + a) < 0.25 * abs(b - a);
}
[numthreads(8, 8, 1)] void cs_analyze(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 gid : SV_GroupID) {
    float4 a = 0, b = 0;
    if (all(id.xy < grid)) {
        float4 o = 0;
        if (all(id.xy >= rect.xy) && all(id.xy < rect.xy + rect.zw)) {
            const float2 uv = (float2(id.xy - rect.xy) + 0.5) / float2(rect.zw);
            const float d = depth_t.Load(int3(id.xy, 0));
            // (nearness, as reversed-Z gives it - near / distance - from either kind of depth: with standard depth 1 - d is that,
            // closely for any far plane well past the near one, exactly for an infinite one. The rules below were reversed-Z only:
            // in a game with standard depth nothing was ever attached - Metro 2033 Redux's gun, a metre from the camera, was warped
            // as scenery that close, thrown hundreds of pixels by the camera's moving between frames)
            const float n = (flags & 16) ? d : 1.0 - d;
            const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev);
            const float2 cam = float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv;
            const float2 g = motion_t.Load(int3(min(id.xy, mv_size - 1), 0));
            // Behind where the camera was a frame ago (the camera moved back past it - only when moving backwards,
            // only for what is very close: the back of a first-person gun): no point of the scene can be seen now
            // and have been behind the camera then, so it moves with the camera - attached. (It had no camera motion
            // at all to compare with and was left unclassified: warped with the scenery, DOOM Eternal walking back.)
            if (prev.w <= 0 && all(abs(g) < 1e4))
                o = float4(0, 0, n, ((flags & 1) && n > 1.0 / 4096.0) ? 2 : 0);
            if (prev.w > 0 && all(abs(g) < 1e4)) {
                const float2 own = (g * mv_scale - cam) * float2(rect.zw);
                const float2 cam_px = cam * float2(rect.zw);
                const float limit = max(threshold, 0.15 * length(cam_px));  // camera-model error grows with camera speed
                // XPAR's own motion (flag 2), estimated from the picture: only where it is trusted can a pixel be
                // seen moving on its own. Elsewhere (flat or dark areas, a soft TAA picture) the motion is filled
                // in from around it and its error would pass for movement: up to a quarter of the picture, warped
                // along with that error, shook (RE2 with TAA).
                bool trusted = true;
                if (flags & 2) trusted = analyze_flow_t.Load(int3(min(uint2((float2(id.xy) + 0.5) * float2(out_size) / float2(grid)), out_size - 1), 0)).z > 0.5;
                const bool moving = (flags & 1) && trusted && dot(own, own) > limit * limit;
                // Attached to the camera (first-person weapon, hands): close to the camera and moving in a way the
                // camera motion does not explain - stuck to the screen while the world moves under it, or mid
                // animation (aiming in/out while walking). Nearby walls move exactly as the camera predicts.
                // Only near the camera (reversed-Z: d = near / distance, so d > 1/64 means closer than 64x the
                // near plane): the sky and distant scenery often have motion vectors that ignore the camera too.
                // Near the camera the same threshold as "moving": with a separate, higher one, the band of a
                // weapon whose motion vectors differ from the camera model by between the two (DOOM Eternal:
                // an oval over the gun) was neither kept still nor warped as scenery.
                // Further out (up to 4096x the near plane: a third-person character a few metres away) only what
                // is stuck to the screen while the camera clearly moves - objects moving on their own (cars,
                // people) do not do that, and they must keep warping. The near rule can be switched off (flag
                // 64): with an estimated camera the nearby floor can miss the camera model while strafing.
                const float2 screen_px = g * mv_scale * float2(rect.zw);
                // The camera's turn alone here (its motion at infinite distance).
                const float4 far = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, (flags & 16) ? 0.0 : 1.0, 1), clip_to_prev);  // (infinitely far)
                const float2 turn_px = far.w > 0 ? (float2(far.x / far.w * 0.5 + 0.5, 0.5 - far.y / far.w * 0.5) - uv) * float2(rect.zw)
                                                 : float2(0, 0);
                // Part of the camera rig (flag 2048): what stays on screen because it moves with the camera, not because
                // the player keeps it there (a car or a person followed by turning the camera stays on screen too, and
                // must warp - held, it split from the scenery, worse still with XPAR frame generation). Two ways of being
                // carried by the camera: where the camera's motion at this spot comes mostly from its moving, not its
                // turning (walking with a third-person character: the scenery shifts by its distance), or where the turn
                // is cancelled at this distance (the centre an orbiting camera turns around: the character). A followed
                // object far from both stays on screen against a turn that is not cancelled there.
                const float cam_len = length(cam_px), turn_len = length(turn_px);
                const bool carried = !(flags & 2048) || length(cam_px - turn_px) >= 0.5 * cam_len;
                // (XPAR's own motion, flag 2: a camera estimated without any movement of its own here - the estimate found none,
                // with only distant scenery to measure it on - can not tell an orbit's centre from a followed object: what stays
                // on the screen while it turns is taken as the orbit's centre. Dark Souls: its character moved 3-32 px against a
                // turn of 40-426 and was never held - warped with the turn, it snapped back every frame)
                const bool unmoved = (flags & 2) && length(cam_px - turn_px) < 0.05 * turn_len;
                const bool orbit_centre = !(flags & 2048) || cam_len < 0.5 * turn_len || unmoved;
                // Still compared with the turn alone (flag 128, on by default): a camera orbiting a third-person
                // character keeps it nearly still on screen. The camera model includes the orbit, so the
                // character follows it and the rule above does not hold it - but the warp turns the view
                // around the camera and would swing it away until the next frame snaps it back. Hold what
                // moves under 20% of what the turn alone (the camera motion at infinite distance) moves.
                bool turn_still = false;
                if (flags & 128) {
                    turn_still = trusted && n > 1.0 / 4096.0 && turn_len >= 2.0 && length(screen_px) < 0.2 * turn_len && orbit_centre;
                    // Floor release (flag 512, debug test; alpha: the depth value of the orbit pivot, only set while turns
                    // are predicted around a measured pivot): the ground around the orbited character barely moves on
                    // screen either, but the warp moves it right now - not held when it is floor (two of three spots
                    // across agree) within half the pivot's distance.
                    if (turn_still && (flags & 512) && (flags & 16) && alpha > 0 && abs(1.0 / d - 1.0 / alpha) < 0.5 / alpha) {
                        const int k = max(2, int(round(float(rect.w) / 190.0)));
                        const int2 p = int2(id.xy);
                        const int votes = (floor_at(p, k) ? 1 : 0) + (floor_at(p - int2(k, 0), k) ? 1 : 0) + (floor_at(p + int2(k, 0), k) ? 1 : 0);
                        if (votes >= 2) turn_still = false;
                    }
                }
                // (near the camera - the first-person weapon and hands - the rig needs no proof. Stuck to the screen only
                // where the motion is known: XPAR's own estimate, filled in where the picture has no detail, can come out
                // near zero there - a dark floor or a flat wall was held, up to 29% of the screen in RE2)
                const bool attached = (flags & 1) &&
                                      ((!(flags & 64) && n > 1.0 / 64.0 && moving) ||
                                       (trusted && n > 1.0 / 4096.0 && cam_len >= 2.0 && length(screen_px) < 0.2 * cam_len &&
                                        (n > 1.0 / 64.0 || carried)) ||
                                       turn_still);
                o = float4(own, n, attached ? 2 : (moving ? 1 : 0));
                // (flag 4096 - set_mem_static, development: attached, and yet the camera's own motion here explains it - its own
                // motion within the limit, as "moving": 2.25, still attached for everything else. Under an orbit what is near
                // its centre - the orbited character standing, a beacon beside her - barely moves on screen and is held, yet
                // it stands still in the world: the background memory may take it in - see mem_static_held)
                if ((flags & 4096) && attached && dot(own, own) <= limit * limit) o.w = 2.25;
                // The scale fit only uses pixels whose motion vector points along the camera motion (either
                // sign per axis); attached or independently moving pixels would bias it.
                const float lg = length(g), lc = length(cam);
                const float c1 = abs(dot(g, cam)) / max(lg * lc, 1e-12), c2 = abs(dot(float2(g.x, -g.y), cam)) / max(lg * lc, 1e-12);
                a.w = 1; b.w = moving ? 1 : 0;  // pixel counts always
                if (max(c1, c2) > 0.95) {
                    a.xyz = float3(g.x * cam.x, g.x * g.x, cam.x * cam.x);
                    b.xyz = float3(g.y * cam.y, g.y * g.y, cam.y * cam.y);
                }
            }
        }
        object_u[id.xy] = o;
    }
    gs_a[gi] = a; gs_b[gi] = b;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (gi < s) { gs_a[gi] += gs_a[gi + s]; gs_b[gi] += gs_b[gi + s]; }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) { const uint g = gid.y * groups_x + gid.x; partial_u[g * 2] = gs_a[0]; partial_u[g * 2 + 1] = gs_b[0]; }
}

RWStructuredBuffer<float4> reduce_in_u : register(u0);
RWStructuredBuffer<float4> reduce_out_u : register(u1);
groupshared float4 rs_a[256], rs_b[256];
[numthreads(256, 1, 1)] void cs_reduce(uint gi : SV_GroupIndex) {
    float4 a = 0, b = 0;
    for (uint i = gi; i < groups_x; i += 256) { a += reduce_in_u[i * 2]; b += reduce_in_u[i * 2 + 1]; }
    rs_a[gi] = a; rs_b[gi] = b;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 128; s > 0; s >>= 1) {
        if (gi < s) { rs_a[gi] += rs_a[gi + s]; rs_b[gi] += rs_b[gi + s]; }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) { reduce_out_u[0] = rs_a[0]; reduce_out_u[1] = rs_b[0]; }
}


// The XPAR warp's passes share a second constant block (b1).
cbuffer W : register(b1) {
    row_major float4x4 wmat;  // cs_own_warp: the previous frame's clip -> the displayed camera's
    float4 wproj;             // the projection's depth terms (a, b, c, e): clip z = vz a + b, clip w = vz c + e
    float4 wh0, wh1;          // (claims made for an earlier refresh of this frame - see ow_claims_uv: the homography from
    float2 wh2;               // this refresh's NDC to theirs, rows h00 h01 h02 h10 / h11 h12 h20 h21 / h22; wh2.y 1 in use;
                              // wh2.y + 4: the "Whole pixels" setting - see ow_pick, ow_claims_kind)
float ow_wh2_base() { return wh2.y - 8.0 * floor((wh2.y + 0.5) / 8.0); }  // (wh2.y + 8 x code: the stretch limit's - see tether_limit_at)
float ow_claims_kind() { const float b = ow_wh2_base(); return b >= 3.5 ? b - 4.0 : b; }
};
// View distance (clip w) of a point from its stored depth, whichever way round depth is stored.
float view_w(float d) {
    const float den = d * wproj.z - wproj.x;
    if (abs(den) < 1e-20) return -1;
    const float vz = (wproj.y - d * wproj.w) / den;
    return vz * wproj.z + wproj.w;
}
// Nearer = larger, from the view distance (2^-16 .. 2^16 units, 32 steps per doubling).
float near_key(float d) {
    const float w = view_w(d);
    return w > 0 ? 1.0 + saturate((16.0 - log2(w)) / 32.0) * 1022.0 : 1.0;
}

// Frame generation (the game's own), once per game frame per generated image. Its
// depth: this frame's, moved back along the motion vectors to the image's moment (alpha: 0 the previous
// frame .. 1 this one): the point at q in the image is the one at p with p + (1 - alpha) motion(p) = q. Flag 1:
// the motion vector scale is known (otherwise this frame's depth as it is); flag 16: depth reversed (nearer = larger).
// Of the points the search visits, the one that lands nearest q; none within 4 pixels - scenery the frame has covered
// by then, beside something that moves differently (the held weapon) - the farthest visited. (The search's last point
// alone flipped between scenery and weapon there and often ended on the weapon: a band of scenery beside it with the
// weapon's depth, thrown aside by the warp - Cyberpunk DLSS FG 2x seq_4, the hand smeared; offline 58180 -> 2460
// such depth-grid pixels over 20 frames)
Texture2D<float> gd_depth_t : register(t0);
Texture2D<float2> gd_motion_t : register(t1);
RWTexture2D<float> gd_out_u : register(u0);
[numthreads(8, 8, 1)] void cs_gen_depth(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float z = gd_depth_t.Load(int3(id.xy, 0));
    if ((flags & 1) && all(id.xy >= rect.xy) && all(id.xy < rect.xy + rect.zw)) {
        const float2 size = float2(rect.zw);
        const float2 q = (float2(id.xy - rect.xy) + 0.5) / size;
        const int2 lo = int2(rect.xy), hi = int2(rect.xy + rect.zw) - 1;
        const bool reversed = (flags & 16) != 0;
        float2 uv = q;
        float best = 1e30, best_z = z, far_z = z;
        [unroll] for (int i = 0; i < 7; ++i) {
            const int2 at = clamp(lo + int2(floor(uv * size)), lo, hi);
            const float2 m = gd_motion_t.Load(int3(min(uint2(at), mv_size - 1), 0)) * mv_scale;
            const float d = gd_depth_t.Load(int3(at, 0));
            const float2 landed = (float2(at - lo) + 0.5) / size + (1.0 - alpha) * m;
            const float miss = length((landed - q) * size);
            if (miss < best) { best = miss; best_z = d; }
            far_z = reversed ? min(far_z, d) : max(far_z, d);
            uv = q - (1.0 - alpha) * m;
        }
        z = best <= 4.0 ? best_z : far_z;
    }
    gd_out_u[id.xy] = z;
}
// ...and, with the HUD-less picture and UI layer, the UI the image shows taken back out (the warp puts the
// frame's UI back over it): c = scene (1 - ui.a) + ui.rgb solved for the scene where the UI lets enough
// through, this frame's HUD-less picture where it covers it (blended in between).
Texture2D<float4> gu_ui_t : register(t0);
Texture2D<float4> gu_hudless_t : register(t1);
RWTexture2D<float4> gu_colour_u : register(u0);
[numthreads(8, 8, 1)] void cs_gen_unui(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float4 ui = gu_ui_t.Load(int3(id.xy, 0));
    if (all(ui == 0)) return;
    const float4 c = gu_colour_u[id.xy];
    const float3 under = gu_hudless_t.Load(int3(id.xy, 0)).rgb;
    const float3 scene = ui.a < 0.97 ? max((c.rgb - ui.rgb) / (1.0 - ui.a), 0.0) : under;
    gu_colour_u[id.xy] = float4(lerp(scene, under, saturate((ui.a - 0.5) / 0.45)), c.a);
}

// Moving objects, once per game frame before anything else: one object, one way of moving. The motion analysis
// tells pixel by pixel what moves with the camera (attached: kept still and moved along its own on-screen
// motion) and what moves on its own (moved in the world, then warped with the camera); a third-person
// character is often both - torso attached, legs and arms on their own - and the two ways disagree by the
// camera's motion, tearing it apart. So what moves on its own and touches something attached at about the same
// distance becomes attached too: jumps of 64, 32, ... 1 render px between pixels within 15% of each other's
// distance spread it over the whole object; the result goes back into the analysis, so the mask holds it too.
// Holding whole characters (option, rect.y 1 - see Renderer::hold_characters): the same spreading, but only into spots
// that have stayed in place on screen lately (t3, the score of cs_still: swinging limbs do, grass, walls and floor the
// character runs past do not - a different bit of them there every frame, moving with the camera), and spots that have
// stayed in place for several frames are attached themselves (seeds).
Texture2D<float4> oj_object_t : register(t0);
Texture2D<float> oj_kind_t : register(t1);
Texture2D<float> oj_depth_t : register(t2);
Texture2D<float> oj_still_t : register(t3);
RWTexture2D<float> oj_kind_u : register(u0);
[numthreads(8, 8, 1)] void cs_obj_join_init(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float k = oj_object_t.Load(int3(id.xy, 0)).w;
    if ((uint(rect.y) & 1) && oj_still_t.Load(int3(id.xy, 0)) >= 0.6) k = 2.0;
    oj_kind_u[id.xy] = k;
}
[numthreads(8, 8, 1)] void cs_obj_join(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float k = oj_kind_t.Load(int3(id.xy, 0));
    if (abs(k - 1.0) < 0.5 && (!(uint(rect.y) & 1) || oj_still_t.Load(int3(id.xy, 0)) >= 0.3)) {
        const float w = view_w(oj_depth_t.Load(int3(id.xy, 0)));
        const int step = int(rect.x);
        [unroll] for (int y = -1; y <= 1; ++y)
            [unroll] for (int x = -1; x <= 1; ++x) {
                const int2 q = clamp(int2(id.xy) + int2(x, y) * step, int2(0, 0), int2(grid) - 1);
                if (oj_kind_t.Load(int3(q, 0)) > 1.5 && w > 0 && abs(view_w(oj_depth_t.Load(int3(q, 0))) - w) <= 0.15 * w) k = 2.0;
            }
    }
    oj_kind_u[id.xy] = k;
}
// How much each spot of the screen has stayed in place lately while the camera moved (render px; 0..1, a quarter of the way
// towards this frame's verdict every frame the camera moves at least 2 px there; unchanged when it does not). This
// frame's verdict: on screen under half of what the camera's motion would move it, and held the way the motion analysis
// holds (near the camera, or carried by the camera's moving, or at the centre an orbit turns around - not an object
// followed by turning), where the motion is known (XPAR's own motion: its trusted spots). A character jittering a few
// pixels each frame - the camera following with lag, limbs swinging - stays in place this way; scenery passes by.
// rect: the depth region; flags 1 scale known, 2 own motion (t2: its trust, out_size its size), 8 start over,
// 16 depth inverted.
Texture2D<float4> st_object_t : register(t0);
Texture2D<float> st_depth_t : register(t1);
Texture2D<float4> st_flow_t : register(t2);
RWTexture2D<float> st_score_u : register(u0);
[numthreads(8, 8, 1)] void cs_still(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    const int2 pr = int2(rect.xy + id.xy);
    float s = (flags & 8) ? 0.0 : st_score_u[pr];
    const float4 o = st_object_t.Load(int3(pr, 0));
    const float d = st_depth_t.Load(int3(pr, 0));
    const float n = (flags & 16) ? d : 1.0 - d;  // (nearness, either kind of depth - see cs_analyze)
    const float2 uv = (float2(id.xy) + 0.5) / float2(rect.zw);
    const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev);
    const float4 far = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, (flags & 16) ? 0.0 : 1.0, 1), clip_to_prev);
    if ((flags & 1) && prev.w > 0 && far.w > 0 && n > 1.0 / 4096.0) {
        const float2 cam_px = (float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv) * float2(rect.zw);
        const float2 turn_px = (float2(far.x / far.w * 0.5 + 0.5, 0.5 - far.y / far.w * 0.5) - uv) * float2(rect.zw);
        const float cam_len = length(cam_px), turn_len = length(turn_px);
        if (cam_len >= 2.0) {
            bool trusted = true;
            if (flags & 2) trusted = st_flow_t.Load(int3(min(uint2((float2(pr) + 0.5) * float2(out_size) / float2(grid)), out_size - 1), 0)).z > 0.5;
            const bool rig = n > 1.0 / 64.0 || length(cam_px - turn_px) >= 0.5 * cam_len || cam_len < 0.5 * turn_len;
            const float2 screen_px = o.xy + cam_px;  // (o.xy: its own motion against the camera's, cs_analyze)
            const bool still = trusted && rig && any(o != 0) && length(screen_px) < 0.5 * cam_len;
            s = lerp(s, still ? 1.0 : 0.0, 0.25);
        }
    }
    st_score_u[pr] = s;
}
// The character/weapon by how much of the camera's turn each spot follows (Settings::follow_share, Renderer::follow_share):
// 1 the scenery, 0 what the camera carries (the third-person character it orbits or follows, the first-person weapon), in
// between what partly does (the ground around an orbited character). The least-squares fit of a spot's motion on screen
// against the turn's there over its recent frames, carried along with the spot (back along its motion to where it was a
// frame ago), this frame's added, capped by information, not time: a character on screen while the camera rests keeps its
// share until the camera turns again. The warp moves each spot by its share of the warp's motion (ow_lands): no
// held/not-held edge for the character to split along.
// Two shares (Settings::share_from_input, flag 32): how a spot follows the camera's turn in frames with input (I) and in
// frames without (X: a car's steering, a camera turning by itself) - each frame's whole turn, the game's own, goes to one
// of the two (flag 64: it had input), so no model of the input is needed (measured against the model's turn instead, the
// shares were as wrong as the model: Cyberpunk's guns warped). The warp applies each share to its part of the predicted
// turn (a car's interior follows the mouse-look but not the steering). Least squares on the two: sums s.I, I.I, I.X, s.X,
// X.X (s: the spot's motion). Without it, against the camera's turn alone (X none, the rest's share = the turn's).
// Either way a frame counts less the more it disagrees with what the spot has followed so far (a gun's own animation while
// turning, its bob while walking).
// A frame counts less where the motion is mostly across the turn (one share: something moving on its own); not at all where
// the motion is unknown (XPAR's own motion: its untrusted spots), far away (the sky) or without a turn.
// flags: 1 scale known, 2 own motion (t2 its trust, out_size its size), 4 against the camera's whole motion (the warp turns
// around an orbit), 8 start over, 16 depth inverted, 32 two shares (above). Units: 1080p px.
// The scenery's shares are then taken by distance alone (bands of depth, see cs_share_bins): measured spot by spot they came
// out in blotches where the motion estimate has few confident spots (RE2: 19-34%), and each blotch moved by its own share -
// the scenery rippled while turning. Per spot the measurement only tells what the camera carries: under half of its band's
// share of the input's turn.
static const float kShareMax = 2000.0;   // (20 frames of a 10 px turn)
static const float kSharePrior = 20.0;   // (no measurement: the scenery's 1)
static const int kShareBins = 24;        // bands: half octaves of (reversed) depth, 1/4096 to 1
int share_bin(float d) { return int(floor((log2(max(d, 1e-9)) + 12.0) * 2.0)); }  // (< 0: farther - the sky)
// The sums of a spot: s.I, I.I, I.X, s.X, X.X, and for the camera's movement s.T, T.T (and the depth they were measured
// at), as half floats in a uint4.
// The camera's movement (T: its motion at the spot minus its turn's - walking, a car driving) has a share of its own: the
// warp moves each spot by its shares of the turn and of the movement apart (ow_lands_by) - the movement's at most the
// turn's (see share_measure_at: only what the turn does not explain teaches it). With one share for both, measured
// on the turn alone, what follows the turn but not the movement - a car's interior while looking around - was moved by the
// car's driving as if it were the scenery flying past (torn apart while the mouse moved, Cyberpunk), and a gun with a
// share of 0.2 left from before it was drawn by a fifth of the walking's shift at its distance (torn while walking until a
// turn taught it). T = 0 against the camera's whole motion (flag 4: the warp turns around an orbit, the movement with it).
struct ShareSums { float sI, II, IX, sX, XX, sT, TT; };
uint4 share_pack(ShareSums a, float depth) {
    return uint4(f32tof16(a.sI) | (f32tof16(a.II) << 16), f32tof16(a.IX) | (f32tof16(depth) << 16),
                 f32tof16(a.sX) | (f32tof16(a.XX) << 16), f32tof16(a.sT) | (f32tof16(a.TT) << 16));
}
ShareSums share_unpack(uint4 v, out float depth) {
    ShareSums a;
    a.sI = f16tof32(v.x & 0xFFFF); a.II = f16tof32(v.x >> 16);
    a.IX = f16tof32(v.y & 0xFFFF); depth = abs(f16tof32(v.y >> 16));
    a.sX = f16tof32(v.z & 0xFFFF); a.XX = f16tof32(v.z >> 16);
    a.sT = f16tof32(v.w & 0xFFFF); a.TT = f16tof32(v.w >> 16);
    return a;
}
ShareSums share_scaled(ShareSums a, float k) {
    a.sI *= k; a.II *= k; a.IX *= k; a.sX *= k; a.XX *= k; a.sT *= k; a.TT *= k;
    return a;
}
// What the spot is (the depth's sign, see share_measure_at): not scenery - attached to the camera or moving on its own.
bool share_own(uint4 v) { return (v.y >> 31) != 0; }
// (the spread's weight between two spots: one of each kind - a character and the floor at its distance - counts as little
// as a spot at another distance)
float share_kind_w(bool a, bool b) { return a == b ? 1.0 : 0.02; }
// (flag 2048: no split by kind - spots blend by distance alone, see set_share_spread)
float share_kind_wf(bool a, bool b) { return (flags & 2048) ? 1.0 : share_kind_w(a, b); }
// (flag 4096: only along one surface - what lies halfway between two spots must be at the distance of one of them: a gap
// showing something farther or nearer between them is a depth step, and the two do not blend across it. lm: the halfway
// spot's log2 depth, l0 / lq the two spots')
float share_path_w(float lm, float l0, float lq) {
    if (!(flags & 4096)) return 1.0;
    const float r = min(abs(lm - l0), abs(lm - lq));
    return exp(-r * r * 25.0);
}
// (capped by information: the turn's sums and the movement's each on their own)
ShareSums share_capped(ShareSums a) {
    const float info = a.II + a.XX, k = info > kShareMax ? kShareMax / info : 1.0;
    a.sI *= k; a.II *= k; a.IX *= k; a.sX *= k; a.XX *= k;
    const float kt = a.TT > kShareMax ? kShareMax / a.TT : 1.0;
    a.sT *= kt; a.TT *= kt;
    return a;
}
// The movement's share (the scenery's 1 unmeasured).
float share_moved(ShareSums a) { return (a.sT + kSharePrior) / (a.TT + kSharePrior); }
// The two shares from the sums, with a prior of `prior` towards the scenery's 1 for each (a spot or band not measured: 1)
// and - two shares - one towards the two being the same, a tenth of what is known: only frames that tell the input's turn
// from the rest set them apart (mouse-look alone, steering alone). Turning both ways at once - the mouse and a car's
// steering the same way - leaves the two parts in step, and the shares came out anywhere between them (0.3 to 1 across
// RE2's scenery in a replay with the input half of every turn).
float2 share_solve(ShareSums a, float prior, bool two) {
    const float same = two ? 0.1 * (a.II + a.XX) : 0.0;
    const float m00 = a.II + prior + same, m11 = a.XX + prior + same, m01 = a.IX - same;
    const float r0 = a.sI + prior, r1 = a.sX + prior;
    const float det = m00 * m11 - m01 * m01;
    if (det <= 1e-6) return float2(r0 / m00, r1 / m11);
    return float2((r0 * m11 - m01 * r1) / det, (m00 * r1 - m01 * r0) / det);
}
Texture2D<float4> sm_object_t : register(t0);
Texture2D<float> sm_depth_t : register(t1);
Texture2D<float4> sm_flow_t : register(t2);
Texture2D<uint4> sm_prev_t : register(t3);  // (the sums as they were, share_pack)
RWTexture2D<uint4> sm_acc_u : register(u0);
// This frame's sums per band (fixed point, 4 per px^2, signed - kept as uint, two's complement: [s * 24 + band] for the
// sums s.I, I.I, I.X, s.X, X.X - every second spot each way, each at most a 16 px turn's worth), gathered per group first.
// [120, 240): the bands' sums so far (floats, same order); [240, 264) their share of the input's turn, [264, 288) of the rest.
// [288, 300): diagnostics (flag 128, recorded diagnostics: share.csv) - near-camera spots (closer than 64x the near plane),
// every fourth each way: 0 with motion, 1 measured, 2 sum of turn^2, 3 of motion.turn, 4 and 5 the same weighted, 6 the
// weights x1000, 7 the spots' shares x250, 8 motion lengths x10, 9 turn lengths x10, 10 information, 11 motion over twice the turn
RWByteAddressBuffer sm_bins_u : register(u1);
groupshared int sm_bins_gs[5 * kShareBins];
groupshared int sm_diag_gs[12];
float share_band_so_far(int b) {  // (a band not measured yet: the scenery's 1)
    return asfloat(sm_bins_u.Load((120 + 24 + uint(b)) * 4)) > 0 ? asfloat(sm_bins_u.Load((240 + uint(b)) * 4)) : 1.0;
}
// Half resolution: one spot per 2x2 block of render pixels (cell c: the render pixel 2c of the rect, its sample), the
// shares put back together at render resolution by distance (cs_share_up) - the shares are smooth over ~3% of the screen
// anyway; at render resolution the passes cost ~0.9 ms per game frame at 1080p render (RE2).
uint2 share_cells() { return (rect.zw + 1) / 2; }
int2 share_sample(uint2 cell) { return int2(rect.xy) + int2(min(cell * 2, rect.zw - 1)); }
// (bilinear; p in render px of the rect. Only from where the same surface was - within ~40% of this spot's distance: a spot
// just uncovered from behind something nearer - the wall beside a gun or a character moving past it - took that one's sums
// and stayed partly with it, a trail beside its outline; with none, it starts over)
ShareSums sm_prev_at(float2 p, float depth, out float own) {
    const float2 q = clamp((p - 0.5) * 0.5, float2(0, 0), float2(share_cells()) - 1.001);
    const int2 i = int2(floor(q));
    const float2 f = q - floor(q);
    const float l = log2(max(depth, 1e-9));
    ShareSums sum = (ShareSums)0;
    float w = 0;
    own = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 o = int2(k & 1, k >> 1);
        float dz;
        const uint4 packed = sm_prev_t.Load(int3(i + o, 0));
        const ShareSums v = share_unpack(packed, dz);
        const float wk = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
        if (abs(log2(max(dz, 1e-9)) - l) < 0.5) {
            sum.sI += wk * v.sI; sum.II += wk * v.II; sum.IX += wk * v.IX; sum.sX += wk * v.sX; sum.XX += wk * v.XX;
            sum.sT += wk * v.sT; sum.TT += wk * v.TT;
            w += wk;
            own += share_own(packed) ? wk : 0.0;
        }
    }
    own = w > 1e-4 ? own / w : 0.0;
    if (w > 1e-4) return share_scaled(sum, 1.0 / w);
    return (ShareSums)0;
}
void share_measure_at(uint2 id);
[numthreads(8, 8, 1)] void cs_share_measure(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    for (uint k = gi; k < uint(5 * kShareBins); k += 64) sm_bins_gs[k] = 0;
    if (gi < 12) sm_diag_gs[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < share_cells())) share_measure_at(id.xy);
    GroupMemoryBarrierWithGroupSync();
    uint ignored;
    for (uint k2 = gi; k2 < uint(5 * kShareBins); k2 += 64)
        if (sm_bins_gs[k2] != 0) sm_bins_u.InterlockedAdd(k2 * 4, uint(sm_bins_gs[k2]), ignored);
    if ((flags & 128) && gi < 12 && sm_diag_gs[gi] != 0) sm_bins_u.InterlockedAdd((288 + gi) * 4, uint(sm_diag_gs[gi]), ignored);
}
void share_measure_at(uint2 id) {
    const int2 pr = share_sample(id);
    const float4 o = sm_object_t.Load(int3(pr, 0));
    const float raw_d = sm_depth_t.Load(int3(pr, 0));
    // (nearness from either kind of depth - see cs_analyze - for the bins, what is stored with the sums and the rules; the
    // depth as the game has it through the matrix. With standard depth nothing was measured: every share stayed at 1 -
    // Metro 2033 Redux's gun warped as scenery)
    const float d = (flags & 16) ? raw_d : 1.0 - raw_d;
    const float2 uv = (float2(pr - int2(rect.xy)) + 0.5) / float2(rect.zw);
    const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, raw_d, 1), clip_to_prev);
    const float4 far = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, (flags & 16) ? 0.0 : 1.0, 1), clip_to_prev);
    ShareSums acc = (ShareSums)0;
    float was_own = 0;
    bool told = false;  // (this frame tells scenery from the rest: a turn to measure)
    const bool diag = (flags & 128) && d > 1.0 / 64.0 && ((id.x | id.y) & 1) == 0 && prev.w > 0 && any(o != 0);
    if (diag) InterlockedAdd(sm_diag_gs[0], 1);
    if (prev.w > 0 && any(o != 0)) {
        const float2 cam_px = (float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv) * float2(rect.zw);
        const float2 screen_px = o.xy + cam_px;  // (o.xy: its own motion against the camera's, cs_analyze)
        if (!(flags & 8)) acc = sm_prev_at(float2(pr - int2(rect.xy)) + 0.5 + screen_px, d, was_own);
        if ((flags & 1) && far.w > 0 && d > 1.0 / 4096.0) {
            bool trusted = true;
            if (flags & 2) trusted = sm_flow_t.Load(int3(min(uint2((float2(pr) + 0.5) * float2(out_size) / float2(grid)), out_size - 1), 0)).z > 0.5;
            // (flag 1024: the projection changed since the frame before - a zoom, the field of view of aiming: points at infinity
            // move radially, so the zoom counts as turn, and what has a projection of its own - Cyberpunk's gun, drawn with its
            // own field of view - does not follow it. Measured against it, leaving aim while walking, the gun lost its hold
            // and tore into streaks of different shares: such a frame teaches it nothing - its share and kind stay as they were.
            // Only what the camera carries so far - under half of the turn: the scenery follows a zoom, the camera's matrix has
            // it. Frozen too - all of it, or all the analysis finds not scenery, 43% of Cyberpunk's screen - while Cyberpunk
            // changes its projection in 40% of the frames: the scenery's false edges +10%)
            const bool frozen = (flags & 1024) && share_solve(acc, kSharePrior, (flags & 32) != 0).x < 0.5;
            if (frozen) trusted = false;
            const float2 turn_px = (float2(far.x / far.w * 0.5 + 0.5, 0.5 - far.y / far.w * 0.5) - uv) * float2(rect.zw);
            // (two shares: the frame's whole turn is the input's - flag 64 - or the rest's)
            // (flag 256 - the game's own camera, set_share_whole: against the camera's whole motion here - its turn and its
            // movement, as the warp applies both with one share (flag 4 downstream) - except where that is under half of the
            // turn's: the centre an orbiting camera turns around, where the whole motion is near none and measures nothing -
            // there against the turn, as before. Against the turn alone everywhere, scenery took the camera's movement
            // across the turn into its share: 0.6 in the synthetic orbit, under 0.5 on half the screen while strafing with
            // little turn - the warp moved it by that much of the turn, seen scenery error x2..x4.6 against no share at all)
            // (flag 512, with the warp turning around a measured orbit - flag 4: the same at the orbit's centre. Against the
            // whole motion there too, the character the camera circles - its whole motion near none - measured nothing, kept
            // the prior's 1: scenery - not in the mask, taken into the background memory, moved by the orbit warp's motion at
            // its spot, so any error in the pivot moved it: Enshrouded's character juddered, and the memory's copies of her
            // edge filled the strips beside her arms - a floating outline. Orbit pivot Off: both gone)
            const bool centre_by_turn = length(cam_px) < 0.5 * length(turn_px);
            // (...only where the analysis finds no scenery - attached to the camera or moving on its own, o.w: at the pivot's
            // distance the floor too barely moves under an orbit, and measured against the turn there it was held as well -
            // 5-10x the held pixels, the recording's error +38..59%)
            // (the same with the orbit option off - flag 256, the turn around a pivot only measured: the wall at the pivot's distance
            // measured against the turn, its whole motion near none, came out 0.2-0.4 and carried - 70-90% of the screen for as long
            // as a turn lasted, true attached 6-20%. Kept out of the memory, which froze with the light of before - RE Requiem's
            // streaks behind Leon and the rifle, seq_2)
            const bool by_turn = centre_by_turn && o.w > 0.5;
            const bool whole_here = ((flags & 4) && !((flags & 512) && by_turn)) || ((flags & 256) && !by_turn);
            const float2 whole_px = whole_here ? cam_px : turn_px;
            const bool rest = (flags & 32) && !(flags & 64);
            const float unit = 1080.0 / float(rect.w);
            const float2 r = rest ? float2(0, 0) : whole_px * unit, x = rest ? whole_px * unit : float2(0, 0), s = screen_px * unit;
            const float rr = dot(r, r), xx = dot(x, x), all_r = rr + xx;
            told = all_r > 0.25 && !frozen;
            // The camera's movement here (its motion minus its turn's). Its share is learned only from the movement the turn
            // does not explain: what the turn's known shares leave of the spot's motion, against the part of the movement
            // across the frame's turn. An orbiting camera moves as it turns - the movement along the turn, collinear with it:
            // the two can not be told apart there, and learned freely the pair drifted apart (Elden Ring: the ground near the
            // camera at a turn's share of 0.6-0.9 instead of ~0.3, its movement's share in blotches of 0); such frames teach
            // it nothing, the turn's share keeps what it absorbs of the movement, as before. Walking or driving straight -
            // the movement alone - teaches it (a gun, a car's interior: 0).
            const float2 t = (flags & (4 | 256)) ? float2(0, 0) : (cam_px - turn_px) * unit;
            const float2 turn_w = r + x;
            const float ww = dot(turn_w, turn_w);
            const float2 t_across = ww > 0.25 ? t - turn_w * (dot(t, turn_w) / ww) : t;
            const float ta = dot(t_across, t_across), moved = share_moved(acc);
            if (trusted && ta > 0.25) {
                // (counting less the more it disagrees with what the spot has followed so far, as the turn's)
                const float2 known_t = share_solve(acc, kSharePrior, (flags & 32) != 0);
                const float2 rest_t = s - r * known_t.x - x * ((flags & 32) ? known_t.y : known_t.x);
                const float2 miss_t = rest_t - t_across * moved;
                const float ct = lerp(1.0, 1.0 / (1.0 + dot(miss_t, miss_t) / (0.25 * ta + 4.0)), acc.TT / (acc.TT + 200.0));
                acc.sT += ct * dot(rest_t, t_across); acc.TT += ct * ta;
            }
            if (trusted && all_r > 0.25) {
                // (how far this frame is from what the spot has followed so far, against the turns' size - counting less the
                // more the spot already knows: a gun bobbing 8-15 px while walking against a head-bob turn of 1.5 px taught it
                // to follow 1.5-2.3 times the turn, Cyberpunk; a gun's own animation while turning likewise)
                const float2 known = share_solve(acc, kSharePrior, (flags & 32) != 0);
                const float2 miss = s - r * known.x - x * ((flags & 32) ? known.y : known.x);
                const float known_info = acc.II + acc.XX;
                float c = lerp(1.0, 1.0 / (1.0 + dot(miss, miss) / (0.25 * all_r + 4.0)), known_info / (known_info + 200.0));
                if (!(flags & 32)) {
                    const float2 across = s - r * (dot(s, r) / rr);
                    c *= rr / (rr + 4.0 * dot(across, across));
                }
                ShareSums f;
                f.sI = dot(s, r); f.II = rr; f.IX = dot(r, x); f.sX = dot(s, x); f.XX = xx;
                acc.sI += c * f.sI; acc.II += c * f.II; acc.IX += c * f.IX; acc.sX += c * f.sX; acc.XX += c * f.XX;
                if (diag) {
                    const float cap = min(all_r, 1024.0), kq = cap / all_r, sd = clamp((f.sI + f.sX) * kq, -3.0 * cap, 3.0 * cap);
                    InterlockedAdd(sm_diag_gs[1], 1);
                    InterlockedAdd(sm_diag_gs[2], int(round(cap)));
                    InterlockedAdd(sm_diag_gs[3], int(round(sd)));
                    InterlockedAdd(sm_diag_gs[4], int(round(c * cap)));
                    InterlockedAdd(sm_diag_gs[5], int(round(c * sd)));
                    InterlockedAdd(sm_diag_gs[6], int(round(c * 1000.0)));
                    InterlockedAdd(sm_diag_gs[8], int(round(min(length(s), 200.0) * 10.0)));
                    InterlockedAdd(sm_diag_gs[9], int(round(sqrt(cap) * 10.0)));
                    if (dot(s, s) > 4.0 * all_r) InterlockedAdd(sm_diag_gs[11], 1);
                }
                // (into its band only if it follows at least half of the band's share of the input's turn so far: what the
                // camera carries - the character filling most of its own band - would take the band down with it, and the
                // grass around it too. And only scenery - what this frame's motion analysis finds the camera explains, o.w 0:
                // at a distance with nothing else, the band learned from what the camera carries itself - a first-person gun,
                // a car's interior - swung between 0.05 and 1 within a second, and the spots above half of it took its value:
                // the gun a patchwork of 0 and 0.13-0.5, the car's interior torn apart by distance, Cyberpunk)
                const int b = share_bin(d);
                const ShareSums spot = share_capped(acc);
                if (b >= 0 && b < kShareBins && o.w < 0.5 &&
                    share_solve(spot, kSharePrior, (flags & 32) != 0).x >= 0.5 * share_band_so_far(b)) {
                    // (each at most a 16 px turn's worth; the motion at most 3 turns: the products bounded, in 32 bits)
                    const float k = c * min(1.0, 256.0 / all_r);
                    const float lim = 3.0 * all_r * k;
                    InterlockedAdd(sm_bins_gs[0 * kShareBins + b], int(round(clamp(f.sI * k, -lim, lim) * 4.0)));
                    InterlockedAdd(sm_bins_gs[1 * kShareBins + b], int(round(f.II * k * 4.0)));
                    InterlockedAdd(sm_bins_gs[2 * kShareBins + b], int(round(f.IX * k * 4.0)));
                    InterlockedAdd(sm_bins_gs[3 * kShareBins + b], int(round(clamp(f.sX * k, -lim, lim) * 4.0)));
                    InterlockedAdd(sm_bins_gs[4 * kShareBins + b], int(round(f.XX * k * 4.0)));
                }
            }
        }
    } else if (o.w > 1.5) {
        acc.II = acc.XX = 0.5 * kShareMax;  // (behind where the camera was a frame ago: carried by it, see cs_analyze)
        acc.TT = kShareMax;
    }
    const float info = acc.II + acc.XX;
    acc = share_capped(acc);
    if (diag) {
        InterlockedAdd(sm_diag_gs[7], int(round(clamp(share_solve(acc, kSharePrior, (flags & 32) != 0).x, -4.0, 4.0) * 250.0)));
        InterlockedAdd(sm_diag_gs[10], int(round(min(info, kShareMax))));
    }
    // What the spot is, in the depth's sign: what this frame's analysis finds attached to the camera or moving on its own
    // (o.w; the bands leave it out too), or what it was where this frame can not tell - no turn: everything stands still
    // against the camera's motion. The spread keeps the two apart (share_kind_w): spread by distance alone, a character took
    // the floor's share where the floor beside it is at its distance - RE2's orbiting camera, the floor at Claire's distance
    // following 0.23 of the turn: her head against the far wall carried, from the waist down 0.24, torn at the border.
    const bool own = o.w > 0.5 || (!told && was_own > 0.5);
    sm_acc_u[id] = share_pack(acc, own ? -d : d);
}
// The bands, once per game frame: this frame's sums carried on (capped by information, as the spots'), their shares, this
// frame's cleared (layout: see sm_bins_u). flags 8: start over.
static const float kShareBinMax = 1.0e8, kShareBinPrior = 400.0;
RWByteAddressBuffer sbn_u : register(u0);
[numthreads(32, 1, 1)] void cs_share_bins(uint3 id : SV_DispatchThreadID) {
    if (id.x >= uint(kShareBins)) return;
    const uint b = id.x;
    if ((flags & 128) && b < 12) sbn_u.Store((288 + b) * 4, 0);  // (the diagnostics, copied out before: see follow_share)
    float v[5];
    float info = 0;
    [unroll] for (uint k = 0; k < 5; ++k) {
        const float now = float(int(sbn_u.Load((k * 24 + b) * 4))) / 4.0;
        v[k] = ((flags & 8) ? 0.0 : asfloat(sbn_u.Load((120 + k * 24 + b) * 4))) + now;
        sbn_u.Store((k * 24 + b) * 4, 0);
    }
    info = v[1] + v[4];
    const float scale = info > kShareBinMax ? kShareBinMax / info : 1.0;
    [unroll] for (uint k2 = 0; k2 < 5; ++k2) { v[k2] *= scale; sbn_u.Store((120 + k2 * 24 + b) * 4, asuint(v[k2])); }
    ShareSums a;
    a.sI = v[0]; a.II = v[1]; a.IX = v[2]; a.sX = v[3]; a.XX = v[4];
    const float2 sh = saturate(share_solve(a, kShareBinPrior, (flags & 32) != 0));
    sbn_u.Store((240 + b) * 4, asuint(sh.x));
    sbn_u.Store((264 + b) * 4, asuint(sh.y));
}
// ...spread over its surroundings at its own distance (two passes over the cells, across then down: 17 taps groups_x cells apart,
// Gaussian; neighbours nearer or farther count less and less - a fifth by ~20%): a character's spots come to one value,
// and spots the motion estimate missed take their surroundings'. Across (cs_share_blur): u0 s.I, I.I, I.X; u1 s.X, X.X,
// s.T, T.T. Down (cs_share_final) gives the shares (u1: the input's turn, the rest's, the movement's): the turn's their
// band's (u0, interpolated by distance; the sky's 1) where the spot follows most of it, none where it follows under a
// tenth (carried by the camera), in between what it measured (share_kept); the movement's the spot's own, 0 under 0.15,
// 1 over 0.45 (what the camera
// carries or the scenery).
// flags 4: against the camera's whole motion (the movement's share = the turn's); 16: depth inverted (otherwise nothing is
// measured: 1); 32 two shares (otherwise the rest's = the input's).
Texture2D<uint4> sb_packed_t : register(t0);
Texture2D<float> sb_depth_t : register(t1);
RWTexture2D<float4> sb_acc_u : register(u0);
RWTexture2D<float4> sb_acc2_u : register(u1);
[numthreads(8, 8, 1)] void cs_share_blur(uint3 id : SV_DispatchThreadID) {
    const uint2 cells = share_cells();
    if (any(id.xy >= cells)) return;
    float d0;
    const uint4 packed0 = sb_packed_t.Load(int3(id.xy, 0));
    share_unpack(packed0, d0);
    const bool own0 = share_own(packed0);
    const float l0 = log2(max(d0, 1e-9));
    ShareSums sum = (ShareSums)0;
    float wsum = 0;
    [unroll] for (int k = -8; k <= 8; ++k) {
        const int2 q = clamp(int2(id.xy) + int2(int(groups_x), 0) * k, int2(0, 0), int2(cells) - 1);
        float dz;
        const uint4 packed = sb_packed_t.Load(int3(q, 0));
        const ShareSums v = share_unpack(packed, dz);
        const float rel = log2(max(dz, 1e-9)) - l0;
        float g = exp(-float(k * k) / 32.0 - rel * rel * 25.0) * share_kind_wf(own0, share_own(packed));
        if ((flags & 4096) && abs(k) > 0) {
            float dm;
            share_unpack(sb_packed_t.Load(int3(clamp(int2(id.xy) + int2((int(groups_x) * k) / 2, 0), int2(0, 0), int2(cells) - 1), 0)), dm);
            g *= share_path_w(log2(max(dm, 1e-9)), l0, log2(max(dz, 1e-9)));
        }
        sum.sI += g * v.sI; sum.II += g * v.II; sum.IX += g * v.IX; sum.sX += g * v.sX; sum.XX += g * v.XX;
        sum.sT += g * v.sT; sum.TT += g * v.TT;
        wsum += g;
    }
    sum = share_scaled(sum, 1.0 / wsum);
    sb_acc_u[id.xy] = float4(sum.sI, sum.II, sum.IX, own0 ? -d0 : d0);  // (w: the cell's depth and kind, for the pass down)
    sb_acc2_u[id.xy] = float4(sum.sX, sum.XX, sum.sT, sum.TT);
}
// (a cell's depth and kind in one: the depth, negative where it is not scenery - share_own)
bool share_own_w(float w) { return (asuint(w) >> 31) != 0; }
Texture2D<float4> sf_acc_t : register(t0);
Texture2D<float4> sf_acc2_t : register(t2);
RWByteAddressBuffer sf_bins_u : register(u0);
RWTexture2D<float4> sf_half_u : register(u1);   // (per cell: held for the input's turn, for the rest's, for the movement; its depth)
RWTexture2D<unorm float4> sf_share_u : register(u1);  // (cs_share_up: the shares at render resolution)
float2 share_band(float d) {
    const float x = (log2(max(d, 1e-9)) + 12.0) * 2.0 - 0.5;  // (band centres at b + 0.5)
    if (x < -0.5) return float2(1, 1);
    const int b0 = clamp(int(floor(x)), 0, kShareBins - 1), b1 = min(b0 + 1, kShareBins - 1);
    const float2 v0 = float2(asfloat(sf_bins_u.Load((240 + uint(b0)) * 4)), asfloat(sf_bins_u.Load((264 + uint(b0)) * 4)));
    const float2 v1 = float2(asfloat(sf_bins_u.Load((240 + uint(b1)) * 4)), asfloat(sf_bins_u.Load((264 + uint(b1)) * 4)));
    return lerp(v0, v1, saturate(x - floor(x)));
}
float share_kept(float r) { return saturate(min(2.0 * (r - 0.1), max(r, 2.0 * r - 0.6))); }
[numthreads(8, 8, 1)] void cs_share_final(uint3 id : SV_DispatchThreadID) {
    const uint2 cells = share_cells();
    if (any(id.xy >= cells)) return;
    const float w0 = sf_acc_t.Load(int3(id.xy, 0)).w, d0 = abs(w0);
    const bool own0 = share_own_w(w0);
    const float l0 = log2(max(d0, 1e-9));
    float4 sum = 0, sum2 = 0;
    float wsum = 0, w_at = 0, w_char = 0;
    [unroll] for (int k = -8; k <= 8; ++k) {
        const int2 q = clamp(int2(id.xy) + int2(0, int(groups_x)) * k, int2(0, 0), int2(cells) - 1);
        const float4 t = sf_acc_t.Load(int3(q, 0));
        const float rel = log2(max(abs(t.w), 1e-9)) - l0;
        float g_at = exp(-float(k * k) / 32.0 - rel * rel * 25.0);  // (at its distance, any kind)
        if ((flags & 4096) && abs(k) > 0)
            g_at *= share_path_w(log2(max(abs(sf_acc_t.Load(int3(clamp(int2(id.xy) + int2(0, (int(groups_x) * k) / 2), int2(0, 0), int2(cells) - 1), 0)).w), 1e-9)),
                                 l0, log2(max(abs(t.w), 1e-9)));
        w_at += g_at;
        w_char += share_own_w(t.w) ? g_at : 0.0;
        const float g = g_at * share_kind_wf(own0, share_own_w(t.w));
        sum += g * t;
        sum2 += g * sf_acc2_t.Load(int3(q, 0));
        wsum += g;
    }
    ShareSums a;
    a.sI = sum.x / wsum; a.II = sum.y / wsum; a.IX = sum.z / wsum; a.sX = sum2.x / wsum; a.XX = sum2.y / wsum;
    a.sT = sum2.z / wsum; a.TT = sum2.w / wsum;
    const float2 spot = share_solve(a, kSharePrior, (flags & 32) != 0);
    float2 band = share_band(d0);
    if (!(flags & 32)) band.y = band.x;
    // (two shares: the rest's also held where its own says so - a car's interior follows the mouse-look, its band's 1, but
    // not the steering: held by the input's alone, the rest's took its band's 1 too and the steering moved the interior. Held
    // by its own alone, a character - frames without input rare, the rest's share near the prior's 1 - followed 0.3 of the
    // rest and of the movement, RE2: so held where either holds it)
    // (in between, what the spot measured: under 0.1 of its band's share none - carried, the prior's pull leaves a carried
    // thing a little over 0; from 0.2 to 0.6 its own share; over 0.8 its band's - the scenery, its own measurement only
    // ripples; no steeper than twice the measured anywhere. A ramp from 0 at 0.15 to the band at 0.45 stretched what one
    // thing measures across itself - a gun's sway, 0.2 here and 0.35 there - into 0.07 against 0.74 of the turn, and a
    // firmer cut between 0.35 and 0.5 put RE2's Claire on the edge: carried above the waist, the floor's below. Against the
    // real previous frame, replayed: Stalker 2's rifle 0.041 -> 0.035, Cyberpunk 2077's car 0.022 -> 0.020)
    // (flag 256: a character - what the analysis finds attached or moving on its own, or a cell mostly among such at its
    // distance - carried as one, none of the turn: measured spot by spot it came out in patches, 0 here and 0.3 there, and
    // the patches split apart whenever the camera turned. What it does beyond being carried - legs that go with the floor,
    // a gun's sway - is its own motion, carried on smoothly (cs_share_resid))
    const bool character = (flags & 256) && (own0 || w_char > 0.6 * w_at);
    const float kept = character ? 0.0 : share_kept(spot.x / max(band.x, 0.05));
    const float kept_rest = character ? 0.0 : (flags & 32) ? min(kept, share_kept(spot.y / max(band.y, 0.05))) : kept;
    sf_half_u[id.xy] = float4(kept, kept_rest, smoothstep(0.15, 0.45, share_moved(a)), w0);
}
// ...at render resolution: each pixel from the four cells around it, by their distance against its own (as the spread; none
// at its distance - a thin thing between cells: the nearest in distance), the bands by its own distance.
Texture2D<float4> su_half_t : register(t0);
Texture2D<float4> su_object_t : register(t3);  // (this frame's analysis: w the pixel's kind, as the cells')
Texture2D<float> su_att_t : register(t4);      // (flag 8192: how much of the last frames each pixel was attached - cs_att_hist)
// How much of the last frames each render pixel was found attached to the camera (flag 1 set: none before - start over): a
// running average, a fifth of each new frame. The attached rule (cs_share_up, flag 1024) by this frame's analysis alone
// flipped with it: at a turn's start RE Requiem's Leon was attached on ~230k px, then 5k, then 227k again within a few
// frames, and his share jumped between 0 and what it measured from one frame to the next - his edges flickered, lines on
// him (seq_1 at stride 1: character edge flicker at turn starts +10% over e89f586, +1% with the rule off). Averaged, a
// frame's flip moves him a little.
RWTexture2D<float> ah_u : register(u0);
[numthreads(8, 8, 1)] void cs_att_hist(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    const int2 pr = int2(rect.xy + id.xy);
    const float now = su_object_t.Load(int3(pr, 0)).w > 1.5 ? 1.0 : 0.0;
    ah_u[pr] = (flags & 1) ? now : lerp(ah_u[pr], now, 0.2);
}
[numthreads(8, 8, 1)] void cs_share_up(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    const int2 pr = int2(rect.xy + id.xy);
    const float d0 = (flags & 16) ? sb_depth_t.Load(int3(pr, 0)) : 1.0 - sb_depth_t.Load(int3(pr, 0));  // (nearness - see cs_analyze)
    const float l0 = log2(max(d0, 1e-9));
    const bool own0 = su_object_t.Load(int3(pr, 0)).w > 0.5;
    const uint2 cells = share_cells();
    const float2 u = clamp(float2(id.xy) * 0.5, float2(0, 0), float2(cells) - 1.001);
    const int2 i = int2(floor(u));
    const float2 f = u - floor(u);
    float3 kept = 0, nearest = 0;
    float wsum = 0, best = 1e9;
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 o = int2(k & 1, k >> 1);
        const float4 v = su_half_t.Load(int3(min(i + o, int2(cells) - 1), 0));
        const float rel = abs(log2(max(abs(v.w), 1e-9)) - l0);
        const float g = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y) * exp(-rel * rel * 25.0) * share_kind_wf(own0, share_own_w(v.w));
        kept += g * v.xyz; wsum += g;
        if (rel < best) { best = rel; nearest = v.xyz; }
    }
    // (none of the four at its distance: the nearest in distance of the 4 x 4 cells around - the cell of its own surface one
    // further along. Of the four alone, a gauntlet's corner pixel at its diagonal edge, every cell around it the floor's, took
    // the floor's share - 0.65 of the camera's motion at a hand's length from it, 9,962 px walking backwards, the floor dragged
    // after it: specks, DOOM seq_3 f110)
    // (...and none of those at its distance either - as the four's weights have it - no share measured on its own surface at
    // all: what this pixel's own analysis finds decides. Attached, it is carried - none of the turn, as the attached rule below:
    // a one pixel row of a gauntlet coming in at the screen's foot, no cell on it, took the floor's "all of its band" - all of
    // the camera's motion at a hand's length, 2,400 px walking backwards - DOOM seq_2 f80)
    if (wsum <= 1e-3) {
        [unroll] for (int k = 0; k < 16; ++k) {
            const int2 o = int2(k & 3, k >> 2) - 1;
            const float4 v = su_half_t.Load(int3(clamp(i + o, int2(0, 0), int2(cells) - 1), 0));
            const float rel = abs(log2(max(abs(v.w), 1e-9)) - l0);
            if (rel < best) { best = rel; nearest = v.xyz; }
        }
        if (exp(-best * best * 25.0) <= 1e-3 && su_object_t.Load(int3(pr, 0)).w > 1.5) nearest.xy = 0;
    }
    kept = wsum > 1e-3 ? kept / wsum : nearest;
    // (flag 1024: what this frame's analysis finds attached to the camera - it went where the camera took it - and its spot
    // measured following less than the scenery at its distance (kept under 0.75) follows none of the turn: one body carried as
    // one. Measured spot by spot, RE Requiem's Leon over the
    // shoulder came out 0.07 of the turn on his shoulder and back, about half the scenery's at his distance along his sleeve -
    // carried there by the mask's cut no longer - and nothing on the gun: the sleeve slid off the held gun and the scenery
    // showed through the crack, the sleeve went into the background memory as scenery. Not what moves on its own - a person
    // walking past turns with the world. The measured share has the last word: the analysis' attached alone took in the floor
    // around an orbited character - just past its near-camera distance, up to a third of the screen in the synthetic orbit -
    // and held it, scenery +6%; the floor follows its band's share, kept near 1. Only with the game's motion vectors: with
    // XPAR's own estimate the character's false edges grew by 5-9%, synthetic)
    // (flag 131072, development: the share it takes - its band's times its own - under the cut, not its own against its band. At
    // a first-person gun's distance nothing but what the camera carries: the band learned ~0.1 there, the gun following 0.06 of
    // the turn is "all of its band" - not ruled attached, not marked carried, warped as scenery by the strafe at hand's length:
    // Cyberpunk captures 10-11, strafing without turning)
    // (flag 262144 - set_share_scenery: what the analysis finds scenery, and neither attached nor moving now or in the last
    // frames (cs_att_hist), follows whatever was learned at the spot: a share left over on a flat wall - 0.2-0.4 next to 1 where
    // the rifle had just wiped it, RE Requiem seq_2 - moved the two sides apart and opened a strip at each step, filled from
    // the memory: the streaks)
    if ((flags & 262144) && !own0 && su_att_t.Load(int3(pr, 0)) < 0.5) kept = float3(1, 1, 1);
    const float ruled = (flags & 131072) ? share_band(d0).x * kept.x : kept.x;
    if ((flags & 1024) && ruled < ((flags & 32768) ? 0.3 : (flags & 16384) ? 0.5 : 0.75)) {  // (dev: 16384 / 32768 lower cuts)
        if (flags & 8192) kept.xy *= 1.0 - su_att_t.Load(int3(pr, 0));  // (by how much of the last frames it was attached - cs_att_hist)
        else if (su_object_t.Load(int3(pr, 0)).w > 1.5) kept.xy = 0;
    }
    float2 band = share_band(d0);
    if (!(flags & 32)) band.y = band.x;
    const float2 turned = band * kept.xy;
    // (the movement moves a spot by the turn's share - the input's, or the rest's with two shares - as before, at most: its
    // own share only ever lowers it, where walking or driving showed it does not follow)
    const float moved = (flags & 4) ? turned.y : min(turned.y, kept.z);
    // (w: the pixel's nearness, 32 steps per doubling of the distance as ow_near, halved - for the outline - plus 0.5 where
    // it follows under half of its band's share: carried by the camera, not scenery that follows little because the camera
    // orbits - see cs_mask)
    // (flag 64, with the warp turning around a measured orbit: carried also where the analysis finds it attached to the
    // camera - its share stays as measured. Under the orbit the character the camera circles measures the scenery's share:
    // its whole motion is near none, there is nothing to tell it by - and marked nowhere, none of what keeps characters out
    // of the scenery acted on it: the background memory took it in, and the area behind it a turn uncovers was filled with
    // a dark copy of its silhouette, its edge drawn round it, sliding with the scenery - Enshrouded seq_2, its outline
    // floating off it. With ow_beside_carried, replayed: false edges -3.6..-5.1%, error -0.6..-0.7%, the edge gone)
    const bool by_kind = (flags & 64) && ((flags & 8192) ? su_att_t.Load(int3(pr, 0)) >= 0.5 : su_object_t.Load(int3(pr, 0)).w > 1.5);
    const float x = d0;
    sf_share_u[pr] = float4(turned, moved, 0.5 * saturate((log2(max(x, 1e-12)) + 30.0) / 32.0) + (kept.x < 0.5 || by_kind ? 0.5 : 0.0));
}
// Seams blended (set_share_seam - the user's design, 2026-10-21): the shares the warp applies, after every cut (share_kept's
// floor, the attached rule) - spread once more along each surface, a little: where two parts of one body at about the same
// distance follow different shares - Leon's head lagging a turn's start, 0.3, beside his body, 0 - the shares ramp across
// the seam and the two meet in the middle, a gentle stretch, instead of one held and one moving with the gap between them
// filled from behind, a bright line across him. Not across a step in depth (rel: log2 of the distances' ratio): an outline
// against what is behind stays sharp, and what the turn uncovers there is filled from behind, as it should be. In two
// passes, across (flag 1 clear) then down (flag 1): 17 taps groups_x render px apart; w - the nearness and the carried
// flag - the pixel's own.
Texture2D<float4> ss_share_t : register(t0);
Texture2D<float> ss_depth_t : register(t1);
RWTexture2D<unorm float4> ss_out_u : register(u0);
[numthreads(8, 8, 1)] void cs_share_seam(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    const int2 pr = int2(rect.xy + id.xy), lo = int2(rect.xy), hi = int2(rect.xy + rect.zw) - 1;
    const int2 dir = (flags & 1) ? int2(0, 1) : int2(1, 0);
    const int step = int(max(groups_x, 1u));
    const float l0 = log2(max(ss_depth_t.Load(int3(pr, 0)), 1e-9));
    const float4 c0 = ss_share_t.Load(int3(pr, 0));
    float3 sum = 0;
    float wsum = 0;
    [unroll] for (int k = -8; k <= 8; ++k) {
        const int2 q = clamp(pr + dir * (k * step), lo, hi);
        const float rel = log2(max(ss_depth_t.Load(int3(q, 0)), 1e-9)) - l0;
        const float g = exp(-float(k * k) / 18.0 - rel * rel * 25.0);
        sum += g * ss_share_t.Load(int3(q, 0)).xyz;
        wsum += g;
    }
    ss_out_u[pr] = float4(sum / wsum, c0.w);
}
// ...and what each spot of a character does on its own (cs_share_resid, after cs_share_up): its motion this frame less what
// the shares the warp applies (kPShare: the input's turn, the rest's, the camera's movement) explain - render px towards the
// previous frame, per cell; z 1 where the analysis finds it not scenery (attached to the camera or moving on its own), w its
// depth. The warp carries it on past the frame (ow_own). Held by their share alone, a character walking or turning its body -
// RE2's Claire, Armored Core VI's machine - stayed where the game frame had it until the next one: the parts of it the shares
// moved apart from the rest, the gap where it had been filled with pieces of it.
// (a spot's motion on screen to the frame before, render px, by the game's vector itself - t5, mv_scale/mv_size set; 0 where the
// vector is unusable. Not the analysis' own motion plus the camera's again: near the plane the camera stood in a frame before -
// a first-person gun walking backwards - the camera's part runs into the thousands of px and the two cancel; the own motion kept
// in half floats lost the difference, or past 65504 px became infinite, and the gun carried on along it between game frames was
// shredded - DOOM seq_5 2026-11-15, blend mode)
Texture2D<float2> gv_motion_t : register(t5);
float2 game_px(int2 pr) {
    const float2 g = gv_motion_t.Load(int3(min(pr, int2(mv_size) - 1), 0));
    return all(abs(g) < 1e4) ? g * mv_scale * float2(rect.zw) : float2(0, 0);
}
// (...and the part of it the shares sh explain - what the warp moves the spot by: the turn and the camera's movement each by its
// share (flag 4: the whole motion by one). None where the spot was behind the camera a frame before - the warp moves none there
// either - and no term whose share is 0: the camera's part can be enormous there)
// (whether the spot was in front of the camera a frame before: behind it, where it was then means nothing to show it between
// frames - by its vector, grass a third-person camera backs into went 1000+ px a game frame, Returnal seq_2 2026-11-16)
// In front of the camera means past its near plane - the game's own clipping: depth 1 with the depth inverted (flag 16), 0
// otherwise. A point between the camera and its near plane is never drawn, so where the camera alone puts it there is not
// where it was: a gun at hand's length walking backwards - half of it behind the camera of the frame before, the other half
// between it and its near plane, where the camera's part runs into thousands of px - carried on by it, 3,400 px median, up to
// 70,000, and the solve dragged the whole gun 330 px off (DOOM seq_2 frame 56). Behind or in front of the near plane alike.
bool past_near(float4 c) { return c.w > 0 && ((flags & 16) ? c.z <= c.w : c.z >= 0); }
bool seen_before(float2 uv, float d) { return past_near(mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev)); }
float2 share_cam_px(float2 uv, float d, float4 sh) {
    const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev);
    const float4 far = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, (flags & 16) ? 0.0 : 1.0, 1), clip_to_prev);  // (infinitely far)
    if (!past_near(prev) || far.w <= 0) return float2(0, 0);
    const float2 cam_px = (float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv) * float2(rect.zw);
    const float2 turn_px = (float2(far.x / far.w * 0.5 + 0.5, 0.5 - far.y / far.w * 0.5) - uv) * float2(rect.zw);
    // (flag 4 and no share of the movement - what is at hand's length, cs_share_up: the warp turns it and moves it none, so
    // the turn alone. By the whole motion the gun's share of the turn took the camera's movement too - thousands of px there:
    // the gun's top smeared and the scenery round it given infinite motion, DOOM seq_1 2026-11-16)
    const float2 whole = (flags & 4) && sh.z > 0 ? cam_px : turn_px;
    const float2 t = (flags & 4) ? float2(0, 0) : cam_px - turn_px;
    const bool rest = (flags & 32) && !(flags & 64);
    const float s = rest ? sh.y : sh.x;
    const float2 r = (s > 0 ? whole * s : float2(0, 0)) + (sh.z > 0 ? t * sh.z : float2(0, 0));
    return all(abs(r) < 1e5) ? r : float2(0, 0);  // (never anything infinite: it spreads to what is around)
}
Texture2D<float4> sr_object_t : register(t0);
Texture2D<float> sr_depth_t : register(t1);
Texture2D<float4> sr_share_t : register(t2);
RWTexture2D<float4> sr_resid_u : register(u0);
[numthreads(8, 8, 1)] void cs_share_resid(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= share_cells())) return;
    const int2 pr = share_sample(id.xy);
    const float4 o = sr_object_t.Load(int3(pr, 0));
    const float d = sr_depth_t.Load(int3(pr, 0));
    // (flag 512: only where the share carries it, too - kPShare.w over 0.5: XPAR's own motion estimate marks scenery
    // edges moving during fast turns, and carried on they were shredded - RE2's desk)
    // (flag 65536 - set_objects_between with set_held_between: not the weapon and hands near the camera, which cs_gun_motion
    // shifts by their own vectors - gun_attached's rule: moved by both, they would go twice)
    const bool own = o.w > 0.5 && (!(flags & 512) || sr_share_t.Load(int3(pr, 0)).w >= 0.5) &&
                     !((flags & 65536) && o.w > 1.5 && o.z > 1.0 / 64.0);
    float2 resid = 0;
    if (own && (flags & 1)) {
        const float2 uv = (float2(pr - int2(rect.xy)) + 0.5) / float2(rect.zw);
        if (seen_before(uv, d)) resid = game_px(pr) - share_cam_px(uv, d, sr_share_t.Load(int3(pr, 0)));
    }
    sr_resid_u[id.xy] = float4(resid, own ? 1.0 : 0.0, d);
}
// ...then spread over the character's cells at about its own distance (cs_resid_blur: across, flag 1 down; 17 taps groups_x
// cells apart, Gaussian; only cells that are characters themselves): measured cell by cell, a body's parts were carried on
// by slightly different motions and pulled apart.
Texture2D<float4> rb_in_t : register(t0);
RWTexture2D<float4> rb_out_u : register(u0);
[numthreads(8, 8, 1)] void cs_resid_blur(uint3 id : SV_DispatchThreadID) {
    const uint2 cells = share_cells();
    if (any(id.xy >= cells)) return;
    const float4 c0 = rb_in_t.Load(int3(id.xy, 0));
    const int2 dir = (flags & 1) ? int2(0, 1) : int2(1, 0);
    const float l0 = log2(max(c0.w, 1e-9));
    float2 sum = 0;
    float wsum = 0, wall = 0;
    [unroll] for (int k = -8; k <= 8; ++k) {
        const int2 q = clamp(int2(id.xy) + dir * k * int(max(groups_x, 1u)), int2(0, 0), int2(cells) - 1);
        const float4 v = rb_in_t.Load(int3(q, 0));
        const float rel = log2(max(v.w, 1e-9)) - l0;
        const float g = exp(-float(k * k) / 32.0 - ((flags & 2) ? 0.0 : rel * rel * 25.0));  // (flag 2: at any distance)
        wall += g;
        if (v.z < 0.5) continue;
        sum += g * v.xy;
        wsum += g;
    }
    // (a cell the analysis took for scenery, among a character's at its distance - mostly theirs - is the character's too:
    // flat cloth it could not tell from the camera's motion this frame stayed behind while the rest of the body was carried
    // on, and the cracks filled with what is behind it - dark specks through Claire's jacket)
    if (c0.z < 0.5 && wsum <= 0.6 * wall) { rb_out_u[id.xy] = c0; return; }
    rb_out_u[id.xy] = float4(sum / max(wsum, 1e-6), 1.0, c0.w);
}
// ...and per rendered pixel (cs_own_up): how far it is carried on per game frame, render px - from the four cells around it,
// by their distance against its own, of a character only, faded in by how much of what is around at its distance is one
// (smoothstep 0.25-0.75 of the weight), the nearest in distance where none matches (a fold, a strand of hair, an arm before
// the body: carried on and left behind side by side, neighbours tore the body into specks). Once per game frame, for the
// warp's every refresh to read with one sample (ow_own): worked out there, every rendered pixel's four cells cost the warp a
// quarter more GPU time.
Texture2D<float4> ou_resid_t : register(t0);
Texture2D<float> ou_depth_t : register(t1);
RWTexture2D<float4> ou_move_u : register(u0);
// (flag 268435456 - set_pass_limits: each 8 x 8 group's tile, 1 if any of its pixels moves on its own - over 0.009 on either
// axis, a hair under the halo's 0.01 so that its half-float rounding can never tell otherwise - for the halo passes to skip
// where no mover is within their reach)
RWTexture2D<uint> ou_tiles_u : register(u1);
groupshared uint ou_moving;
float2 own_up_pixel(uint2 id);
[numthreads(8, 8, 1)] void cs_own_up(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (!(flags & 268435456u)) { if (all(id.xy < rect.zw)) own_up_pixel(id.xy); return; }
    if (gi == 0) ou_moving = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < rect.zw)) {
        if (any(abs(own_up_pixel(id.xy)) > 0.009)) InterlockedOr(ou_moving, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) ou_tiles_u[gid.xy] = ou_moving;
}
float2 own_up_pixel(uint2 id) {
    const int2 pr = int2(rect.xy + id.xy);
    const uint2 cells = share_cells();
    const float2 q = clamp(float2(id.xy) * 0.5, float2(0, 0), float2(cells) - 1.001);
    const int2 i = int2(floor(q));
    const float2 fq = q - floor(q);
    const float l0 = log2(max(ou_depth_t.Load(int3(pr, 0)), 1e-9));
    float2 sum = 0, nearest = 0;
    float w_own = 0, w_all = 0, best = 1e9, nearest_own = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 o = int2(k & 1, k >> 1);
        const float4 v = ou_resid_t.Load(int3(min(i + o, int2(cells) - 1), 0));
        const float rel = log2(max(v.w, 1e-9)) - l0;
        const float g = (o.x ? fq.x : 1.0 - fq.x) * (o.y ? fq.y : 1.0 - fq.y) * exp(-rel * rel * 25.0);
        w_all += g;
        if (v.z > 0.5) { sum += g * v.xy; w_own += g; }
        if (abs(rel) < best) { best = abs(rel); nearest = v.xy; nearest_own = v.z; }
    }
    float2 move = 0;
    if (w_all < 1e-3) move = -nearest * nearest_own;
    else move = -(sum / max(w_own, 1e-6)) * smoothstep(0.25, 0.75, w_own / w_all);
    ou_move_u[pr] = float4(move, 0, 0);
    return move;
}
// ...and, to show them between game frames (set_objects_between), around each thing that moves on its own (cs_own_halo_h, then
// _v; groups_x: the reach, rendered px): xy the motion of the mover a pixel belongs with, z how much of it the pixel takes, w 1
// on the mover itself. Shown part of a frame back the mover leaves a strip at its front: the scenery ahead of it - not what is
// clearly nearer, over 6 nearness steps - is stretched into it, the whole motion at its outline and none twice the motion away
// (half a pixel a pixel, the continuous warp's limit). Beside and behind it the scenery takes none - z 0 - and keeps the
// mover's motion only as where to look first (ow_between_guess): the mover covers it, the nearer of the two. In the blocks'
// solve instead the mover's motion jumped at its outline by 2-5 rendered px, the search from either side ended on either,
// row by row - a jagged outline - and the scenery around was dragged along in blocks (Cyberpunk, a walker at 30 fps).
Texture2D<float4> oh_in_t : register(t0);
Texture2D<float> oh_depth_t : register(t1);
Texture2D<float4> oh_object_t : register(t2);
Texture2D<float4> oh_share_t : register(t3);
RWTexture2D<float4> oh_out_u : register(u0);
float oh_near(int2 pr) {
    const float d = oh_depth_t.Load(int3(pr, 0));
    return 1.0 + saturate((log2(max((flags & 16) ? d : 1.0 - d, 1e-12)) + 30.0) / 32.0) * 1022.0;  // (ow_near)
}
// (each 8 x 8 group reads its rows' - _v: its columns' - strip once, reach to either side, into groupshared: every pixel read
// up to 2 x 64 + 1 texels of it from memory itself, its neighbours the same ones - 7 + 4.4 ms a game frame at 1440p, Metro's
// refreshes down to 80/s. The same values, the same comparisons in the same order: the same result, bit for bit)
static const int kHaloSide = 8 + 2 * 64 + 1;  // (one more: a strip's start in a different bank from the next's)
// (as halves, two to a uint: every value in it comes from a half-float texture - the nearness goes to one, so rounded the same -
// so the same bits, in half the groupshared memory: twice the groups at once on a GPU core)
groupshared uint2 oh_strip[8 * kHaloSide];
uint2 oh_pack(float4 e) { return uint2(f32tof16(e.x) | (f32tof16(e.y) << 16), f32tof16(e.z) | (f32tof16(e.w) << 16)); }
float4 oh_unpack(uint2 p) { return float4(f16tof32(p.x), f16tof32(p.x >> 16), f16tof32(p.y), f16tof32(p.y >> 16)); }
groupshared uint oh_any[8];  // (each strip: anything in it moving - none, the search finds nothing there: not run)
// (cs_own_halo_h keeps only what its search compares - each entry's twice its motion, a mover's; -1e30 none - and reads the
// one it ends on again: half the groupshared memory of the whole entries, twice the groups at once on a GPU core, and each of
// the search's 2 reach + 1 steps a single read with nothing to unpack. The search was nine tenths of the pass, the pass half
// of what the two frames' blend costs a game frame (DOOM). The same values - through the same halves - compared in the
// same order: the same result)
groupshared float oh_key[8 * kHaloSide];
// (flag 268435456 - set_pass_limits: cs_own_up's tiles, 1 where anything moves on its own. A group with none within its reach
// writes what it would have found - nothing: (0, 0, 1e4, 0) here, (0, 0, 0, 0) from _v - and stops before its strip is read)
Texture2D<uint> oh_tiles_t : register(t4);
groupshared uint oh_live;
bool oh_none_within(uint3 gid, uint gi, int reach, bool box) {
    if (gi == 0) oh_live = 0;
    GroupMemoryBarrierWithGroupSync();
    uint tw, th;
    oh_tiles_t.GetDimensions(tw, th);
    const int r = (reach + 7) / 8, side = 2 * r + 1, n = box ? side * side : side;
    for (int k = int(gi); k < n; k += 64) {
        const int2 t = int2(gid.xy) + int2(k % side - r, box ? k / side - r : 0);
        if (all(t >= 0) && all(t < int2(tw, th)) && oh_tiles_t.Load(int3(t, 0)) != 0) InterlockedOr(oh_live, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    return oh_live == 0;
}
[numthreads(8, 8, 1)] void cs_own_halo_h(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    const int reach = int(groups_x);
    const int side = 8 + 2 * reach;
    const int x0 = int(gid.x) * 8 - reach;
    bool skip = false;
    if (flags & 268435456u) skip = oh_none_within(gid, gi, reach, false);
    if (gi < 8) oh_any[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    // (xy the motion, z the nearness, w 1 where it moves - over 0.01 on either axis; outside the picture none)
    if (!skip) for (int i = int(gi); i < 8 * side; i += 64) {
        const int row = i / side, x = x0 + i % side, y = int(gid.y) * 8 + row;
        float4 e = float4(0, 0, 0, 0);
        if (x >= 0 && x < int(rect.z) && y < int(rect.w)) {
            const int2 q = int2(rect.xy) + int2(x, y);
            const float2 v = oh_in_t.Load(int3(q, 0)).xy;
            // (blended: a mover pixel by its own verdict - see below)
            if (any(abs(v) > 0.01)) { e = float4(v, 0, 1); oh_any[row] = 1; }
        }
        const float4 eh = oh_unpack(oh_pack(e));  // (as kept before: through the halves)
        oh_key[row * kHaloSide + i % side] = eh.w > 0.5 ? 2.0 * length(eh.xy) : -1e30;
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= rect.zw)) return;
    if (skip) { oh_out_u[int2(rect.xy + id.xy)] = float4(0, 0, 1e4, 0); return; }
    // (the mover in the row that reaches farthest past this pixel - twice its motion less the way to it: its motion, how far,
    // its nearness. The nearest instead, a foot swung past the standing leg lost the floor beside it to the leg's ankle, hardly
    // moving: its end cut off. A mover's own pixel keeps its own)
    float4 best = float4(0, 0, 1e4, 0);
    float most = -1e9;
    float2 own = oh_in_t.Load(int3(int2(rect.xy + id.xy), 0)).xy;
    if (any(abs(own) > 0.01)) {
        // (alpha 2 - the two frames blended: the pixel's own motion by the game's vector, as cs_share_resid has a cell's, where
        // the analysis has it moving - not the body's, spread over it. The frame before holds each limb where it was: shifted by
        // the body's motion, a leg slower than the body went too far and the frame before's leg stood beside it in the strip)
        if (alpha > 1.5 && (flags & 1)) {
            const int2 pr = int2(rect.xy + id.xy);
            const float4 o = oh_object_t.Load(int3(pr, 0));
            const float d = oh_depth_t.Load(int3(pr, 0));
            const float2 uv = (float2(id.xy) + 0.5) / float2(rect.zw);
            if (o.w > 0.5 && seen_before(uv, d)) {
                own = -(game_px(pr) - share_cam_px(uv, d, oh_share_t.Load(int3(pr, 0))));  // (see game_px)
                if (!any(abs(own) > 0.01)) own = float2(0.011, 0);  // (still a mover's pixel)
            }
        }
        oh_out_u[int2(rect.xy + id.xy)] = float4(own, 0, oh_near(int2(rect.xy + id.xy)));
        return;
    }
    const int base = int(gt.y) * kHaloSide + int(gt.x) + reach;
    int at = 0;
    bool found = false;
    if (oh_any[gt.y] != 0) [loop] for (int k = -reach; k <= reach; ++k) {
        const float m = oh_key[base + k] - abs(float(k));
        if (m > most) { most = m; at = k; found = true; }
    }
    if (found) {  // (the one it ended on, as kept before)
        const int2 q = int2(rect.xy) + int2(int(id.x) + at, int(id.y));
        const float4 e = oh_unpack(oh_pack(float4(oh_in_t.Load(int3(q, 0)).xy, oh_near(q), 1)));
        best = float4(e.xy, at, e.z);
    }
    oh_out_u[int2(rect.xy + id.xy)] = best;
}
[numthreads(8, 8, 1)] void cs_own_halo_v(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    const int reach = int(groups_x);
    const int side = 8 + 2 * reach;
    const int y0 = int(gid.y) * 8 - reach;
    // (its column strip holds _h's results, each from the movers within reach along its row: none within reach across and down)
    bool skip = false;
    if (flags & 268435456u) skip = oh_none_within(gid, gi, reach, true);
    if (gi < 8) oh_any[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    // (the column strip as cs_own_halo_h wrote it; outside the picture z 2e3 - over 1e3: no mover, as skipped before)
    if (!skip) for (int i = int(gi); i < 8 * side; i += 64) {
        const int col = i % 8, yi = i / 8, y = y0 + yi, x = int(gid.x) * 8 + col;  // (a row of the group's 8 columns at a time)
        float4 e = float4(0, 0, 2e3, 0);
        if (y >= 0 && y < int(rect.w) && x < int(rect.z)) e = oh_in_t.Load(int3(int2(rect.xy) + int2(x, y), 0));
        if (e.z <= 1e3) oh_any[col] = 1;
        oh_strip[col * kHaloSide + yi] = oh_pack(e);
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= rect.zw)) return;
    if (skip) { oh_out_u[int2(rect.xy + id.xy)] = float4(0, 0, 0, 0); return; }
    const int2 pr = int2(rect.xy + id.xy);
    const float4 here = oh_in_t.Load(int3(pr, 0));
    if (here.z == 0.0) { oh_out_u[pr] = float4(here.xy, 1, 1); return; }
    const float n0 = oh_near(pr);
    float2 v_take = 0, v_near = 0;
    float take = 0, most = -1e9;
    const int base = int(gt.x) * kHaloSide + int(gt.y) + reach;
    if (oh_any[gt.x] != 0) [loop] for (int k = -reach; k <= reach; ++k) {
        const float4 c = oh_unpack(oh_strip[base + k]);
        if (c.z > 1e3 || n0 > c.w + 6.0) continue;
        const float2 r = float2(c.z, k);  // (to the mover)
        const float dist = length(r), vl = max(length(c.xy), 1e-3);
        if (dist > float(reach)) continue;
        if (vl - dist > most) { most = vl - dist; v_near = c.xy; }  // (the one reaching farthest past here)
        if (alpha > 1.5) continue;  // (blended: v_near alone is used - see below)
        const float f = saturate(1.0 - dist / min(2.0 * vl, float(reach))) * smoothstep(0.0, 0.5, dot(-r, c.xy) / (dist * vl));
        if (f > take) { take = f; v_take = c.xy; }
    }
    // (alpha 2 - the two frames blended, ow_two_frames: nothing stretched - the strip the mover leaves comes from the frame before)
    if (alpha > 1.5) { oh_out_u[pr] = float4(v_near, 0, 0); return; }
    oh_out_u[pr] = take > 0 ? float4(v_take, take, 0) : float4(v_near, 0, 0);
}
// ...and, for the two frames blended (set_objects_between 2, ow_two_frames), where each rendered pixel was in the frame before
// (cs_to_prev): xy its whole motion to it, rendered px - the camera's by its depth and what the game's vectors have over it;
// z its nearness (ow_near), w 1 on what moves on its own (cs_own_halo_v's). Kept with the shown frame, and the frame before's
// beside it: a spot is blended with the frame before only where that shows the same surface.
Texture2D<float4> tp_object_t : register(t0);
Texture2D<float> tp_depth_t : register(t1);
Texture2D<float4> tp_own_t : register(t2);
RWTexture2D<float4> tp_out_u : register(u0);
// (2026-11-17: the camera's own error measured per frame - how far the game's vectors run off the camera's motion on
// the scenery (the analysis' verdict): fitted per axis, least squares, as a + b cam.x + c cam.y + d x + e y - the camera's
// motion and the place on the screen. Metro's estimated camera: mostly a constant sideways offset (-2.3 px, +4.5 px in a fast
// turn) and a few percent of scale; what the fit leaves is 0.2 px median, under 1 px at the 99th percentile. cs_fit_sums per
// 8x8 group of samples - one rendered pixel in 4 x 4: five numbers fitted from a quarter million or so, at a sixteenth of the cost
// (all of them: 3.1 ms a game frame at 1440p) - the 15 sums of the normal matrix and the 10 of the right-hand sides, 7 texels side
// by side - cs_fit_total the frame's, solved, into 3 texels: the 5 coefficients for x, then for y)
float fit_x5(float2 cam, float2 uv, uint k) {  // (the k-th term, scaled to about 1)
    return k == 0 ? 1.0 : k == 1 ? cam.x / 64.0 : k == 2 ? cam.y / 64.0 : k == 3 ? uv.x - 0.5 : uv.y - 0.5;
}
RWTexture2D<float4> fs_part_u : register(u0);
groupshared float fs_sum[64][27];
[numthreads(8, 8, 1)] void cs_fit_sums(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    float v[27];  // (and 25, 26: the squares of the gaps - what the fit leaves, see cs_fit_total)
    [unroll] for (uint z = 0; z < 27; ++z) v[z] = 0;
    const uint2 sp = id.xy * 4 + 1;  // (the sample's rendered pixel)
    if (all(sp < rect.zw)) {
        const int2 pr = int2(rect.xy + sp);
        const float4 o = tp_object_t.Load(int3(pr, 0));
        const float d = tp_depth_t.Load(int3(pr, 0));
        const float2 uv = (float2(sp) + 0.5) / float2(rect.zw);
        const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev);
        if (o.w < 0.5 && past_near(prev)) {
            const float2 cam = (float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv) * float2(rect.zw);
            const float2 r = game_px(pr) - cam;
            if (all(abs(r) < 64.0) && all(abs(cam) < 4096.0)) {
                float x[5];
                [unroll] for (uint a = 0; a < 5; ++a) x[a] = fit_x5(cam, uv, a);
                uint n = 0;
                [unroll] for (uint a2 = 0; a2 < 5; ++a2)
                    [unroll] for (uint b = a2; b < 5; ++b) v[n++] = x[a2] * x[b];
                [unroll] for (uint a3 = 0; a3 < 5; ++a3) { v[15 + a3] = x[a3] * r.x; v[20 + a3] = x[a3] * r.y; }
                v[25] = r.x * r.x; v[26] = r.y * r.y;
            }
        }
    }
    [unroll] for (uint z2 = 0; z2 < 27; ++z2) fs_sum[gi][z2] = v[z2];
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint k = 32; k > 0; k >>= 1) {
        if (gi < k) [unroll] for (uint z3 = 0; z3 < 27; ++z3) fs_sum[gi][z3] += fs_sum[gi + k][z3];
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0)
        [unroll] for (uint t = 0; t < 7; ++t)
            fs_part_u[uint2(gid.x * 7 + t, gid.y)] = float4(fs_sum[0][t * 4], fs_sum[0][t * 4 + 1], fs_sum[0][t * 4 + 2], t * 4 + 3 < 27 ? fs_sum[0][min(t * 4 + 3, 26u)] : 0);
}
Texture2D<float4> ft_part_t : register(t0);
RWTexture2D<float4> ft_out_u : register(u0);
groupshared float ft_sum[256][27];
[numthreads(256, 1, 1)] void cs_fit_total(uint gi : SV_GroupIndex) {
    const uint2 n = ((rect.zw + 3) / 4 + 7) / 8;  // (cs_fit_sums' groups)
    float v[27];
    [unroll] for (uint z = 0; z < 27; ++z) v[z] = 0;
    for (uint i = gi; i < n.x * n.y; i += 256) {
        const uint2 g = uint2(i % n.x, i / n.x);
        [unroll] for (uint t = 0; t < 7; ++t) {
            const float4 q = ft_part_t.Load(int3(g.x * 7 + t, g.y, 0));
            [unroll] for (uint c = 0; c < 4; ++c) v[min(t * 4 + c, 26u)] += t * 4 + c < 27 ? q[c] : 0.0;
        }
    }
    [unroll] for (uint z2 = 0; z2 < 27; ++z2) ft_sum[gi][z2] = v[z2];
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint k = 128; k > 0; k >>= 1) {
        if (gi < k) [unroll] for (uint z3 = 0; z3 < 27; ++z3) ft_sum[gi][z3] += ft_sum[gi + k][z3];
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi != 0) return;
    // (the normal equations, both axes at once: Gauss-Jordan with partial pivoting on [A | rx ry])
    float m[5][7];
    uint idx = 0;
    [unroll] for (uint a = 0; a < 5; ++a)
        [unroll] for (uint b = a; b < 5; ++b) { m[a][b] = ft_sum[0][idx]; m[b][a] = ft_sum[0][idx]; ++idx; }
    [unroll] for (uint a2 = 0; a2 < 5; ++a2) { m[a2][5] = ft_sum[0][15 + a2]; m[a2][6] = ft_sum[0][20 + a2]; }
    const float count = m[0][0];
    bool ok = count > 1000.0;
    [unroll] for (uint col = 0; col < 5; ++col) {
        uint piv = col;
        [unroll] for (uint row = col + 1; row < 5; ++row) if (abs(m[row][col]) > abs(m[piv][col])) piv = row;
        [unroll] for (uint e = 0; e < 7; ++e) { const float tmp = m[col][e]; m[col][e] = m[piv][e]; m[piv][e] = tmp; }
        const float p = m[col][col];
        if (abs(p) < 1e-6 * count) { ok = false; break; }
        [unroll] for (uint e2 = 0; e2 < 7; ++e2) m[col][e2] /= p;
        [unroll] for (uint row2 = 0; row2 < 5; ++row2)
            if (row2 != col) { const float f = m[row2][col]; [unroll] for (uint e3 = 0; e3 < 7; ++e3) m[row2][e3] -= f * m[col][e3]; }
    }
    // (what is left: the gap's spread before the fit and after it, rendered px - sum r^2 less the fitted part, coefficients
    // times the right-hand sides)
    float fx = 0, fy = 0;
    [unroll] for (uint a4 = 0; a4 < 5; ++a4) { fx += m[a4][5] * ft_sum[0][15 + a4]; fy += m[a4][6] * ft_sum[0][20 + a4]; }
    const float before = sqrt((ft_sum[0][25] + ft_sum[0][26]) / max(count, 1.0));
    const float after = sqrt(max(ft_sum[0][25] - fx + ft_sum[0][26] - fy, 0.0) / max(count, 1.0));
    ft_out_u[uint2(0, 0)] = ok ? float4(m[0][5], m[1][5], m[2][5], m[3][5]) : 0;
    ft_out_u[uint2(1, 0)] = ok ? float4(m[4][5], m[0][6], m[1][6], m[2][6]) : 0;
    ft_out_u[uint2(2, 0)] = float4(ok ? m[3][6] : 0, ok ? m[4][6] : 0, before, ok ? after : before);
}
// (the camera's error at a pixel, rendered px - see cs_fit_total)
float2 fit_error(Texture2D<float4> f, float2 cam, float2 uv) {
    const float4 t0 = f.Load(int3(0, 0, 0)), t1 = f.Load(int3(1, 0, 0)), t2 = f.Load(int3(2, 0, 0));
    const float cx[5] = {t0.x, t0.y, t0.z, t0.w, t1.x}, cy[5] = {t1.y, t1.z, t1.w, t2.x, t2.y};
    float2 e = 0;
    [unroll] for (uint k = 0; k < 5; ++k) { const float x = fit_x5(cam, uv, k); e += float2(cx[k], cy[k]) * x; }
    return e;
}
Texture2D<float4> tp_fit_t : register(t3);
Texture2D<float4> tp_share_t : register(t4);  // (the shares - see share_cam_px)
// (flag 268435456 - set_blend_near_movers, on by default since 2026-11-25: groups with nothing moving on its own within reach - cs_own_up's tiles, t6,
// groups_x the reach - mix in none of the frame before: the scenery's own small blends, where its vectors and the camera differ
// a little, left out)
Texture2D<uint> tp_tiles_t : register(t6);
groupshared uint tp_live;
[numthreads(8, 8, 1)] void cs_to_prev(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    bool quiet = false;
    if (flags & 268435456u) {
        if (gi == 0) tp_live = 0;
        GroupMemoryBarrierWithGroupSync();
        uint tw, th;
        tp_tiles_t.GetDimensions(tw, th);
        const int r = (int(groups_x) + 7) / 8, side = 2 * r + 1;
        for (int k = int(gi); k < side * side; k += 64) {
            const int2 t = int2(gid.xy) + int2(k % side - r, k / side - r);
            if (all(t >= 0) && all(t < int2(tw, th)) && tp_tiles_t.Load(int3(t, 0)) != 0) InterlockedOr(tp_live, 1u);
        }
        GroupMemoryBarrierWithGroupSync();
        quiet = tp_live == 0;
    }
    if (any(id.xy >= rect.zw)) return;
    const int2 pr = int2(rect.xy + id.xy);
    const float4 o = tp_object_t.Load(int3(pr, 0));
    const float d = tp_depth_t.Load(int3(pr, 0));
    const float2 uv = (float2(id.xy) + 0.5) / float2(rect.zw);
    const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev);
    float2 v = float2(0, 0);
    // (what the analysis has as scenery by the camera alone: its vector differs from the camera's motion by less than the
    // analysis' own limit, and the camera's is the one the whole warp goes by)
    // (what moves on its own: by the game's vector itself - see game_px)
    // (how much of the frame before is mixed in - see ow_two_frames: by the motion the camera does not explain, the game's
    // vector less the camera's motion at the pixel's depth, in rendered px - none at 0, all from one rendered pixel up: below
    // that, what shifting by it leaves wrong is under a pixel. Where the camera of the frame before did not see the spot, the
    // analysis' verdict)
    float blend = o.w > 0.5 && !quiet ? 1.0 : 0.0;
    if (past_near(prev)) {
        const float2 cam = (float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv) * float2(rect.zw);
        // (the camera's own error this frame - cs_fit_total, alpha 1 when measured: what the vectors of the scenery have over
        // the camera, fitted. The scenery's place in the frame before is the camera's motion with it - read 1-3 px off without
        // it in Metro; and what the camera does not explain is what is left over beyond the fit's own spread this frame)
        const float2 err = alpha > 0.5 ? fit_error(tp_fit_t, cam, uv) : float2(0, 0);
        const float spread = alpha > 0.5 ? tp_fit_t.Load(int3(2, 0, 0)).w : 0.0;
        v = o.w > 0.5 ? game_px(pr) : cam + err;
        // (explained by the camera: as the warp itself moves the spot - its share of the turn and of the movement, see share_cam_px.
        // The hands and weapon carried through a turn, a character the view follows: none of that is their own, the warp takes it
        // as without the blend; only what is left - a reload, a stride - is blended. By the world's camera alone a hand held
        // still through a turn had all of the turn as its own: blended in full, the outline's gaps filled from the frame before)
        const float2 expl = share_cam_px(uv, d, tp_share_t.Load(int3(pr, 0)));
        blend = quiet ? 0.0 : saturate(length(game_px(pr) - expl - err) - spread);
    }
    const float n = 1.0 + saturate((log2(max((flags & 16) ? d : 1.0 - d, 1e-12)) + 30.0) / 32.0) * 1022.0;  // (ow_near)
    // (w: a mover 0.51..1, anything else 0..0.49 - over 0.5 still says a mover; the rest of it the blend's weight, see
    // ow_two_frames)
    const bool mover = tp_own_t.Load(int3(pr, 0)).w > 0.5;
    tp_out_u[pr] = float4(v, n, mover ? 0.51 + 0.49 * blend : 0.49 * blend);
}
// ...and holes in it (cs_hold_fill): a spot not held, enclosed by held pixels at its own distance (within 15%) in at least
// 7 of 8 directions within 3% of the screen height (the frame's edge counts, a character cut off by it), before anything
// nearer or farther comes in the way, is part of what is held. Flat skin or cloth XPAR's own motion estimate cannot
// follow (RE2) left the character full of small holes that warped with the scenery: it fell apart into specks. The
// floor at its feet or a wall beside it touch it on one side only; what is seen between an arm and the body is farther.
// Into a kind texture (u0, 2 held), back into the analysis by cs_obj_join_final. rect.x: the step (render px), rect.y the
// steps.
static const int2 kHoldDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(1, -1), int2(-1, 1), int2(-1, -1)};
[numthreads(8, 8, 1)] void cs_hold_fill(uint3 id : SV_DispatchThreadID) {
    // (one thread per 2x2 block - holes are blobs, not single pixels: a quarter of the walks; the block's pixels at its
    // first one's distance are filled with it)
    const int2 b = int2(id.xy) * 2;
    if (any(b >= int2(grid))) return;
    const float4 o = oj_object_t.Load(int3(b, 0));
    const float w0 = view_w(oj_depth_t.Load(int3(b, 0)));
    bool fill = false;
    if (w0 > 0) {
        const int step = max(1, int(rect.x)), steps = int(rect.y);
        uint enclosed = 0, open = 0;
        [loop] for (uint i = 0; i < 8 && open < 2; ++i) {  // (two open directions: not enclosed - most spots stop here)
            const int2 dir = kHoldDirs[i];
            bool hit = false;
            [loop] for (int n = 1; n <= steps; ++n) {
                const int2 q = b + dir * (n * step);
                if (any(q < 0) || any(q >= int2(grid))) { hit = true; break; }
                const float wq = view_w(oj_depth_t.Load(int3(q, 0)));
                if (wq <= 0 || abs(wq - w0) > 0.15 * w0) break;
                if (oj_object_t.Load(int3(q, 0)).w > 1.5) { hit = true; break; }
            }
            if (hit) ++enclosed; else ++open;
        }
        fill = enclosed >= 7;
    }
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 p = b + int2(k & 1, k >> 1);
        if (any(p >= int2(grid))) continue;
        float kind = oj_object_t.Load(int3(p, 0)).w;
        if (fill && kind < 1.5) {
            const float wp = view_w(oj_depth_t.Load(int3(p, 0)));
            if (wp > 0 && abs(wp - w0) <= 0.15 * w0) kind = 2.0;
        }
        oj_kind_u[p] = kind;
    }
}
// Growing what is held along depth (hold_characters), only where XPAR's own motion estimate is not trusted - where the
// motion cannot tell (dark hair, a black gun stock: RE2 has no motion vectors): held spreads, one cell of half the
// render grid per pass, into such spots whose distance continues from a held neighbour's (within 15%: the same object -
// what is seen behind it is farther), never into the floor (it gets nearer evenly down the screen: the ground under the
// feet). As many passes as a tenth of the held area's size (rect.x passes; the area counted here, read back a few frames
// later). Games with motion vectors never come here: every pixel's motion is known.
// Cells of 2 * groups_x render px (out_size; groups_x 1: the half grid): x 1 held, 0 not held where the estimate is not
// trusted somewhere in the cell (growable), -1 not held and trusted; y depth (of the cell's held pixel if any, else its
// nearest). Not grown from the HUD (flag 32, t1: the last no-warp mask, 1 on the HUD): it is held too, but its depth is
// the scenery's behind it - grown from, it spread over the grass (Dark Souls).
Texture2D<float> og_mask_t : register(t1);
Texture2D<float4> og_object_t : register(t0);
Texture2D<float> og_depth_t : register(t2);
Texture2D<float4> og_flow_t : register(t4);
Texture2D<float2> og_half_t : register(t5);
RWTexture2D<float2> og_half_u : register(u0);
RWByteAddressBuffer og_count_u : register(u1);
groupshared uint og_n;
[numthreads(8, 8, 1)] void cs_grow_init(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0) og_n = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < out_size)) {
        const uint f = max(groups_x, 1u), s = 2 * f;
        float held = 0, d_held = 0, d_near = (flags & 16) ? 0.0 : 1.0;
        uint n_held = 0;
        [loop] for (uint k = 0; k < s * s; ++k) {
            const int2 p = min(int2(id.xy * s + uint2(k % s, k / s)), int2(grid) - 1);
            const float d = og_depth_t.Load(int3(p, 0));
            d_near = (flags & 16) ? max(d_near, d) : min(d_near, d);
            bool hud = false;
            if (flags & 32) {
                uint mw, mh;
                og_mask_t.GetDimensions(mw, mh);
                hud = og_mask_t.Load(int3(min(uint2((float2(p) + 0.5) * float2(mw, mh) / float2(grid)), uint2(mw, mh) - 1), 0)) > 0.9;
            }
            if (!hud && og_object_t.Load(int3(p, 0)).w > 1.5) { ++n_held; d_held = d; }
        }
        // (a seed: most of the cell held - a character's held parts come in patches; single blades of grass held next to
        // it, grown from, came out as blobs of held grass)
        held = 4 * n_held >= 3 * s * s ? 1.0 : 0.0;
        bool open = false;
        const int2 half_last = max(int2(grid) / 2, int2(1, 1)) - 1;
        [loop] for (uint j = 0; j < f * f && !open; ++j)
            open = og_flow_t.Load(int3(min(int2(id.xy * f + uint2(j % f, j / f)), half_last), 0)).z < 0.5;
        og_half_u[id.xy] = float2(held > 0 ? 1.0 : open ? 0.0 : -1.0, held > 0 ? d_held : d_near);
        if (held > 0 && f == 1) { uint ignored; InterlockedAdd(og_n, 1, ignored); }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && og_n) { uint ignored; og_count_u.InterlockedAdd(0, og_n, ignored); }
}
[numthreads(1, 1, 1)] void cs_grow_clear(uint3 id : SV_DispatchThreadID) { og_count_u.Store(0, 0); }
// (floor: the depth value grows down the screen, evenly - as floor_at, on the half grid)
bool grow_floor(int2 p) {
    const int k = max(1, int(round(float(out_size.y) / 190.0)));
    const int2 hi = int2(out_size) - 1;
    const float a = og_half_t.Load(int3(clamp(p - int2(0, k), int2(0, 0), hi), 0)).y;
    const float c = og_half_t.Load(int3(p, 0)).y;
    const float b = og_half_t.Load(int3(clamp(p + int2(0, k), int2(0, 0), hi), 0)).y;
    const float slope = (b - a) / float(2 * k) * float(out_size.y);
    return (flags & 16) && slope > 0 && slope > 0.6 * max(c, 1e-6) && abs(b - 2 * c + a) < 0.25 * abs(b - a);
}
[numthreads(8, 8, 1)] void cs_grow(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    float2 v = og_half_t.Load(int3(id.xy, 0));
    if (abs(v.x) < 0.5) {
        const float w = view_w(v.y);
        if (w > 0 && !grow_floor(int2(id.xy))) {
            [unroll] for (int k = 0; k < 8; ++k) {
                const int2 q = clamp(int2(id.xy) + kHoldDirs[k], int2(0, 0), int2(out_size) - 1);
                const float2 n = og_half_t.Load(int3(q, 0));
                if (n.x > 0.5 && abs(view_w(n.y) - w) <= 0.15 * w) v.x = 1;
            }
        }
    }
    og_half_u[id.xy] = v;
}
// Back into the analysis: a pixel of a grown cell at its distance (within 15%), where the motion is not trusted.
RWTexture2D<float4> og_object_u : register(u0);
[numthreads(8, 8, 1)] void cs_grow_final(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float4 o = og_object_u[id.xy];
    if (o.w > 1.5) return;
    const int2 h = min(int2(id.xy) / int(2 * max(groups_x, 1u)), int2(out_size) - 1);
    const float2 v = og_half_t.Load(int3(h, 0));
    if (v.x < 0.5 || og_flow_t.Load(int3(min(int2(id.xy) / 2, max(int2(grid) / 2, int2(1, 1)) - 1), 0)).z >= 0.5) return;
    const float w = view_w(og_depth_t.Load(int3(id.xy, 0))), wc = view_w(v.y);
    if (w > 0 && wc > 0 && abs(w - wc) <= 0.15 * wc) { o.w = 2.0; og_object_u[id.xy] = o; }
}
RWTexture2D<float4> oj_object_u : register(u0);
[numthreads(8, 8, 1)] void cs_obj_join_final(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float4 o = oj_object_u[id.xy];
    if (o.w < 1.5 && oj_kind_t.Load(int3(id.xy, 0)) > 1.5) { o.w = 2.0; oj_object_u[id.xy] = o; }
}

// The held weapon and hand between game frames (set_held_between - see ow_gun_shift): each rendered pixel's on-screen motion to
// the previous frame (uv) where the analysis finds it attached to the camera, none elsewhere - u0, render resolution. Each part
// along its own motion: one mean motion for all of it - right for a first-person gun, which is rigid - tore a third-person
// character apart, its arms and legs each moving their own way (RE Requiem seq_1: error +25%, false edges +19%).
// Movement is shown a part of a game frame behind the newest frame (PoseModel::position_at), smooth at every refresh; what
// is attached to the camera, held as the newest frame has it, stepped with the game's frames - its bob, sway and recoil the
// one thing at the game's rate (the user, 2026-10-30).
Texture2D<float4> gs_object_t : register(t0);
Texture2D<float2> gs_motion_t : register(t1);
RWTexture2D<float2> gs_motion_u : register(u0);
// The vectors checked (flag 8192; cs_gun_check first, its verdicts at t4): a game's vector can point where the pixel never
// was. Cyberpunk's ejected casing, every frame of its flight, points back to the ejection port - 180 to 530 rendered px
// where it moves 30-45 - and, attached and carried as the gun is, was shifted by that much between frames: the continuous
// warp bent the scenery around it over 400x its size (seq_1 104-107, 153-155). A pixel whose vector is refused is not
// shifted: it steps with the game's frames, as everything attached did before set_held_between.
// The check, per pixel, against the frame before - t3, the follow share's sums of that frame, each cell with the nearness it
// had (share_pack; a cell per 2x2 rendered pixels):
// - nothing as near as the pixel (within ~40%, as sm_prev_at) was where the vector says it was - any of the 3x3 cells
//   around, so a rim pixel finds its own surface: refused;
// - or another attached pixel, elsewhere, came from that same spot - found one step back along the vector of what is there
//   now - and fits the nearness that was there better (by 5%: the cells' own error): refused. The casing while the
//   pistol's slide is open - the port's inside is as near as the casing, within 5-30%.
// - it was outside the frame, and nothing of it inside (see below): refused. It was not in the picture a frame ago, so there is no earlier place to show it at -
//   shifted back by its whole way in, a hand coming back up from below the edge at the end of a reload dragged the scenery
//   around the gun with it for a frame (Cyberpunk, reload clip of 2026-11-11, frame 192: 215,000 px of the picture off -
//   the user saw the gun "explode"). It appears where the game drew it and is shifted again from the next frame on.
// Then the vote (cs_gun_motion): a pixel is refused when a sixth of the pixels around it moving as it does - 8 directions,
// 3 distances, vectors within a quarter - are: a thing is refused whole or not at all. Per pixel a third of the casing
// still passed in some frames, and any part of it shifted bends as much as all of it. In those frames the gun's own
// refused pixels, 0.02% of it, are at the port and have vectors of 1-13 px.
Texture2D<uint4> gs_prev_t : register(t3);
Texture2D<float> gs_flag_t : register(t4);  // (cs_gun_check: 0 no vector, 1/3 believed, 2/3 refused - it was outside the frame, 1 refused)
RWTexture2D<float> gc_flag_u : register(u0);
bool gun_attached(float4 o) { return o.w > 1.5 && o.z > 1.0 / 64.0; }
float2 gun_px(int2 q) { return gs_motion_t.Load(int3(min(uint2(q), mv_size - 1), 0)) * mv_scale * float2(rect.zw); }
// (0: believed; 1: refused; 2: refused, it was outside the frame)
int gun_vector_false(uint2 id, float2 v, float n) {
    const float2 size = float2(rect.zw);
    const float2 p0 = float2(id) - float2(rect.xy);
    const float2 p = p0 + 0.5 + v * size;  // (where it was, rendered px of the rect)
    if (any(p < 0) || any(p >= size)) {
        // (...unless the thing was already partly in the picture: the pixel one vector further in is the same thing, moving
        // the same way - and that one was where this pixel is now, inside. An arm that always crosses the bottom edge, a hand
        // on its second frame in: shifted whole, as before. Refused there, its newly entered rim stayed while the rest was
        // shifted - a cut across the hand, frames 193-194 of the same clip)
        const float2 q = p0 + 0.5 - v * size;
        if (any(q < 0) || any(q >= size)) return 2;
        const int2 qi = int2(rect.xy) + int2(floor(q));
        if (!gun_attached(gs_object_t.Load(int3(qi, 0)))) return 2;
        const float2 vp = v * size, vq = gun_px(qi);
        return length(vq - vp) > 0.25 * max(length(vp), length(vq)) + 1.0 ? 2 : 0;
    }
    const int2 cells = int2(share_cells());
    const int2 c = int2(round((p - 0.5) * 0.5));
    const float l = log2(max(n, 1e-9));
    float best = 1e9, there = 0;
    [unroll] for (int k = 0; k < 9; ++k) {
        float dz;
        share_unpack(gs_prev_t.Load(int3(clamp(c + int2(k % 3 - 1, k / 3 - 1), int2(0, 0), cells - 1), 0)), dz);
        const float lz = log2(max(dz, 1e-9));
        best = min(best, abs(lz - l));
        if (k == 4) there = lz;
    }
    if (best >= 0.5) return 1;
    const float2 q2 = p - gun_px(int2(rect.xy) + int2(floor(p)));
    if (any(q2 < 0) || any(q2 >= size)) return 0;
    const int2 i2 = int2(floor(q2));
    const float4 o2 = gs_object_t.Load(int3(int2(rect.xy) + i2, 0));
    if (!gun_attached(o2)) return 0;
    if (length(float2(i2) + 0.5 + gun_px(int2(rect.xy) + i2) - p) > 2.0 || length(float2(i2) - p0) <= 4.0) return 0;
    return best > abs(there - log2(max(o2.z, 1e-9))) + 0.07 ? 1 : 0;
}
[numthreads(8, 8, 1)] void cs_gun_check(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    const float4 o = gs_object_t.Load(int3(id.xy, 0));
    float f = 0;
    if (all(id.xy >= rect.xy) && all(id.xy < rect.xy + rect.zw) && gun_attached(o)) {
        const float2 v = gs_motion_t.Load(int3(min(id.xy, mv_size - 1), 0)) * mv_scale;
        if (any(v != 0)) { const int c = gun_vector_false(id.xy, v, o.z); f = c == 0 ? 1.0 / 3.0 : c == 2 ? 2.0 / 3.0 : 1.0; }
    }
    gc_flag_u[id.xy] = f;
}
static const float2 kGunDirs[8] = {float2(1, 0), float2(0.70710678, 0.70710678), float2(0, 1), float2(-0.70710678, 0.70710678),
                                   float2(-1, 0), float2(-0.70710678, -0.70710678), float2(0, -1), float2(0.70710678, -0.70710678)};
[numthreads(8, 8, 1)] void cs_gun_motion(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    // (only the first-person weapon and hands - attached and near the camera, the analysis' own range for them, 64x the near
    // plane (cs_analyze): a third-person character moved by its own motion at every refresh vacated a strip beside it that the
    // fill could not keep up with - Leon beside a wall tore it into steps, RE Requiem seq_1 false edges +27%. It stays at the
    // game's rate, as before)
    const float4 o = gs_object_t.Load(int3(id.xy, 0));
    const bool attached = all(id.xy >= rect.xy) && all(id.xy < rect.xy + rect.zw) && gun_attached(o);
    float2 v = attached ? gs_motion_t.Load(int3(min(id.xy, mv_size - 1), 0)) * mv_scale : float2(0, 0);
    if ((flags & 8192) && any(v != 0)) {
        // (the verdicts around first: none refused - nearly every pixel - and nothing more is read)
        const int2 lo = int2(rect.xy), hi = int2(rect.xy + rect.zw) - 1;
        const float s = max(1.0, round(float(rect.z) / 640.0));
        float f[24];
        const float2 vp = v * float2(rect.zw);
        const float lp = length(vp);
        bool self_refused = gs_flag_t.Load(int3(id.xy, 0)) > 0.5, with_origin = false;
        // (what is now where this pixel was is the same thing and refused for having been outside the frame: this one with
        // it. A hand a little longer than its way in a frame - most of it was outside, the fingertips inside: the tips
        // alone were shifted, by 131 px, and the hand came out cut in two, the same clip, frame 193. A thing still on its
        // way in steps with the game's frames whole)
        if (!self_refused) {
            const int2 was = int2(rect.xy) + int2(floor(float2(id.xy) - float2(rect.xy) + 0.5 + vp));
            if (all(was >= lo) && all(was <= hi)) {
                const float fw = gs_flag_t.Load(int3(was, 0));
                if (fw > 0.5 && fw < 0.83) {
                    const float2 vw = gun_px(was);
                    // (within half, not a quarter: a hand turning as it comes in moves 174 px at the wrist and 101 at the fingertips)
                    with_origin = self_refused = length(vw - vp) <= 0.5 * max(lp, length(vw)) + 1.0;
                }
            }
        }
        bool any_refused = self_refused;
        [unroll] for (int k = 0; k < 24; ++k) {
            const float rad = (k < 8 ? 1.0 : k < 16 ? 2.5 : 4.5) * s;
            f[k] = gs_flag_t.Load(int3(clamp(int2(id.xy) + int2(round(kGunDirs[k & 7] * rad)), lo, hi), 0));
            any_refused = any_refused || f[k] > 0.5;
        }
        if (any_refused) {
            float n = 1.0, r = self_refused ? 1.0 : 0.0;
            [unroll] for (int k2 = 0; k2 < 24; ++k2) {
                if (f[k2] <= 0.16) continue;
                const float rad = (k2 < 8 ? 1.0 : k2 < 16 ? 2.5 : 4.5) * s;
                const float2 vq = gun_px(clamp(int2(id.xy) + int2(round(kGunDirs[k2 & 7] * rad)), lo, hi));
                if (length(vq - vp) > 0.25 * max(lp, length(vq)) + 1.0) continue;
                n += 1.0;
                if (f[k2] > 0.5) r += 1.0;
            }
            if (with_origin || r * 6.0 >= n) v = float2(0, 0);
        }
    }
    gs_motion_u[id.xy] = v;
}
// A copy, read in place (the shown textures stay readable for both queues - see copy_shown_to_output).
Texture2D<float4> cp_in4_t : register(t0);
RWTexture2D<float4> cp_out4_u : register(u0);
[numthreads(8, 8, 1)] void cs_copy4(uint3 id : SV_DispatchThreadID) { if (all(id.xy < grid)) cp_out4_u[id.xy] = cp_in4_t.Load(int3(id.xy, 0)); }

// HUD score (output resolution). Evidence for "overlay" is a pixel that stays the same at the same
// screen position while the camera moved the scene under it: either the same colour (opaque HUD) or the
// same edge (semi-transparent HUD, whose colour follows the scene but whose outline and text do not).
// A pixel that clearly changed in both colour and edge loses half its score. Pixels in the first-person
// weapon's depth range never count: the weapon is masked per frame from motion vectors instead, so it
// cannot linger in this slower map.
Texture2D<float4> hud_current_t : register(t0);
Texture2D<float4> hud_previous_t : register(t1);
Texture2D<float> hud_depth_t : register(t2);
Texture2D<float4> hud_object_t : register(t3);  // per-pixel analysis: w > 1.5 = attached to the camera
RWTexture2D<float> hud_score_u : register(u0);
float luma(Texture2D<float4> t, int2 p) {
    return dot(seen(t.Load(int3(clamp(p, int2(0, 0), int2(out_size) - 1), 0)).rgb), float3(0.299, 0.587, 0.114));
}
float2 edge(Texture2D<float4> t, int2 p) {  // Sobel luminance gradient
    const float a = luma(t, p + int2(-1, -1)), b = luma(t, p + int2(0, -1)), c = luma(t, p + int2(1, -1));
    const float d = luma(t, p + int2(-1, 0)), f = luma(t, p + int2(1, 0));
    const float g = luma(t, p + int2(-1, 1)), h = luma(t, p + int2(0, 1)), i = luma(t, p + int2(1, 1));
    return float2((c + 2 * f + i) - (a + 2 * d + g), (g + 2 * h + i) - (a + 2 * b + c)) * 0.25;
}
RWByteAddressBuffer hud_counts_u : register(u1);  // [0] evidence pixels, [4] changed pixels (this frame)
// The frame guard: at most this share of the telling pixels looking unchanged (see hud_update; kHudRepeatShareCpu the same)
static const float kHudRepeatShare = 0.85;
// 0: nothing to learn; 1: evidence for HUD (weight); 2: clearly changed where motion would show it;
// 3: first-person weapon range; 4: clearly changed elsewhere.
uint hud_classify(uint2 id, out float weight) {
    weight = 0;
    const float2 uv = (float2(id) + 0.5) / float2(out_size);
    const int2 pr = int2(rect.xy) + int2(min(uint2(uv * float2(rect.zw)), rect.zw - 1));
    const float depth = hud_depth_t.Load(int3(pr, 0));
    // The first-person weapon never enters the HUD map. Exactly the pixels the motion vectors flag as
    // attached to the camera this frame; before the motion-vector scale is known, everything in the
    // weapon's depth range (which in some games reaches metres - a crosshair over a near wall would be
    // missed, so only as a fallback).
    // Nor anything the motion vectors say moves on its own (w 1): a third-person character stays put on the screen as the
    // camera turns around her, as a HUD does, but her motion vectors say she moved with the camera - the HUD's are the
    // scenery's under it. Counted as changed (kind 4: the score halves, the frame's counts untouched): what she gathered on
    // frames the analysis did not tell her apart goes again (RE2: speckles of HUD over Claire until the game's HUD point was
    // learned; as no evidence, 24% of the score left over a clip sat on her).
    if (flags & 32) { const float kind = hud_object_t.Load(int3(pr, 0)).w; if (kind > 1.5) return 3; if (kind > 0.5) return 4; }
    else if ((flags & 16) && depth > 1.0 / 64.0) return 3;
    const int2 p = int2(id);
    const float3 delta = abs(seen(hud_current_t.Load(int3(p, 0)).rgb) - seen(hud_previous_t.Load(int3(p, 0)).rgb));
    const float change = max(delta.r, max(delta.g, delta.b));
    const bool same_colour = change < 0.03;
    const float4 pv = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, depth, 1), clip_to_prev);
    const float2 cam_px = pv.w > 0 ? (float2(pv.x / pv.w * 0.5 + 0.5, 0.5 - pv.y / pv.w * 0.5) - uv) * float2(out_size) : float2(0, 0);
    const float moved = length(cam_px);
    // (the edges - 8 loads each - only where the answer needs them: the camera moving under 3 px here nothing is telling, and
    // short of a clear change - not over 0.06 - the answer is 0 whatever the edges are; the colour the same, the previous
    // frame's edge is never asked for. The same answers as with both read first - FW_HUD_EDGES_FIRST, development: so)
    const bool far_enough = moved >= 3.0;
    [branch] if (!far_enough && !(change > 0.06) && !(flags & 4194304)) return 0;
    const float2 ec = edge(hud_current_t, p);
    const float lc = length(ec);
    bool same_edge = false;
    [branch] if (!same_colour || (flags & 4194304)) {
        const float2 ep = edge(hud_previous_t, p);
        const float lp = length(ep);
        same_edge = lc > 0.05 && lp > 0.05 && dot(ec, ep) > 0.9 * lc * lp && lc < 2.0 * lp && lp < 2.0 * lc;
    }
    // Only detail ALONG the camera motion (>= 3 px here) can show whether a pixel moved: flat areas and
    // edges parallel to the motion (a rooftop during a horizontal pan) look the same either way.
    const bool telling = far_enough && abs(dot(ec, cam_px / max(moved, 1e-6))) >= 0.05;
    if (!same_colour && !same_edge) return change > 0.06 ? (telling ? 2u : 4u) : 0u;
    if (!telling) return 0;
    // If moving scenery explains the pixel just as well (it matches where the scene came from), it is no
    // evidence: repeating detail (windows, railings, tiles) can land on an identical copy of itself.
    const int2 q = clamp(int2(round(float2(p) + cam_px)), int2(0, 0), int2(out_size) - 1);
    const float3 scenery = abs(seen(hud_current_t.Load(int3(p, 0)).rgb) - seen(hud_previous_t.Load(int3(q, 0)).rgb));
    if (max(scenery.r, max(scenery.g, scenery.b)) < 0.03) return 0;
    const float2 eq = edge(hud_previous_t, q);
    const float lq = length(eq);
    if (lc > 0.05 && lq > 0.05 && dot(ec, eq) > 0.9 * lc * lq && lc < 2.0 * lq && lq < 2.0 * lc) return 0;
    // Stronger evidence for a bigger camera move, but never enough in one frame to reach the mask
    // threshold (0.6): a single repeated or glitched game frame cannot mask scenery.
    weight = min(0.45, 0.1 + 0.6 * saturate(moved / 12.0));
    return 1;
}
[numthreads(1, 1, 1)] void cs_clear_counts(uint3 id : SV_DispatchThreadID) { hud_counts_u.Store2(0, uint2(0, 0)); }
// The classification of each pixel, made once (cs_hud_count) for the passes after it: kind, weight - in one uint, exactly:
// kind 1 (the only one with a weight, 0.1-0.45) as the weight's bits; any other kind as the top bit and the kind, weight 0.
// (32 bits per pixel instead of 64: 32 MB less at 4K)
RWTexture2D<uint> hud_kind_u : register(u0);  // (cs_hud_count)
Texture2D<uint> hud_kind_t : register(t5);     // (cs_hud, cs_hud_world)
uint hud_kind_pack(uint kind, float weight) { return kind == 1 ? asuint(weight) : (0x80000000u | kind); }
uint hud_kind_of(uint2 id, out float weight) {
    const uint v = hud_kind_t.Load(int3(id, 0));
    if (v == 0 || (v & 0x80000000u)) { weight = 0; return v & 0xFFu; }  // (0: never written - kind 0, as the float pair read)
    weight = asfloat(v);
    return 1;
}
// (flags 256: the camera check's maps at half the size - one pixel of each 2x2 classified, see build_no_warp_mask)
// (flag 1024 - the learned detection alone, set_hud_sparse: progressive - each 8x8 output px tile (a group) as dense as what it
// holds needs. A tile holding learned HUD (marked: any score above 0 when cs_hud last left it): every pixel, every frame, as
// before - the element's whole outline found, what is learned fading as it did. A tile beside one (any of its 8 neighbours
// marked): one pixel of each 2x2 a frame, turning (each pixel every 4th frame). Elsewhere one of each 4x4 (every 16th frame).
// A sample finding evidence gives the tile a score - all of it next frame, its neighbours the middle density: coarse
// everywhere, fine where the HUD is. Decided once a tile, by one thread: a pixel left out this frame is not read or written
// at all, here or in cs_hud (deciding it per pixel - each reading the score - saved nothing: the visit itself was the cost,
// EDF6 seq_1). Each sample counted for the pixels it stands for (4, 16) in the whole frame's guard (see cs_hud). In the counts
// buffer after the counts: the marks (a bit a tile, cs_hud writes them) and the levels (2 bits a tile, this pass writes them
// for cs_hud). alpha: the turn, 0-15. Flag 2048, development (FW_HUD_SPARSE_ALL): every tile at the sparsest)
static const uint kHudTileHalf = 81920;  // (bytes of marks: 655,360 tiles - 8K; the levels after them, twice that)
// (a group per 4x4 tiles - 32x32 output px - in this mode: the tiles' visited pixels listed and taken by the group's 64
// threads in turn. A group per tile left 60 of 64 threads idle in a sparse tile, and a wave costs what its busiest thread does:
// every tile at the sparsest saved 10-15%, EDF6 seq_1 - the visit cost per wave, not per pixel)
groupshared uint hp_level[16];
groupshared uint hp_start[17];
bool hud_tile_marked(int2 t, uint2 tiles) {
    if (any(t < 0) || any(t >= int2(tiles))) return false;
    const uint i = uint(t.y) * tiles.x + uint(t.x);
    return ((hud_counts_u.Load(16 + (i >> 5) * 4) >> (i & 31u)) & 1u) != 0;
}
uint hud_level_of(uint2 tile, uint2 tiles) {
    const uint i = tile.y * tiles.x + tile.x;
    return (hud_counts_u.Load(16 + kHudTileHalf + (i >> 4) * 4) >> ((i & 15u) * 2)) & 3u;
}
// (the pixels a level visits in its tile this frame: every one; one of each 2x2, turning - each every 4th frame; one of each
// 4x4 - every 16th. alpha: the turn, 0-15)
uint hud_level_count(uint level) { return level == 0 ? 64u : level == 1 ? 16u : level == 2 ? 4u : 0u; }
uint2 hud_level_px(uint r, uint level) {
    const uint step = level == 0 ? 1u : level == 1 ? 2u : 4u, per = 8u / step, turn = uint(alpha + 0.5);
    const uint2 o = level == 0 ? uint2(0, 0) : level == 1 ? uint2(turn & 1u, (turn >> 1) & 1u) : uint2(turn & 3u, (turn >> 2) & 3u);
    return uint2(r % per, r / per) * step + o;
}
// (the group's 16 tiles listed: hp_level - 3 for a tile off the picture - and hp_start, where each one's pixels begin)
void hud_list_tiles(uint gi) {
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) {
        uint total = 0;
        [unroll] for (uint k = 0; k < 16; ++k) { hp_start[k] = total; total += hud_level_count(hp_level[k]); }
        hp_start[16] = total;
    }
    GroupMemoryBarrierWithGroupSync();
}
// (the j-th listed pixel: its tile in the group, k, and its place)
uint2 hud_listed_px(uint3 gid, uint j, out uint k) {
    k = 0;
    [loop] while (k < 15 && j >= hp_start[k + 1]) ++k;
    return (gid.xy * 4 + uint2(k & 3u, k >> 2)) * 8 + hud_level_px(j - hp_start[k], hp_level[k]);
}
void hud_count_px(uint2 p, uint2 at, uint n) {
    float weight;
    const uint kind = hud_classify(p, weight);
    hud_kind_u[at] = hud_kind_pack(kind, weight);
    uint ignored;
    if (kind == 1) hud_counts_u.InterlockedAdd(0, n, ignored);
    else if (kind == 2) hud_counts_u.InterlockedAdd(4, n, ignored);
}
[numthreads(8, 8, 1)] void cs_hud_count(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (!(flags & 1024)) {
        const uint2 p = id.xy * ((flags & 256) ? 2u : 1u);
        if (all(p < out_size) && (flags & 2)) hud_count_px(p, id.xy, 1);
        return;
    }
    const uint2 tiles = (out_size + 7) / 8;
    if (gi < 16) {
        const uint2 t = gid.xy * 4 + uint2(gi & 3u, gi >> 2);
        uint level = 3;
        if (all(t < tiles) && (flags & 2)) {
            level = 2;
            if (flags & 4096) level = 0;  // (the marks not known - another HUD source wrote the score since: every tile dense, once)
            else if (!(flags & 2048)) {
                if (hud_tile_marked(int2(t), tiles)) level = 0;
                else {
                    [unroll] for (int k = 0; k < 9; ++k)
                        if (k != 4 && hud_tile_marked(int2(t) + int2(k % 3 - 1, k / 3 - 1), tiles)) level = 1;
                }
            }
            const uint i = t.y * tiles.x + t.x, w = 16 + kHudTileHalf + (i >> 4) * 4, sh = (i & 15u) * 2;
            hud_counts_u.InterlockedAnd(w, ~(3u << sh));
            hud_counts_u.InterlockedOr(w, level << sh);
        }
        hp_level[gi] = level;
    }
    hud_list_tiles(gi);
    [loop] for (uint j = gi; j < hp_start[16]; j += 64) {
        uint k;
        const uint2 p = hud_listed_px(gid, j, k);
        if (all(p < out_size)) hud_count_px(p, p, 64u / max(hud_level_count(hp_level[k]), 1u));
    }
}
// The score after this frame (-1: left as it is).
float hud_update(uint2 id) {
    float weight;
    const uint kind = hud_kind_of(id, weight);
    if (kind == 3) { hud_score_u[id] = 0; return 0.0; }
    // (flag 1024, the progressive detection - see cs_hud_count: halved below 1/256 - below what any output shows - it is 0 again,
    // so that a tile once touched by stray evidence goes back to the sparse rate; halving alone never reached 0 and every tile
    // stayed dense - EDF6 seq_1)
    if (kind == 2 || kind == 4) {
        const float h = hud_score_u[id] * 0.5;
        const float v = (flags & 1024) && h < 1.0 / 256.0 ? 0.0 : h;
        hud_score_u[id] = v;
        return v;
    }
    if (kind != 1) return -1.0;
    // When nearly all telling pixels look unchanged, the frame itself is suspect (repeated image, hitch, camera data without a
    // new image): learn nothing from it. Nearly all: 0.35 held back every pan in Baldur's Gate 3 - its big, finely drawn HUD
    // over dark scenery is 0.47-0.64 of the telling pixels; repeated frames there 0.95-1.0, games that learn 0.13-0.34
    // (kHudRepeatShare, and the counts' log in Renderer::begin).
    const uint evidence = hud_counts_u.Load(0), changed = hud_counts_u.Load(4);
    if (evidence + changed < 256 || evidence > kHudRepeatShare * (evidence + changed)) return -1.0;
    const float v = lerp(hud_score_u[id], 1.0, weight);
    hud_score_u[id] = v;
    return v;
}
groupshared uint hh_has[16];
[numthreads(8, 8, 1)] void cs_hud(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (!(flags & 1024)) {
        if (all(id.xy < out_size) && (flags & 2)) hud_update(id.xy);
        return;
    }
    // (progressive - see cs_hud_count: a group per 4x4 tiles, the pixels each tile's level visits; each tile marked for the next
    // frame where any score is left - a pixel not visited has none: its tile was unmarked, so all of it was 0, and nothing
    // changed it since)
    const uint2 tiles = (out_size + 7) / 8;
    if (gi < 16) {
        const uint2 t = gid.xy * 4 + uint2(gi & 3u, gi >> 2);
        hp_level[gi] = all(t < tiles) && (flags & 2) ? hud_level_of(t, tiles) : 3u;
        hh_has[gi] = 0;
    }
    hud_list_tiles(gi);
    [loop] for (uint j = gi; j < hp_start[16]; j += 64) {
        uint k;
        const uint2 p = hud_listed_px(gid, j, k);
        if (!all(p < out_size)) continue;
        float v = hud_update(p);
        if (v < 0.0) v = hud_score_u[p];
        if (v > 0.0) InterlockedOr(hh_has[k], 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi < 16 && hp_level[gi] < 3) {
        const uint2 t = gid.xy * 4 + uint2(gi & 3u, gi >> 2);
        const uint i = t.y * tiles.x + t.x, bit = 1u << (i & 31u);
        if (hh_has[gi]) hud_counts_u.InterlockedOr(16 + (i >> 5) * 4, bit);
        else hud_counts_u.InterlockedAnd(16 + (i >> 5) * 4, ~bit);
    }
}
// Combined HUD detection: what the upscaler-output detector finds is HUD only where the pixel does not
// follow the world. Two things per pixel, packed in one float (world evidence in the fraction, see
// pack_world):
//  - world evidence: towards 1 where the pixel changed exactly as the camera moved the scenery under it
//    (post-processed scenery: bloom, lights, effects), towards 0 where it stayed put while the camera
//    moved (same evidence and guard as cs_hud);
//  - persistence: how far (px) the camera has moved while the detector kept finding HUD at this very
//    spot. The HUD stays where it is on screen; scenery the detector catches moves on and loses it. A
//    see-through HUD panel changes with the world behind it and can look like it follows the world, but
//    it stays found at the same spot: past 1/12 of the screen width of camera movement it is HUD whatever
//    the world evidence says. When the detector stops finding it, the persistence halves every frame.
Texture2D<float> hud_found_t : register(t4);  // the upscaler-output detector's result this frame
// ...and what it finds is HUD only where it joins HUD the learned map confirms (cs_hud's score, kept alongside in this mode):
// tiles of 8 output px - 1 holding some confirmed HUD, 0.5 holding found HUD that has stayed put (cs_hud_tiles) - the
// confirmation spreading through touching tiles of the latter (cs_hud_spread; see cs_mask). Glare, bloom, lit signs and
// foliage - drawn after the upscaler, so the upscaler-output detector takes them for HUD - never stay put on the screen
// as the camera moves, so none of them is confirmed; text, icons and gauges are, and a panel's plain inside joins the text
// in it. Stayed put: found while the camera moved past 1/12 of the screen width (the persistence, cs_hud_world) - in a
// lit facade the found tiles touch one another, and the confirmation of the crosshair ran through all of them (a fixed
// reach instead held every light within 1/30 of the screen height of it); the minimap's and a gauge's tiles have
// stayed put (93-98%), a facade's lights mostly not (18%).
Texture2D<float> tiles_learned_t : register(t0);
Texture2D<float> tiles_found_t : register(t1);
Texture2D<float> tiles_world_t : register(t2);  // (persistence and world evidence, packed: see pack_world)
RWTexture2D<unorm float> tiles_u : register(u0);
[numthreads(8, 8, 1)] void cs_hud_tiles(uint3 id : SV_DispatchThreadID) {
    const uint2 tiles = (out_size + 7) / 8;
    if (any(id.xy >= tiles)) return;
    const uint step = (flags & 256) ? 2u : 1u;  // (the learned score and the world evidence at half the size - see cs_hud_count)
    bool confirmed = false, steady = false;
    [loop] for (uint y = 0; y < 8; ++y)
        [loop] for (uint x = 0; x < 8; ++x) {
            const uint2 p = id.xy * 8 + uint2(x, y);
            if (any(p >= out_size)) continue;
            confirmed = confirmed || tiles_learned_t.Load(int3(p / step, 0)) > 0.6;
            steady = steady || (tiles_found_t.Load(int3(p, 0)) > 0.6 && floor(tiles_world_t.Load(int3(p / step, 0))) >= float(out_size.x) / 12.0);
        }
    tiles_u[id.xy] = confirmed ? 1.0 : steady ? 0.5 : 0.0;
}
// The spreading, in blocks of 16x16 tiles (32 steps: all of a block), the blocks shifted by rect.xy tiles on every other
// pass so that it crosses their borders (in place: each block reads and writes only its own tiles).
groupshared float spread_gs[16 * 16];
[numthreads(16, 16, 1)] void cs_hud_spread(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    uint tw, th;
    tiles_u.GetDimensions(tw, th);
    const int2 t = int2(gid.xy * 16 + tid.xy) - int2(rect.xy);
    const bool inside = all(t >= 0) && all(t < int2(tw, th));
    spread_gs[gi] = inside ? tiles_u[t] : 0.0;
    GroupMemoryBarrierWithGroupSync();
    [loop] for (int i = 0; i < 32; ++i) {
        float v = spread_gs[gi];
        if (v > 0.25 && v < 0.75) {
            [unroll] for (int y = -1; y <= 1; ++y)
                [unroll] for (int x = -1; x <= 1; ++x) {
                    const int2 n = int2(tid.xy) + int2(x, y);
                    if (all(n >= 0) && all(n < 16) && spread_gs[n.y * 16 + n.x] > 0.75) v = 1.0;
                }
        }
        GroupMemoryBarrierWithGroupSync();
        spread_gs[gi] = v;
        GroupMemoryBarrierWithGroupSync();
    }
    if (inside) tiles_u[t] = spread_gs[gi];
}
float world_part(float v) { return frac(v); }
float persist_part(float v) { return floor(v); }
float pack_world(float persist, float world) { return floor(clamp(persist, 0.0, 4095.0)) + clamp(world, 0.0, 0.999); }
// Where the scenery at this pixel was in the previous frame (output px); z <= 0: unknown.
float3 hud_came_from(uint2 id) {
    const float2 uv = (float2(id) + 0.5) / float2(out_size);
    const int2 pr = int2(rect.xy) + int2(min(uint2(uv * float2(rect.zw)), rect.zw - 1));
    const float depth = hud_depth_t.Load(int3(pr, 0));
    const float4 pv = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, depth, 1), clip_to_prev);
    if (pv.w <= 0) return float3(0, 0, 0);
    return float3(float2(id) + (float2(pv.x / pv.w * 0.5 + 0.5, 0.5 - pv.y / pv.w * 0.5) - uv) * float2(out_size), 1);
}
bool hud_follows_world(uint2 id) {
    const float3 came = hud_came_from(id);
    if (came.z <= 0) return false;
    const float2 from = came.xy;
    if (length(from - float2(id)) < 3.0) return false;
    // The camera rarely moves whole pixels: the best of the 4 pixels around where the scenery came from.
    const float3 c = seen(hud_current_t.Load(int3(id, 0)).rgb);
    const int2 base = int2(floor(from - 0.5));
    float best = 1e9;
    [unroll] for (int i = 0; i < 4; ++i) {
        const int2 q = clamp(base + int2(i & 1, i >> 1), int2(0, 0), int2(out_size) - 1);
        const float3 d = abs(c - seen(hud_previous_t.Load(int3(q, 0)).rgb));
        best = min(best, max(d.r, max(d.g, d.b)));
    }
    return best < 0.04;
}
// The camera check's world evidence and learned score in one pass (2026-11-07; were cs_hud_world and cs_hud, each over every
// pixel): the frame's counts read as t3, the learned score written at u1. flags 256: maps at half the size (cs_hud_count), the
// upscaler-output detector's HUD taken where any pixel of the 2x2 has it.
ByteAddressBuffer apply_counts_t : register(t3);
RWTexture2D<float> apply_learned_u : register(u1);
[numthreads(8, 8, 1)] void cs_hud_apply(uint3 id : SV_DispatchThreadID) {
    const uint step = (flags & 256) ? 2u : 1u;
    const uint2 p = id.xy * step;
    if (any(p >= out_size) || !(flags & 2)) return;
    // (the frame's guard, as cs_hud: the counts of a quarter of the pixels, scaled)
    const uint evidence = apply_counts_t.Load(0), changed = apply_counts_t.Load(4);
    const bool frame_ok = (evidence + changed) * step * step >= 256 && evidence <= kHudRepeatShare * (evidence + changed);
    float weight;
    const uint kind = hud_kind_of(id.xy, weight);
    // World evidence and persistence (as cs_hud_world).
    const float packed = hud_score_u[id.xy];
    float world = world_part(packed), persist = persist_part(packed);
    const float3 came = hud_came_from(p);
    const float moved = came.z > 0 ? length(came.xy - float2(p)) : 0.0;
    bool found = false;
    [unroll] for (uint k = 0; k < 4; ++k) {
        const uint2 q = min(p + uint2(k & 1, k >> 1) * (step - 1), out_size - 1);
        found = found || hud_found_t.Load(int3(q, 0)) > 0.5;
    }
    persist = found ? persist + moved : floor(persist * 0.5);
    if (kind == 1) { if (frame_ok) world = lerp(world, 0.0, weight); }
    else if ((kind == 2 || kind == 4) && hud_follows_world(p)) world = lerp(world, 1.0, 0.5);
    hud_score_u[id.xy] = pack_world(persist, world);
    // The learned score (as cs_hud).
    if (kind == 3) apply_learned_u[id.xy] = 0;
    else if (kind == 2 || kind == 4) apply_learned_u[id.xy] = apply_learned_u[id.xy] * 0.5;
    else if (kind == 1 && frame_ok) apply_learned_u[id.xy] = lerp(apply_learned_u[id.xy], 1.0, weight);
}
// Whether the camera check can learn anything this frame: only pixels the camera moved 3 output px or more are evidence of any kind
// (hud_classify's "telling", hud_follows_world) - the most it moved over 64x36 points; below 3 px the classification and cs_hud_apply
// are dispatched with no groups (the args at u0: two dispatches, mv_size the groups of each). Metro 2033 Redux: 259 of 300 frames
// gave nothing to learn.
RWByteAddressBuffer gate_args_u : register(u0);
groupshared float gate_gs[64];
[numthreads(8, 8, 1)] void cs_hud_gate(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    float most = 0;
    for (uint k = gi; k < 64 * 36; k += 64) {
        const uint2 g = uint2(k % 64, k / 64);
        const uint2 p = min(uint2((float2(g) + 0.5) * float2(out_size) / float2(64, 36)), out_size - 1);
        const float3 came = hud_came_from(p);
        if (came.z > 0) most = max(most, length(came.xy - float2(p)));
    }
    gate_gs[gi] = most;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 32; s > 0; s >>= 1) {
        if (gi < s) gate_gs[gi] = max(gate_gs[gi], gate_gs[gi + s]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) {
        const uint3 a = gate_gs[0] >= 3.0 ? uint3(mv_size, 1) : uint3(0, 0, 1);
        gate_args_u.Store3(0, a);
        gate_args_u.Store3(12, a);
    }
}
[numthreads(8, 8, 1)] void cs_hud_world(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size) || !(flags & 2)) return;
    const float packed = hud_score_u[id.xy];
    float world = world_part(packed), persist = persist_part(packed);
    const float3 came = hud_came_from(id.xy);
    const float moved = came.z > 0 ? length(came.xy - float2(id.xy)) : 0.0;
    persist = hud_found_t.Load(int3(id.xy, 0)) > 0.5 ? persist + moved : floor(persist * 0.5);
    float weight;
    const uint kind = hud_kind_of(id.xy, weight);
    if (kind == 1) {
        const uint evidence = hud_counts_u.Load(0), changed = hud_counts_u.Load(4);
        if (evidence + changed >= 256 && evidence <= kHudRepeatShare * (evidence + changed)) world = lerp(world, 0.0, weight);
    } else if ((kind == 2 || kind == 4) && hud_follows_world(id.xy)) {
        world = lerp(world, 1.0, 0.5);
    }
    hud_score_u[id.xy] = pack_world(persist, world);
}

// Motion/depth samples on a grid (mv_size = grid size) over the render rect, for camera estimation.
// flags bit 1: the motion vectors are XPAR's own (see cs_flow_lk) - a sample counts only where they are
// confident (t2: the displacements, out_size: their size).
// flags bit 2: after the grid, the same spots of the motion search's candidate (t3).
Texture2D<float4> sample_flow_t : register(t2);
Texture2D<float4> sample_probe_t : register(t3);
RWStructuredBuffer<float4> sample_u : register(u0);
[numthreads(8, 8, 1)] void cs_sample(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size)) return;
    const uint2 p = rect.xy + uint2((float2(id.xy) + 0.5) * float2(rect.zw) / float2(mv_size));
    float valid = 1;
    if (flags & 2) valid = sample_flow_t.Load(int3(min(uint2((float2(id.xy) + 0.5) * float2(out_size) / float2(mv_size)), out_size - 1), 0)).z;
    sample_u[id.y * mv_size.x + id.x] = float4(motion_t.Load(int3(p, 0)), depth_t.Load(int3(p, 0)), valid);
    if (flags & 4) sample_u[mv_size.x * mv_size.y + id.y * mv_size.x + id.x] = sample_probe_t.Load(int3(p, 0));
}

[numthreads(8, 8, 1)] void cs_clear_score(uint3 id : SV_DispatchThreadID) { if (all(id.xy < out_size)) hud_score_u[id.xy] = 0; }
// HUD learning (score_hud_probe): the probe - where the final picture differs from the copy taken at the candidate point -
// in tiles of 16x16 output px (mv_size), the share of each that differs.
Texture2D<unorm float> pr_probe_t : register(t0);
RWTexture2D<float> pr_tiles_u : register(u0);
[numthreads(8, 8, 1)] void cs_probe_tiles(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size)) return;
    float s = 0, n = 0;
    [loop] for (uint k = 0; k < 256; ++k) {
        const uint2 p = id.xy * 16 + uint2(k % 16, k / 16);
        if (all(p < out_size)) { s += pr_probe_t.Load(int3(p, 0)); n += 1; }
    }
    pr_tiles_u[id.xy] = n > 0 ? s / n : 0;
}
// ...and against the previous frame's tiles of the same candidate, where the camera's motion moves a tile by at least a
// tile and a half (closer, the two can not be told apart): the overlap at the same spot (what stays on the screen - the
// HUD) and where the scenery came from (what moves with it). u1: [0] the share that differs (all tiles), [1]/[2] min/max at
// the same spot, [3]/[4] min/max where the scenery came from (x256); [5] tiles holding HUD the detection has confirmed (t3,
// the map it learned itself - combined or plain - flag 1: over 0.6 at any of 16 spots; never a HUD map taken from elsewhere,
// the upscaler output's guess or the point's own layer), [6] of them those the candidate differs on, [7] tiles the candidate
// differs on that hold no confirmed HUD (hud_learn_rules.hpp); [8]/[9] the point in use (flag 2): its usual tiles (u0, a
// running average of its tiles over ~500 frames, started over with flag 4) and of them what it gives now (min) - a panel
// opened over the HUD keeps them, a point that lands on another place by spells does not.
Texture2D<float> ps_now_t : register(t0);
Texture2D<float> ps_prev_t : register(t1);
Texture2D<float> ps_depth_t : register(t2);
Texture2D<float> ps_hud_t : register(t3);
RWTexture2D<float> ps_foot_u : register(u0);
RWByteAddressBuffer ps_sums_u : register(u1);
[numthreads(1, 1, 1)] void cs_probe_clear(uint3 id : SV_DispatchThreadID) {
    [unroll] for (uint k = 0; k < 64; k += 16) ps_sums_u.Store4(k, uint4(0, 0, 0, 0));
}
[numthreads(8, 8, 1)] void cs_probe_score(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size)) return;
    const float h = ps_now_t.Load(int3(id.xy, 0));
    uint ignored;
    ps_sums_u.InterlockedAdd(0, uint(h * 256.0), ignored);
    if (flags & 2) {
        const float usual = (flags & 4) ? h : ps_foot_u[id.xy];
        ps_sums_u.InterlockedAdd(32, uint(usual * 256.0), ignored);
        ps_sums_u.InterlockedAdd(36, uint(min(h, usual) * 256.0), ignored);
        ps_foot_u[id.xy] = lerp(usual, h, 1.0 / 512.0);
    }
    if (flags & 1) {
        uint sw, sh;
        ps_hud_t.GetDimensions(sw, sh);
        bool found = false;
        [unroll] for (int k = 0; k < 16; ++k) {
            const uint2 p = min(id.xy * 16 + uint2((k & 3) * 4 + 2, (k >> 2) * 4 + 2), out_size - 1);
            if (ps_hud_t.Load(int3(p * uint2(sw, sh) / out_size, 0)) > 0.6) found = true;
        }
        if (found) {
            ps_sums_u.InterlockedAdd(20, 1, ignored);
            if (h > 1.0 / 64.0) ps_sums_u.InterlockedAdd(24, 1, ignored);
        } else if (h > 1.0 / 64.0) ps_sums_u.InterlockedAdd(28, 1, ignored);
    }
    const float2 uv = (float2(id.xy) * 16.0 + 8.0) / float2(out_size);
    const int2 pr = int2(rect.xy) + int2(min(uint2(saturate(uv) * float2(rect.zw)), rect.zw - 1));
    const float4 pv = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, ps_depth_t.Load(int3(pr, 0)), 1), clip_to_prev);
    if (pv.w <= 0) return;
    const float2 from = float2(pv.x / pv.w * 0.5 + 0.5, 0.5 - pv.y / pv.w * 0.5);
    const float2 shift = (from - uv) * float2(out_size) / 16.0;
    if (length(shift) < 1.5) return;
    const int2 q = int2(round(float2(id.xy) + shift));
    if (any(q < 0) || any(q >= int2(mv_size))) return;
    const float f = ps_prev_t.Load(int3(id.xy, 0)), w = ps_prev_t.Load(int3(q, 0));
    ps_sums_u.InterlockedAdd(4, uint(min(h, f) * 256.0), ignored);
    ps_sums_u.InterlockedAdd(8, uint(max(h, f) * 256.0), ignored);
    ps_sums_u.InterlockedAdd(12, uint(min(h, w) * 256.0), ignored);
    ps_sums_u.InterlockedAdd(16, uint(max(h, w) * 256.0), ignored);
}

// HUD from the game's HUD layer, without a HUD-less picture (the add-on takes the layer where the game blends it onto the
// picture - Cyberpunk 2077 draws its whole HUD into one: see ui_layer.hpp): exactly where the layer is not transparent,
// every frame - nothing guessed (lights, glare, foliage behind the crosshair are not in it).
Texture2D<float4> hl_layer_t : register(t0);
RWTexture2D<float> hl_score_u : register(u0);
// Flag 1 (the game's own motion vectors this frame): held only where the layer covers half or more (text, icons, a
// minimap - the mask adds a pixel around: a glyph's soft edge). What it covers faintly - a panel behind text, ~20% in
// Cyberpunk's quest text - is seen through: moved with the scenery under it (the warp evens out its tint, flag 8388608,
// ow_faint). Held like the text before 2026-10-20: the scenery under the panels stood still while the rest turned
// (synthetic benchmark: 10x the error of plain scenery there; moved: -40%). Not with motion estimated from the picture:
// the HUD standing still in it threw the estimate off around the panels (synthetic, estimated motion: +21% overall) - only
// since the estimate leaves out what the layer covers (fl_under_hud, 2026-10-21).
// Seen through is only a backdrop, though: a faint stroke that gives off its own light - Cyberpunk's shotgun crosshair,
// thin cyan brackets at a third coverage - was moved with the scenery, sliding off the screen's centre while turning (the
// pistol's, brighter, held). Told apart by the layer's colour per unit of coverage: the backdrops are dark (quest panel 0.12),
// the strokes light (the brackets 1.3, 1.06 their 10th percentile) - held from 0.5, mid-way, in that wide gap (2026-10-27).
// Flag 2 (a layer with its colour - the scenery taken out of the frame, cs_layer_unblend): held only where the layer lets
// too little through to take the scenery back: taken out, the frame's rounding to 8 bits grows by 1 / (1 - a) - at a quarter
// let through, 4 steps of 256: past that the scenery is held, the fill behind it. Below, exact whatever the HUD is.
[numthreads(8, 8, 1)] void cs_layer_hud(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float4 l = hl_layer_t.Load(int3(id.xy, 0));
    const bool stroke = (flags & 1) && !(flags & 2) && l.a > 0.02 && max(l.r, max(l.g, l.b)) > 0.5 * l.a;
    hl_score_u[id.xy] = stroke || l.a > ((flags & 2) ? 0.75 : (flags & 1) ? 0.5 : 0.02) ? 1.0 : 0.0;
}
// Is that layer the game's HUD (see Renderer::layer_trust)? Everything of a HUD - fixed or anchored in the world - is drawn
// over the finished picture, after the upscaler: where the layer clearly covers, the frame differs from the upscaler's
// output (cs_scene_hud's verdict, t1). Every second pixel each way: [0] covered, [4] covered and differing (a pixel
// next to one that differs counts: the verdict misses anti-aliased edges).
Texture2D<float4> lc_layer_t : register(t0);
Texture2D<float> lc_found_t : register(t1);
RWByteAddressBuffer lc_counts_u : register(u0);
// (flag 1, development - Renderer::set_layer_check_motion: no upscaler output to check against. t1 is then the frame before's layer
// (kPLayerPrev, half size: covered or not), t2 the depth. Where the camera moved the scenery under a covered pixel 2 px or more: [8]
// decided - the frame before's layer covered either the same spot on the screen or the spot the scenery came from, not both; [4]
// of them the same spot: it stays on the screen, as a HUD does - a layer of the 3D picture moves with the scenery. Something fixed
// to the camera - a gun's own texture - stays as well: told apart only with the upscaler's output)
Texture2D<float> lc_depth_t : register(t2);
groupshared uint lc_n[3];
[numthreads(1, 1, 1)] void cs_layer_check_clear(uint3 id : SV_DispatchThreadID) { lc_counts_u.Store3(0, uint3(0, 0, 0)); }
[numthreads(8, 8, 1)] void cs_layer_check(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0) { lc_n[0] = 0; lc_n[1] = 0; lc_n[2] = 0; }
    GroupMemoryBarrierWithGroupSync();
    const int2 p = int2(id.xy * 2);
    if ((flags & 1) && all(p < int2(out_size)) && lc_layer_t.Load(int3(p, 0)).a > 0.5) {
        uint ignored;
        InterlockedAdd(lc_n[0], 1, ignored);
        const float2 uv = (float2(p) + 0.5) / float2(out_size);
        const int2 dq = int2(rect.xy) + min(int2(uv * float2(rect.zw)), int2(rect.zw) - 1);
        const float4 pr = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, lc_depth_t.Load(int3(dq, 0)), 1), clip_to_prev);
        if (pr.w > 0) {
            const float2 from = float2(pr.x / pr.w * 0.5 + 0.5, 0.5 - pr.y / pr.w * 0.5) * float2(out_size);
            const float2 m = from - (float2(p) + 0.5);
            if (dot(m, m) >= 4.0 && all(from >= 0) && all(from < float2(out_size))) {
                const int2 hs = max(int2(out_size / 2), int2(1, 1)) - 1;
                const bool stays = lc_found_t.Load(int3(min(p / 2, hs), 0)) > 0.5;
                const bool follows = lc_found_t.Load(int3(min(int2(from) / 2, hs), 0)) > 0.5;
                if (stays != follows) { InterlockedAdd(lc_n[2], 1, ignored); if (stays) InterlockedAdd(lc_n[1], 1, ignored); }
            }
        }
    } else if (all(p < int2(out_size)) && lc_layer_t.Load(int3(p, 0)).a > 0.5) {
        uint ignored;
        InterlockedAdd(lc_n[0], 1, ignored);
        bool found = false;
        [unroll] for (int k = 0; k < 5; ++k) {
            const int2 q = clamp(p + int2(k == 1 ? 1 : k == 2 ? -1 : 0, k == 3 ? 1 : k == 4 ? -1 : 0), int2(0, 0), int2(out_size) - 1);
            found = found || lc_found_t.Load(int3(q, 0)) > 0.5;
        }
        if (found) InterlockedAdd(lc_n[1], 1, ignored);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && lc_n[0]) { uint ignored; lc_counts_u.InterlockedAdd(0, lc_n[0], ignored); lc_counts_u.InterlockedAdd(4, lc_n[1], ignored); if (flags & 1) lc_counts_u.InterlockedAdd(8, lc_n[2], ignored); }
}
// ...and this frame's layer kept for the next one's check (half size: covered or not)
RWTexture2D<float> lc_keep_u : register(u1);
[numthreads(8, 8, 1)] void cs_layer_keep(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= max(out_size / 2, uint2(1, 1)))) return;
    lc_keep_u[id.xy] = lc_layer_t.Load(int3(id.xy * 2, 0)).a > 0.5 ? 1.0 : 0.0;
}

// HUD from the game's HUD-less picture (a game that sends it without a UI layer - Cyberpunk 2077 with frame
// generation): exactly where the frame differs from it, every frame (the mask widens it by a pixel). Unless
// they differ over half the screen or more: then the HUD-less picture is not this frame's picture without its
// HUD (an effect drawn after the HUD, another frame) and gives no HUD. The picture itself is the scene behind
// the HUD (the fill, alpha 1 on HUD pixels).
Texture2D<float4> hh_frame_t : register(t0);
Texture2D<float4> hh_hudless_t : register(t1);
RWByteAddressBuffer hh_counts_u : register(u1);  // [8] pixels that differ
bool hh_differs(uint2 p) {
    const float3 a = hh_frame_t.Load(int3(p, 0)).rgb, b = hh_hudless_t.Load(int3(p, 0)).rgb;
    const float3 d = abs(a - b);
    return max(d.r, max(d.g, d.b)) > max(threshold, 0.02 * max(max(b.r, b.g), b.b));
}
[numthreads(1, 1, 1)] void cs_hudless_clear(uint3 id : SV_DispatchThreadID) { hh_counts_u.Store(8, 0); }
[numthreads(8, 8, 1)] void cs_hudless_count(uint3 id : SV_DispatchThreadID) {
    uint ignored;
    if (all(id.xy < out_size) && hh_differs(id.xy)) hh_counts_u.InterlockedAdd(8, 1, ignored);
}
[numthreads(8, 8, 1)] void cs_hudless_score(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const bool matches = hh_counts_u.Load(8) * 2 < out_size.x * out_size.y;
    hud_score_u[id.xy] = matches && hh_differs(id.xy) ? 1.0 : 0.0;
}
Texture2D<float4> hh_fill_from_t : register(t0);  // (the fill pass: the HUD-less picture, then the score)
Texture2D<float> hh_score_t : register(t1);
RWTexture2D<float4> hh_fill_u : register(u0);
[numthreads(8, 8, 1)] void cs_hudless_fill(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    hh_fill_u[id.xy] = float4(hh_fill_from_t.Load(int3(id.xy, 0)).rgb, hh_score_t.Load(int3(id.xy, 0)) > 0.5 ? 1.0 : 0.0);
}
// A HUD layer from the HUD-less picture, for a game that sends it without one (The Blood of Dawnwalker): the HUD the frame
// shows over the HUD-less picture as a layer - its coverage the least that explains the frame per channel (a darker frame:
// the HUD at most black over it; a brighter one: at most white - or the frame's own value above 1, HDR), its colour
// premultiplied, so that frame = HUD-less (1 - a) + rgb exactly. With it the frame is split as a game that sends both
// (the warp moves the HUD-less picture and lays the layer over it): a faint backdrop - Dawnwalker's dark panel behind its
// quest text - stays where it is, the scenery under it moving. Before: the HUD was where the two differed by 3/255 or more,
// held - under that backdrop only the scenery's brighter spots (the gaps between leaves) differed that much, held one frame
// and not the next, filled from the memory: boiling speckles over the foliage. threshold: differences no larger are none.
// The two differing over half the screen (cs_hudless_count): the HUD-less picture is not this frame's - no layer, and
// cs_hudless_keep puts the frame in its place (the HUD then moves with the picture for that frame, as before).
// (one picture pair only bounds the coverage from below: a mid-grey letter over mid-toned scenery differs from it a little,
// its least coverage 0.2 - seen through, the scenery moving in it: the synthetic HUD-less scenes' solid HUD +43..50% error.
// The HUD stays where it is while the scenery behind it changes, each frame raising the bound: the most of it seen lately
// is kept - the layer's own alpha from the frame before (flag 1), 0.02 less each game frame - and gone at once where the
// two are the same: the HUD has left that pixel. Any coverage above the least still gives the frame exactly: rgb >= 0)
// (flag 4, split queues: the frame before's layer is the shown set's, t2 - the texture written here holds an older one)
RWTexture2D<float4> hu_ui_u : register(u0);
Texture2D<float4> hu_prev_t : register(t2);
[numthreads(8, 8, 1)] void cs_hudless_ui(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const bool matches = hh_counts_u.Load(8) * 2 < out_size.x * out_size.y;
    const float3 f = hh_frame_t.Load(int3(id.xy, 0)).rgb, h = hh_hudless_t.Load(int3(id.xy, 0)).rgb;
    const float3 d = f - h;
    // (flag 8: a HUD-less picture in R11G11B10_FLOAT holding the frame's values - Cyberpunk's HDR10 picture - keeps 6, 6, 5 bits
    // of mantissa, and the conversion cuts rather than rounds: the frame brighter in 91/82/98% of R/G/B, by ~2% of the value -
    // a whole step, up to 1/64, 1/64, 1/32 of it, plus the frame's own half of 1/1023. Within that the two are the same
    // picture. Capture 27: the layer's faint coverage (under 0.05) along the scenery's edges 13.7% of the screen -> 1.9%,
    // every pixel at 0.25 or more the same, 211 pixels over 0.05 dropped)
    const float3 tol = (flags & 8) ? max(threshold, h * float3(1.0 / 64.0, 1.0 / 64.0, 1.0 / 32.0) + 0.5 / 1023.0) : threshold;
    float a = 0;
    if (matches && any(abs(d) > tol)) {
        const float3 top = max(f, 1.0);
        const float3 need = d < 0 ? -d / max(h, 1e-4) : d / max(top - h, 1e-4);
        a = saturate(max(need.r, max(need.g, need.b)));
        // (flag 2 - set_hud_keep_check, development: kept only while the layer as it was still gives this frame over this
        // frame's HUD-less picture - within what counts as a difference, as hh_differs: the HUD unchanged there. Kept
        // regardless, a message sliding in left its letters' coverage at every place they had passed - and where the
        // HUD-less picture never meets the frame again (taken before the game's bloom: Enshrouded's glow round the
        // beacon) for 50 frames: ghost copies of "Return Beacon" stacked under it, capture 31)
        if (flags & 1) {
            const float4 p = (flags & 4) ? hu_prev_t.Load(int3(id.xy, 0)) : hu_ui_u[id.xy];
            const float3 again = h * (1.0 - p.a) + p.rgb, miss = abs(again - f);
            const bool same_hud = !(flags & 2) || max(miss.r, max(miss.g, miss.b)) <= max(2.0 * threshold, 0.02 * max(max(f.r, f.g), f.b));
            if (same_hud) a = max(a, p.a - 0.02);
        }
    }
    hu_ui_u[id.xy] = a > 0 ? float4(max(f - h * (1.0 - a), 0.0), a) : float4(0, 0, 0, 0);
}
RWTexture2D<float4> hk_hudless_u : register(u0);
[numthreads(8, 8, 1)] void cs_hudless_keep(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size) || hh_counts_u.Load(8) * 2 < out_size.x * out_size.y) return;
    hk_hudless_u[id.xy] = hh_frame_t.Load(int3(id.xy, 0));
}
// The HUD layer's 8x8 tiles with anything in them - coverage or colour (a glow laid over without coverage), any sign
// (scRGB): 1, else 0. Once per game frame, so that each refresh's warp reads the layer only there (ow_ui_at): a 4K layer
// in half floats is 64 MB, read whole by every refresh while the HUD covers a few percent of the screen. A group a tile, a
// thread a pixel (a thread a tile, reading its 64 in turn, took ~0.25 ms of each game frame at 4K - most of what it saves)
Texture2D<float4> ut_ui_t : register(t0);
RWTexture2D<uint> ut_tiles_u : register(u0);
groupshared uint ut_found_gs;
[numthreads(8, 8, 1)] void cs_ui_tiles(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 gid : SV_GroupID) {
    if (gi == 0) ut_found_gs = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < out_size) && any(ut_ui_t.Load(int3(id.xy, 0)) != 0)) InterlockedOr(ut_found_gs, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) ut_tiles_u[gid.xy] = ut_found_gs;
}
// The scenery under a HUD layer that has its colour (the add-on's layers; not a coverage alone): the frame with the layer
// taken back out - frame = scene (1 - a) + rgb solved for the scene - the picture the warp moves (as a game's own HUD-less
// one), the layer laid over it again where the HUD is (ow_over). Nothing faint is held and nothing guessed: a thin white
// ring (Armored Core VI's), a glow added without coverage (Cyberpunk's, DOOM's), a light plate come out of the scenery
// exactly and stay where they are, the scenery under them moving. Where the layer lets too little through, the scenery is
// not there to take: see cs_layer_hud's flag 2. In which values the game blends - its picture's own, or linear light (DOOM
// Eternal: decoded, blended, encoded) - is measured here: along the edges of the layer's faint parts the scenery taken
// out must go on as the scenery just outside it does; each way's misfit is summed (u1: [0] in the stored values, [4] in
// linear light, [8] the pixels, x1024) and the presenter takes the one that fits better (flag 1: linear). And whether the
// layer's colour is itself linear (flag 2 - RE Requiem: frame = encode(layer) where it is opaque, misfit 0.0012 against
// 0.25 taken as it is; DOOM's is encoded): where the layer is opaque the frame is the layer's colour alone - as it is, or
// encoded ([12], [16], the pixels [20]). A linear layer is blended in linear light. scRGB pictures are linear already
// (flag 32768): all the same. The scenery is kept as it comes out - half floats, nothing clamped - so taken out and laid
// back it is the frame again exactly where nothing moved, whatever way was taken (clamped to 8 bits, a way not yet
// measured darkened the menus' translucent panels - Requiem, until gameplay had measured it).
Texture2D<float4> lu_frame_t : register(t0);
Texture2D<float4> lu_ui_t : register(t1);
RWTexture2D<float4> lu_scene_u : register(u0);
RWByteAddressBuffer lu_seam_u : register(u1);
// (sRGB both ways, the sign kept and nothing clamped - see above)
float3 lu_lin(float3 c) {
    if (flags & 32768) return c;
    const float3 m = abs(c);
    return sign(c) * (m <= 0.04045 ? m / 12.92 : pow((m + 0.055) / 1.055, 2.4));
}
float3 lu_enc(float3 c) {
    if (flags & 32768) return c;
    const float3 m = abs(c);
    return sign(c) * (m <= 0.0031308 ? m * 12.92 : 1.055 * pow(m, 1.0 / 2.4) - 0.055);
}
float3 lu_scene(float3 f, float4 ui, bool lin, bool layer_lin) {
    const float through = max(1.0 - ui.a, 1.0 / 255.0);
    return lin ? lu_enc((lu_lin(f) - (layer_lin ? ui.rgb : lu_lin(ui.rgb))) / through) : (f - ui.rgb) / through;
}
[numthreads(1, 1, 1)] void cs_layer_seam_clear(uint3 id : SV_DispatchThreadID) { lu_seam_u.Store4(0, uint4(0, 0, 0, 0)); lu_seam_u.Store2(16, uint2(0, 0)); }
[numthreads(8, 8, 1)] void cs_layer_unblend(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float3 f = lu_frame_t.Load(int3(id.xy, 0)).rgb;
    const float4 ui = lu_ui_t.Load(int3(id.xy, 0));
    const bool drawn = ui.a > 0.0 || any(ui.rgb > 0.0);
    const bool layer_lin = (flags & 2) != 0;
    // (within range - flag 4 (dev, set_unblend_exact): as it comes, nothing clamped - laid back exactly where nothing moved,
    // but the layer's 8-bit rounding, grown under faint panels, came out of range and gave the fills behind the gun false
    // edges, +11% at 30 fps; within range the frame comes back exactly wherever the way is the game's - measured, see above)
    float3 scene = drawn ? lu_scene(f, ui, (flags & 1) || layer_lin, layer_lin) : f;
    if (!(flags & 4)) scene = (flags & 32768) ? max(scene, 0.0) : saturate(scene);
    lu_scene_u[id.xy] = float4(scene, 1.0);
    uint ignored;
    // (the layer's colour: where it is opaque, the frame against it as it is and encoded)
    if (ui.a > 0.99 && max(ui.r, max(ui.g, ui.b)) > 0.05) {
        lu_seam_u.InterlockedAdd(12, uint(dot(abs(f - ui.rgb), 1.0) * 1024.0), ignored);
        lu_seam_u.InterlockedAdd(16, uint(dot(abs(f - lu_enc(ui.rgb)), 1.0) * 1024.0), ignored);
        lu_seam_u.InterlockedAdd(20, 1, ignored);
        return;
    }
    // (the seam: a faint pixel of the layer - the scenery recoverable, see cs_layer_hud - beside one it does not touch)
    if (ui.a <= 0.0 || ui.a > 0.75) return;
    const float3 s0 = lu_scene(f, ui, false, false), s1 = lu_scene(f, ui, true, layer_lin);
    float m0 = 0, m1 = 0;
    uint n = 0;
    const int2 last = int2(out_size) - 1;
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 q = clamp(int2(id.xy) + int2(k == 0 ? -1 : k == 1 ? 1 : 0, k == 2 ? -1 : k == 3 ? 1 : 0), int2(0, 0), last);
        const float4 uq = lu_ui_t.Load(int3(q, 0));
        if (uq.a > 0.0 || any(uq.rgb > 0.0)) continue;
        const float3 fq = lu_frame_t.Load(int3(q, 0)).rgb;
        m0 += dot(abs(s0 - fq), 1.0); m1 += dot(abs(s1 - fq), 1.0);
        ++n;
    }
    if (n == 0) return;
    lu_seam_u.InterlockedAdd(0, uint(min(m0, 64.0) * 1024.0), ignored);
    lu_seam_u.InterlockedAdd(4, uint(min(m1, 64.0) * 1024.0), ignored);
    lu_seam_u.InterlockedAdd(8, n, ignored);
}

// The no-warp mask's boundaries smoothed (set_mask_smooth): cs_mask decides per rendered pixel - its pixels at the output
// are 3x3 blocks of one value where the game renders at a third of it (Enshrouded at 1280x720 on a 4K screen), and every
// boundary between what is held, carried and scenery came out in steps of whole rendered pixels: a pixelated contour
// round characters as they move against the scenery. Each output pixel takes the value with the most weight among the four
// rendered pixels around it - bilinear weights, each one's value read at its centre: the boundary follows the contour
// through the rendered grid. The HUD - decided per output pixel - stays as it is.
Texture2D<unorm float> ms_raw_t : register(t0);
RWTexture2D<unorm float> ms_mask_u : register(u0);
[numthreads(8, 8, 1)] void cs_mask_smooth(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float here = ms_raw_t.Load(int3(id.xy, 0));
    if (here > 0.99) { ms_mask_u[id.xy] = here; return; }  // (the HUD)
    const float2 uv = (float2(id.xy) + 0.5) / float2(out_size);
    const float2 q = clamp(uv * float2(rect.zw) - 0.5, 0, float2(rect.zw) - 1.001);
    const int2 i = int2(floor(q));
    const float2 f = q - floor(q);
    float v[4], w[4];
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 r = i + int2(k & 1, k >> 1);
        // (the rendered pixel's value at its centre; the HUD there is not its value - the pixel itself is then taken as is)
        const float c = ms_raw_t.Load(int3(min(uint2((float2(r) + 0.5) / float2(rect.zw) * float2(out_size)), out_size - 1), 0));
        v[k] = c > 0.99 ? here : c;
        w[k] = ((k & 1) ? f.x : 1.0 - f.x) * ((k >> 1) ? f.y : 1.0 - f.y);
    }
    float best = here, best_w = -1.0;
    [unroll] for (int a = 0; a < 4; ++a) {
        float sum = 0;
        [unroll] for (int b = 0; b < 4; ++b) sum += abs(v[b] - v[a]) < 0.004 ? w[b] : 0.0;
        if (sum > best_w) { best_w = sum; best = v[a]; }
    }
    ms_mask_u[id.xy] = best;
}

// Camera-attached pixels widened by 1 render px, at render resolution (R8), for the mask below.
Texture2D<float4> att_object_t : register(t0);
RWTexture2D<unorm float> att_u : register(u0);
// (flags 1 - set_progressive_exact: the group's 8 x 8 pixels and a pixel around them read once each into the group's memory - each
// pixel read its 9 in turn, 9 reads a pixel for 1.6. The same mask)
groupshared uint att_gs[10 * 10];
[numthreads(8, 8, 1)] void cs_attached(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (flags & 1) {
        for (uint k = gi; k < 100; k += 64) {
            const int2 q = clamp(int2(rect.xy) + int2(gid.xy * 8) + int2(k % 10, k / 10) - 1, int2(rect.xy), int2(rect.xy + rect.zw) - 1);
            att_gs[k] = att_object_t.Load(int3(q, 0)).w > 1.5 ? 1u : 0u;
        }
        GroupMemoryBarrierWithGroupSync();
        if (any(id.xy >= rect.zw)) return;
        const uint2 l = id.xy - gid.xy * 8;
        uint any_kept = 0;
        [unroll] for (int y = 0; y <= 2; ++y)
            [unroll] for (int x = 0; x <= 2; ++x) any_kept |= att_gs[(l.y + y) * 10 + l.x + x];
        att_u[int2(rect.xy + id.xy)] = any_kept ? 1.0 : 0.0;
        return;
    }
    if (any(id.xy >= rect.zw)) return;
    const int2 pr = int2(rect.xy + id.xy);
    bool keep = false;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x) {
            const int2 q = clamp(pr + int2(x, y), int2(rect.xy), int2(rect.xy + rect.zw) - 1);
            keep = keep || att_object_t.Load(int3(q, 0)).w > 1.5;
        }
    att_u[pr] = keep ? 1.0 : 0.0;
}
// MotionReference (FW_MOTION_REF, development - set_motion_reference): what moves with the screen, not with the world, from the
// game's own vectors alone - no detection, no shares. A pixel's motion to the previous frame (the game's vector) against where the
// camera alone takes it there (clip_to_prev at its depth): nearer to staying where it is than to the camera's motion, it moves with
// the screen - a third-person character turning with the camera, a first-person gun - and is kept off the camera's warp (u0, the
// attached mask cs_mask holds) and shown along its own motion on screen between game frames (u1, set_held_between's motion,
// uv per game frame). Only where the camera moves it a render pixel or more: under that both say the same. Widened by a render
// pixel (the outline blends it with what is behind), the widened pixels with their neighbour's motion. (RE Requiem recordings
// seq_15-19 and Cyberpunk 2077's seq_1-3, 2026-11-05: Leon aiming and a first-person gun and hands come out whole; Leon walking
// is partly both)
Texture2D<float> rp_depth_t : register(t0);
Texture2D<float2> rp_motion_t : register(t1);
RWTexture2D<unorm float> rp_att_u : register(u0);
RWTexture2D<float2> rp_move_u : register(u1);
// The share of the camera's motion a pixel's own vector shows: its motion projected on the camera's, 0 (stays on the screen) to 1
// (the world) - not a yes or no: walking, Leon's arm and back moved halfway, and cut either way they tore from the rest of him at
// random, flipping from pixel to pixel and frame to frame (seq_20, in game). As a share the warp moves each pixel that much of
// the camera's motion (cs_ref_frac into the stretch's follow - see cs_mask, ow_lands_by), neighbours together as their motion
// goes together (offline on seq_15-20 and Cyberpunk seq_1-2: position error and tears below both the cut and one choice per
// object, everywhere). 1 where the camera moves the pixel under a render pixel: there the share tells nothing.
Texture2D<float2> rp_share_t : register(t2);
float rp_follow(int2 p, out float2 rest, out float2 off_cam) {
    rest = 0; off_cam = 0;
    if (!(flags & 1) || any(p < int2(rect.xy)) || any(p >= int2(rect.xy + rect.zw))) return 1.0;
    const float2 uv = (float2(p - int2(rect.xy)) + 0.5) / float2(rect.zw);
    const float4 c = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, rp_depth_t.Load(int3(p, 0)), 1), clip_to_prev);
    const float2 px = float2(rect.zw);
    const float2 mv = rp_motion_t.Load(int3(min(p, int2(mv_size) - 1), 0)) * mv_scale;
    // (behind where the camera was: its motion is nothing the camera explains - share 0, all of it its own, and not scenery. As
    // share 1 the first-person gun, right in front of the lens, went with the camera at its depth whenever the player walked
    // backwards - the camera a frame before was ahead of it: the gun thrown 30-40 px and smeared, Cyberpunk seq_4 in game)
    if (c.w <= 1e-6) { rest = mv; off_cam = float2(2.0, 0.0) / px; return 0.0; }
    const float2 cam = (float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5) - uv) * px;
    const float cc = dot(cam, cam);
    float f = (cc < 1.0 || (flags & 2097152)) ? 1.0 : saturate(dot(mv * px, cam) / cc);
    // (smoothed - cs_share_weights, cs_share_rows/cols: the camera's part of the motion in pixels, smoothed, then read back as the
    // share of this pixel's camera motion)
    if ((flags & 8388608) && !(cc < 1.0)) f = saturate(dot(rp_share_t.Load(int3(p, 0)), cam) / cc);
    rest = mv - f * cam / px;
    off_cam = mv - cam / px;
    return f;
}
float rp_follow(int2 p, out float2 rest) { float2 off_cam; return rp_follow(p, rest, off_cam); }
// The rest of each pixel's own motion - what its share of the camera's leaves (u1: kPGunMove, to the previous frame), shown
// between game frames as the held were (set_held_between, ow_dev 256 and 65536: every pixel, see ow_gun_carried). Nothing is
// held then: held, the share's 0 moved by all its own motion beside a 0.01 moved by none of it but the camera's share - the
// lines along Leon's hair and arm in game, seq_21. With the rest a pixel's motion goes on from 0 to 1 without a step; what
// moves while the camera does not (an enemy walking) is interpolated by it too.
[numthreads(8, 8, 1)] void cs_ref_pick(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float2 rest, off_cam;
    rp_follow(int2(id.xy), rest, off_cam);
    // (and whether it moves on its own - by a render pixel or more: not scenery, kept out of the background memory - see
    // cs_mask's flag 32768. Against the camera's whole motion, not its share: the first-person gun, share 0 and still on the
    // screen, has no rest, and as scenery went into the memory - copies of it in the strip a strafe uncovered beside it,
    // Cyberpunk seq_6 in game)
    const bool moves = length(rest * float2(rect.zw)) >= 1.0;
    rp_att_u[id.xy] = (moves || length(off_cam * float2(rect.zw)) >= 1.0) ? 1.0 : 0.0;
    // (FW_REST_ALL, development: the rest below a render pixel too - TAA's and the vectors' own noise on still scenery)
    rp_move_u[id.xy] = (moves || (flags & 4194304)) ? rest : float2(0, 0);
}
// ...and every pixel's share, into the follow texture (u0: kPRamp, R8) the warp reads where nothing is held.
// (a half float, not 8 bits: a share is multiplied by the camera's motion at its pixel - the first-person gun's 1,600-3,800 px a
// frame in Cyberpunk - and its shares of 0.002-0.01 in steps of 1/255 moved bands of the hand ~10 px apart: tears across it
// along the bands, going forward - seq_3 in game)
RWTexture2D<float> rf_share_u : register(u0);
[numthreads(8, 8, 1)] void cs_ref_frac(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float2 rest;
    rf_share_u[id.xy] = rp_follow(int2(id.xy), rest);
}

// The memory's mask (set_motion_reference): the no-warp mask, and 0.73 - carried, not held - where a pixel moves on its own
// (cs_ref_pick's u0). Nothing is held then, and the memory took Leon's hair and the suppressor in as scenery and gave them back
// in the strip they uncovered: a second copy where they had been - seq_21 210, seq_23 162. At output resolution, as the mask.
Texture2D<float> mm_mask_t : register(t0);
Texture2D<float> mm_moving_t : register(t1);
RWTexture2D<unorm float> mm_u : register(u0);
[numthreads(8, 8, 1)] void cs_mem_mask(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(out_size);
    const int2 pr = int2(rect.xy) + int2(min(uint2(uv * float2(rect.zw)), rect.zw - 1));
    mm_u[id.xy] = max(mm_mask_t.Load(int3(id.xy, 0)), mm_moving_t.Load(int3(pr, 0)) > 0.5 ? 0.73 : 0.0);
}
// Depth where the game's vectors say otherwise (set_motion_reference): hair is drawn after the depth - Leon's strands carry his
// motion vectors to 0.1 px up to ~10 px out of his head, over the wall's depth (seq_21 210: 2249 px whose vector is not their depth's
// camera motion, 90 px apart). Warped at the wall's depth the camera's motion carried them off with the wall each refresh and the
// next frame put them back - the hair juddered in pure turns. A pixel its own depth does not explain takes the depth of a nearer
// one with its vector, within a render pixel (below it two motions are one to the warp): jump steps of groups_x, 16 to 1, so it
// reaches as far as the same motion goes on - one pixel to the next - and no farther.
Texture2D<float> dv_depth_t : register(t0);
Texture2D<float2> dv_motion_t : register(t1);
RWTexture2D<float> dv_depth_u : register(u0);
float2 dv_cam(int2 p, float z) {
    const float2 uv = (float2(p - int2(rect.xy)) + 0.5) / float2(rect.zw);
    const float4 c = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, z, 1), clip_to_prev);
    return c.w > 1e-6 ? (float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5) - uv) * float2(rect.zw) : float2(1e6, 1e6);
}
float2 dv_mv(int2 p) { return dv_motion_t.Load(int3(min(p, int2(mv_size) - 1), 0)) * mv_scale * float2(rect.zw); }
[numthreads(8, 8, 1)] void cs_depth_vec(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    const int2 p = int2(id.xy);
    const float z = dv_depth_t.Load(int3(p, 0));
    dv_depth_u[p] = z;
    if (!(flags & 1) || any(p < int2(rect.xy)) || any(p >= int2(rect.xy + rect.zw))) return;
    const float2 mv = dv_mv(p);
    if (length(mv - dv_cam(p, z)) <= 1.0) return;
    const int step = int(groups_x);
    float best = z;
    [unroll] for (int k = 0; k < 9; ++k) {
        if (k == 4) continue;
        const int2 q = p + int2(k % 3 - 1, k / 3 - 1) * step;
        if (any(q < int2(rect.xy)) || any(q >= int2(rect.xy + rect.zw))) continue;
        const float zq = dv_depth_t.Load(int3(q, 0));
        if (!((flags & 16) ? zq > best : zq < best)) continue;
        if (length(dv_mv(q) - mv) <= 1.0) best = zq;
    }
    dv_depth_u[p] = best;
}

// The shares smoothed (set_motion_reference, the default): measured per pixel, the parts of one body took different shares
// - Leon's shoulder 0.3 beside his back 0.6 - and with the camera shown ahead of where it last moved they split apart by the
// difference times that motion: the wall's flashlight glow in the gap across his shoulder (seq_23 162, in game). One share for
// all instead - the whole warp - dragged the first-person gun with every step and turn (Cyberpunk, in game; seq_1 its error
// x7.7). Here two neighbours that move together - their game vectors within a render pixel - keep shares that move them apart by
// about a render pixel at most for a frame of the camera's motion: an edge-aware recursive filter (a domain transform) whose
// reach is that motion at the pixel, cut where the vectors part - the gun against the world, Leon against the wall keep their own.
// Weights first (u1: right, down), then rows and columns in place on u0, twice.
// What is smoothed is the camera's part of each pixel's motion in render pixels (share x camera motion), not the share: a share
// is multiplied by the camera's motion at its pixel, and the first-person gun's is 1,600-3,800 px a frame in Cyberpunk against
// the world's few - the world's shares of 1 smoothed into the gun beside it (their vectors within a pixel near the screen's
// centre) moved it hundreds of pixels apart, in vertical stripes, shown with the camera ahead and the gun held back (in game,
// FW_MATCH on seq_2). In pixels nothing is larger than the motion it came from.
RWTexture2D<float2> ss_share_u : register(u0);
RWTexture2D<float2> ss_a_u : register(u1);
float ss_a(int2 p, float2 m, float2 c, int2 q) {
    if (any(q < int2(rect.xy)) || any(q >= int2(rect.xy + rect.zw))) return 0.0;
    const float2 mq = dv_mv(q);
    if (length(mq - m) > 1.0) return 0.0;
    const float e = max(max(length(c), length(dv_cam(q, dv_depth_t.Load(int3(q, 0))))), 1.0);
    return exp(-1.0 / e);
}
[numthreads(8, 8, 1)] void cs_share_weights(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    const int2 p = int2(id.xy);
    if (any(p < int2(rect.xy)) || any(p >= int2(rect.xy + rect.zw))) { ss_a_u[p] = float2(0, 0); return; }
    const float2 m = dv_mv(p), c = dv_cam(p, dv_depth_t.Load(int3(p, 0)));
    ss_a_u[p] = float2(ss_a(p, m, c, p + int2(1, 0)), ss_a(p, m, c, p + int2(0, 1)));
}
// (the raw share, into u0 as a float - see rp_follow)
RWTexture2D<float2> sr_raw_u : register(u0);
[numthreads(8, 8, 1)] void cs_ref_raw(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float2 rest;
    const float f = rp_follow(int2(id.xy), rest);
    const float2 mv = rp_motion_t.Load(int3(min(int2(id.xy), int2(mv_size) - 1), 0)) * mv_scale;
    sr_raw_u[id.xy] = (mv - rest) * float2(rect.zw);  // (f x the camera's motion, in render pixels)
}
Texture2D<float2> ss_a_t : register(t0);
[numthreads(64, 1, 1)] void cs_share_rows(uint3 id : SV_DispatchThreadID) {
    if (id.x >= rect.w) return;
    const int y = int(rect.y + id.x), x0 = int(rect.x), x1 = int(rect.x + rect.z) - 1;
    float2 v = ss_share_u[int2(x0, y)];
    [loop] for (int x = x0 + 1; x <= x1; ++x) {
        const float a = ss_a_t.Load(int3(x - 1, y, 0)).x;
        v = lerp(ss_share_u[int2(x, y)], v, a);
        ss_share_u[int2(x, y)] = v;
    }
    [loop] for (int x2 = x1 - 1; x2 >= x0; --x2) {
        const float a = ss_a_t.Load(int3(x2, y, 0)).x;
        v = lerp(ss_share_u[int2(x2, y)], v, a);
        ss_share_u[int2(x2, y)] = v;
    }
}
[numthreads(64, 1, 1)] void cs_share_cols(uint3 id : SV_DispatchThreadID) {
    if (id.x >= rect.z) return;
    const int x = int(rect.x + id.x), y0 = int(rect.y), y1 = int(rect.y + rect.w) - 1;
    float2 v = ss_share_u[int2(x, y0)];
    [loop] for (int y = y0 + 1; y <= y1; ++y) {
        const float a = ss_a_t.Load(int3(x, y - 1, 0)).y;
        v = lerp(ss_share_u[int2(x, y)], v, a);
        ss_share_u[int2(x, y)] = v;
    }
    [loop] for (int y2 = y1 - 1; y2 >= y0; --y2) {
        const float a = ss_a_t.Load(int3(x, y2, 0)).y;
        v = lerp(ss_share_u[int2(x, y2)], v, a);
        ss_share_u[int2(x, y2)] = v;
    }
}

// Sight reticles (option): a reticle the game draws without depth or motion vectors of its own (a red dot on a
// sight's glass) has the scenery's behind it, so the warp moves it with the scenery and every game frame snaps it
// back onto the gun - it skips while turning. What is on the glass (reticle, its glow, reflections) is treated as
// a layer fixed to the gun and added on top of the scenery seen through it: estimated per game frame inside the
// sight's window (enclosed by the held character/weapon), and the warp moves only the scenery under it (the frame
// minus the layer) and adds the layer back where the gun shows it. Nothing is held: no mask edges.
// Sizes are shares of the screen height (the values that worked at 4K, scaled): coarse cells of groups_x render px
// (0.55% of the height; mv_size: their grid).
static const int kRetTrack = 8, kRetTrackN = (2 * 8 + 1) * (2 * 8 + 1);  // (cs_ret_align's shifts)
static const int2 kRetDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(1, -1), int2(-1, 1), int2(-1, -1)};
// Per cell: the held pixels' mean on-screen motion to the previous frame (output px), how many there are, and the nearest
// one's nearness (32 steps per doubling of the distance, as the share's: flag 16 reversed depth).
Texture2D<float4> rc_object_t : register(t0);
Texture2D<float> rc_depth_t : register(t1);
RWTexture2D<float4> rc_cells_u : register(u0);
// Only near the screen's centre: a sight's window is accepted only where its box - at most `threshold` cells (the reach) each
// way from the window cell - takes in the centre, give or take the sway (see cs_ret_enclose); no cell farther than reach + sway
// from it on either axis can be, and the cells' map is read only within one reach more. Beyond those the passes write what a
// cell with nothing there gets, without its loads - the same maps (the user, 2026-11-20: search only where it is accepted).
bool ret_out_of_reach(uint2 id, float reaches) {
    if (!(flags & 1048576u)) return false;  // (set_progressive_exact off: every cell, as before)
    const float2 centre = float2(rect.zw) * 0.5 / float(max(groups_x, 1u));
    const float sway = 0.05 * float(rect.w) / float(max(groups_x, 1u));
    return any(abs(float2(id) + 0.5 - centre) > threshold * reaches + sway + 1.0);
}
[numthreads(8, 8, 1)] void cs_ret_cells(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size)) return;
    if (ret_out_of_reach(id.xy, 2.0)) { rc_cells_u[id.xy] = float4(0, 0, 0, 0); return; }
    float2 sum = 0;
    float n = 0, nearest = 0;
    [loop] for (uint y = 0; y < groups_x; ++y)
        [loop] for (uint x = 0; x < groups_x; ++x) {
            const uint2 p = id.xy * groups_x + uint2(x, y);
            if (any(p >= rect.zw)) continue;
            const int2 pr = int2(rect.xy + p);
            const float4 o = rc_object_t.Load(int3(pr, 0));
            if (o.w < 1.5) continue;
            const float2 uv = (float2(p) + 0.5) / float2(rect.zw);
            const float d = rc_depth_t.Load(int3(pr, 0));
            nearest = max(nearest, saturate((log2(max((flags & 16) ? d : 1.0 - d, 1e-12)) + 30.0) / 32.0));
            const float4 pv = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev);
            const float2 cam = pv.w > 0 ? float2(pv.x / pv.w * 0.5 + 0.5, 0.5 - pv.y / pv.w * 0.5) - uv : float2(0, 0);
            sum += (o.xy / float2(rect.zw) + cam) * float2(out_size);  // its own motion plus the camera's (see cs_analyze)
            n += 1;
        }
    rc_cells_u[id.xy] = float4(n > 0 ? sum / n : float2(0, 0), n, nearest);
}
// The same for cells of up to 8 px (render heights up to ~1545) without a loop: first whether the cell holds anything attached
// at all - 64 loads with nothing between them; most cells hold nothing - then its pixels in the loop's order, each taken or
// not: the same values, bit for bit (the cells hashed over AC6, Metro and the synthetic clips, 2026-11-11). The loop above was
// what cost: 36-49 loads one after the other a thread took 2-5x as long as these 64-192 (it did with nothing attached too,
// and nothing without the loads). Pixels past the cell's own (cells under 8 px) and past the frame are read and not counted.
[numthreads(8, 8, 1)] void cs_ret_cells_flat(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size)) return;
    if (ret_out_of_reach(id.xy, 2.0)) { rc_cells_u[id.xy] = float4(0, 0, 0, 0); return; }  // (see ret_out_of_reach)
    bool any_on = false;
    [unroll] for (uint yy = 0; yy < 8; ++yy)
        [unroll] for (uint xx = 0; xx < 8; ++xx) {
            const uint2 q = id.xy * groups_x + uint2(xx, yy);
            const bool inside = xx < groups_x && yy < groups_x && all(q < rect.zw);
            const float w = rc_object_t.Load(int3(rect.xy + min(q, rect.zw - 1), 0)).w;
            any_on = any_on || (inside && !(w < 1.5));
        }
    float2 sum = 0;
    float n = 0, nearest = 0;
    [branch] if (any_on) {
        [unroll] for (uint y = 0; y < 8; ++y)
            [unroll] for (uint x = 0; x < 8; ++x) {
                const uint2 p = id.xy * groups_x + uint2(x, y);
                const bool inside = x < groups_x && y < groups_x && all(p < rect.zw);
                const int2 pr = int2(rect.xy + min(p, rect.zw - 1));
                const float4 o = rc_object_t.Load(int3(pr, 0));
                const float2 uv = (float2(p) + 0.5) / float2(rect.zw);
                const float d = rc_depth_t.Load(int3(pr, 0));
                const float4 pv = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev);
                const float2 cam = pv.w > 0 ? float2(pv.x / pv.w * 0.5 + 0.5, 0.5 - pv.y / pv.w * 0.5) - uv : float2(0, 0);
                [flatten] if (inside && !(o.w < 1.5)) {
                    nearest = max(nearest, saturate((log2(max((flags & 16) ? d : 1.0 - d, 1e-12)) + 30.0) / 32.0));
                    sum += (o.xy / float2(rect.zw) + cam) * float2(out_size);
                    n += 1;
                }
            }
    }
    rc_cells_u[id.xy] = float4(n > 0 ? sum / n : float2(0, 0), n, nearest);
}
// Per cell: enclosed by held cells (z 1), the gun's motion there (xy: the mean of the 8 held cells met) and how near the
// frame around it is (w: the farthest of the 8 cells met, each by its nearest pixel).
// threshold: the reach in cells. Only a window that holds the screen's centre, give or take the gun's sway (5% of the
// height): a sight is aimed with. The box the frame encloses along the 4 axes must take in the centre. A gap a third-person
// character encloses - between an arm and the body, in the hair - was taken for a sight's window too (Enshrouded: the
// reticle layers made, 128 MB at 4K, in a game with no sights); an over-the-shoulder camera keeps the centre off the
// character.
Texture2D<float4> re_cells_t : register(t0);
RWTexture2D<float4> re_encl_u : register(u0);
RWByteAddressBuffer re_buf_u : register(u1);  // (the window cells counted: see cs_ret_args)
[numthreads(8, 8, 1)] void cs_ret_enclose(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size)) return;
    float4 r = 0;
    if (!ret_out_of_reach(id.xy, 1.0) && re_cells_t.Load(int3(id.xy, 0)).z < 0.5) {  // (see ret_out_of_reach)
        const int reach = int(threshold);
        float2 g = 0;
        float frame = 1.0;
        uint hits = 0;
        float4 axes = 0;  // (the frame's distance to the right, left, down, up)
        [loop] for (uint i = 0; i < 8 && hits == i; ++i) {
            [loop] for (int k = 1; k <= reach; ++k) {
                const int2 q = int2(id.xy) + kRetDirs[i] * k;
                if (any(q < 0) || any(q >= int2(mv_size))) break;
                const float4 c = re_cells_t.Load(int3(q, 0));
                if (c.z > 0.5) {
                    g += c.xy; frame = min(frame, c.w); ++hits;
                    if (i == 0) axes.x = float(k); else if (i == 1) axes.y = float(k);
                    else if (i == 2) axes.z = float(k); else if (i == 3) axes.w = float(k);
                    break;
                }
            }
        }
        const float2 centre = float2(rect.zw) * 0.5 / float(max(groups_x, 1u));
        const float sway = 0.05 * float(rect.w) / float(max(groups_x, 1u));
        const float2 lo = float2(id.xy) + 0.5 - float2(axes.y, axes.w) - sway, hi = float2(id.xy) + 0.5 + float2(axes.x, axes.z) + sway;
        if (hits == 8 && all(centre >= lo) && all(centre <= hi)) {
            r = float4(g / 8.0, 1, frame);
            // (counted - a sight's window seen, the layers made and the passes run - only within a small circle round the
            // screen's centre: 8% of the height, the sway and the recoil's kick. The box alone let a gap beside Armored
            // Core VI's machine through - its frame spans the centre - and the layers were made, 128 MB at 4K, in a game
            // with no sights. A sight is aimed with: its glass is on the centre. The window's other cells are kept as
            // they were - a wide scope's whole glass carries the layer)
            const float circle = 0.08 * float(rect.w) / float(max(groups_x, 1u));
            uint ignored;
            if (length(float2(id.xy) + 0.5 - centre) <= circle) re_buf_u.InterlockedAdd(uint(kRetTrackN + 3) * 4, 1, ignored);
        }
    }
    re_encl_u[id.xy] = r;
}
// Where the reticle went: it does not move with the sight's frame (projected to infinity, it follows where the gun
// points, not the frame's sway and bob - measured at 4K: 0-4 px while the frame moved up to 11). The previous layer
// is lined up with this frame: for each of 17 x 17 shifts within +-0.37% of the screen height (+-8 px at 4K), the
// layer's weight times this frame's brightness where it would be now, summed (fixed point, one sum per shift, and
// the weight in the last); cs_ret_pick takes the best, refined to a fraction of a step, and cs_ret_shift hands it to
// the cells (xy: the motion to the previous frame).
float ret_track_step() { return float(out_size.y) / 2160.0; }  // output px per shift step
SamplerState ra_linear : register(s0);
Texture2D<float4> ra_cur_t : register(t0);
Texture2D<float4> ra_hist_t : register(t1);
RWByteAddressBuffer ra_buf_u : register(u1);
groupshared uint ra_sums[kRetTrackN + 1];
groupshared uint ra_any;
[numthreads(8, 8, 1)] void cs_ret_align(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    // every second pixel each way, where the previous layer has something - a group without any stops here (the layer
    // is a sight's glass: nearly all of the screen has none, and each group cleared and summed its 290 counters anyway)
    float w = 0;
    if (all(id.xy < out_size) && ((id.x | id.y) & 1) == 0) {
        const float4 l = ra_hist_t.Load(int3(id.xy, 0));
        w = max(max(l.r, l.g), l.b);
    }
    if (gi == 0) ra_any = 0;
    GroupMemoryBarrierWithGroupSync();
    if (w > 0.05) InterlockedOr(ra_any, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (ra_any == 0) return;
    for (uint k = gi; k <= uint(kRetTrackN); k += 64) ra_sums[k] = 0;
    GroupMemoryBarrierWithGroupSync();
    {
        if (w > 0.05) {
            uint ignored;
            InterlockedAdd(ra_sums[kRetTrackN], uint(w * 1024.0), ignored);
            [loop] for (int dy = -kRetTrack; dy <= kRetTrack; ++dy)
                [loop] for (int dx = -kRetTrack; dx <= kRetTrack; ++dx) {
                    const float2 q = (float2(id.xy) + 0.5 + float2(dx, dy) * ret_track_step()) / float2(out_size);
                    const float v = dot(seen(ra_cur_t.SampleLevel(ra_linear, q, 0).rgb), float3(0.299, 0.587, 0.114));
                    InterlockedAdd(ra_sums[(dy + kRetTrack) * (2 * kRetTrack + 1) + dx + kRetTrack], uint(w * saturate(v) * 1024.0), ignored);
                }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint k2 = gi; k2 <= uint(kRetTrackN); k2 += 64) {
        uint ignored;
        if (ra_sums[k2] != 0) ra_buf_u.InterlockedAdd(k2 * 4, ra_sums[k2], ignored);
    }
}
// The two passes over the whole screen (cs_ret_align, cs_ret_layer) only while a sight's window has been seen in the last 3
// game frames (the layer's two textures take turns: both written once more with nothing in them, then left so): their
// dispatches (u0, at 0 and 16) from the window cells cs_ret_enclose counted (u1 at kRetTrackN + 3; + 4: the frames
// seen, a bit each). flags 4: run them anyway (just switched on - the textures may hold an old layer). At 28: this frame's
// window cells, for the CPU (see ret_seen_bits_).
RWByteAddressBuffer ry_args_u : register(u0);
RWByteAddressBuffer ry_buf_u : register(u1);
[numthreads(1, 1, 1)] void cs_ret_args(uint3 id : SV_DispatchThreadID) {
    const uint seen = ((ry_buf_u.Load(uint(kRetTrackN + 4) * 4) << 1) | (ry_buf_u.Load(uint(kRetTrackN + 3) * 4) > 0 ? 1u : 0u)) & 7u;
    ry_buf_u.Store(uint(kRetTrackN + 4) * 4, (flags & 4) ? 7u : seen);
    ry_args_u.Store(28, ry_buf_u.Load(uint(kRetTrackN + 3) * 4));
    ry_buf_u.Store(uint(kRetTrackN + 3) * 4, 0);
    const uint3 groups = (seen != 0 || (flags & 4)) ? uint3((out_size + 7) / 8, 1) : uint3(0, 0, 0);
    ry_args_u.Store3(0, groups);
    ry_args_u.Store3(16, groups);
}
RWByteAddressBuffer rp_buf_u : register(u0);
[numthreads(1, 1, 1)] void cs_ret_pick(uint3 id : SV_DispatchThreadID) {
    const int n = 2 * kRetTrack + 1;
    uint best = 0;
    int at = (kRetTrackN - 1) / 2;
    [loop] for (int k = 0; k < kRetTrackN; ++k) {
        const uint v = rp_buf_u.Load(uint(k) * 4);
        if (v > best) { best = v; at = k; }
    }
    float2 shift = 0;
    // (a layer to line up: ~256 px of it at 4K, every fourth one sampled - fewer at lower resolutions)
    const float step = ret_track_step();
    const bool enough = float(rp_buf_u.Load(uint(kRetTrackN) * 4)) > max(64.0 * step * step, 8.0) * 1024.0;
    if (enough) {
        const int bx = at % n, by = at / n;
        shift = float2(bx - kRetTrack, by - kRetTrack);
        // a fraction of a pixel from the neighbours (parabola through three)
        if (bx > 0 && bx < n - 1) {
            const float l = rp_buf_u.Load(uint(at - 1) * 4), c = best, r = rp_buf_u.Load(uint(at + 1) * 4);
            const float den = l - 2 * c + r;
            if (den < 0) shift.x += clamp(0.5 * (l - r) / den, -0.5, 0.5);
        }
        if (by > 0 && by < n - 1) {
            const float u = rp_buf_u.Load(uint(at - n) * 4), c = best, d = rp_buf_u.Load(uint(at + n) * 4);
            const float den = u - 2 * c + d;
            if (den < 0) shift.y += clamp(0.5 * (u - d) / den, -0.5, 0.5);
        }
    }
    rp_buf_u.Store2(uint(kRetTrackN + 1) * 4, asuint(shift * step));
    [loop] for (int k2 = 0; k2 <= kRetTrackN; ++k2) rp_buf_u.Store(uint(k2) * 4, 0);
}
RWTexture2D<float4> rs_encl_u : register(u0);
RWByteAddressBuffer rs_buf_u : register(u1);
[numthreads(8, 8, 1)] void cs_ret_shift(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size)) return;
    const float2 shift = asfloat(rs_buf_u.Load2(uint(kRetTrackN + 1) * 4));
    float4 e = rs_encl_u[id.xy];
    e.xy = -shift;  // (the motion to the previous frame)
    // (a sight's glass is one piece around the screen's centre: a cell with window cells all the way to it, the small circle of
    // cs_ret_enclose. Cells that only passed that pass's box took a layer of their own from anything: stray gaps between the
    // specks of RE2's character mask, blocks of old colour on the floor far from any sight, 2026-10-30)
    if (e.z > 0.5) {
        const float2 centre = float2(rect.zw) * 0.5 / float(max(groups_x, 1u));
        const float circle = 0.08 * float(rect.w) / float(max(groups_x, 1u));
        const float2 from = float2(id.xy) + 0.5, way = centre - from;
        const int steps = int(ceil(max(abs(way.x), abs(way.y))));
        [loop] for (int k = 1; k < steps; ++k) {
            const float2 at = from + way * (float(k) / float(steps));
            if (length(at - centre) <= circle) break;
            if (rs_encl_u[int2(at)].z < 0.5) { e.z = 0; break; }
        }
    }
    rs_encl_u[id.xy] = e;
}
// The layer per output pixel (rgb; a: how well it has agreed lately), in this game frame's screen space. t0/t1:
// this game frame's picture and the previous one's (both HUD-less when the previous one is), t2 depth, t3 the held
// character/weapon (render px, widened), t4 the cells above, t5 the previous frame's layer. u0: the layer - the next
// frame's history, and what the warp reads (the two take turns: the one written last is the frame's). Flag 2: no
// history yet.
// The residual - this frame minus the previous one where the scenery came from - is the layer plus what that
// prediction got wrong (scenery just uncovered, blur, grain). The layer, carried along with the gun, takes in a
// residual that agrees with it, and one that does not the less the longer it has agreed: a new reticle is learned
// within a few frames, a one-frame error barely touches a learned one. Not where the scenery came from clearly more
// layer than this pixel has (taking out the previous frame's reticle there, slightly off, left a copy of it one
// scenery motion away - the same offset frame after frame in a steady turn, so it agreed and was learned: ghost
// rings); the reticle's own pixels keep learning over its glow. Light added only (reticles and their glow).
Texture2D<float4> rl_cur_t : register(t0);
Texture2D<float4> rl_prev_t : register(t1);
Texture2D<float> rl_depth_t : register(t2);
Texture2D<unorm float> rl_att_t : register(t3);
Texture2D<float4> rl_encl_t : register(t4);
Texture2D<float4> rl_hist_t : register(t5);
RWTexture2D<float4> rl_layer_u : register(u0);
// (u1: per cell, the last game frame this texture held a layer there - mv_scale: asuint, x the game frame this texture was
// last written in, y this one. A group of pixels whose cells - and their neighbours, as the test per pixel below - are
// neither in a sight's window nor hold anything from that last time has nothing to do: all of the screen but a window.)
RWTexture2D<uint> rl_dirty_u : register(u1);
SamplerState rl_linear : register(s0);
groupshared uint rl_needed;
groupshared uint rl_marks[4];  // (the group's cells - 2 x 2 at most - that got a layer this frame: marked once each)
void rl_store(uint2 pid, int2 cell_first);
[numthreads(8, 8, 1)] void cs_ret_layer(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 gid : SV_GroupID) {
    if (gi == 0) { rl_needed = 0; rl_marks[0] = rl_marks[1] = rl_marks[2] = rl_marks[3] = 0; }
    GroupMemoryBarrierWithGroupSync();
    {
        // (a cell each, up to 8 x 8 of them)
        uint cw, ch;
        rl_encl_t.GetDimensions(cw, ch);
        const float2 to_render = float2(rect.zw) / float2(out_size);
        const int2 c0 = max(int2(float2(gid.xy * 8) * to_render) / int(groups_x) - 1, int2(0, 0));
        const int2 c1 = min(int2((float2(gid.xy * 8) + 8.0) * to_render) / int(groups_x) + 1, int2(cw, ch) - 1);
        const int2 q = c0 + int2(gi & 7, gi >> 3);
        if (all(q <= c1) && (rl_encl_t.Load(int3(q, 0)).z > 0.5 || rl_dirty_u[q] >= asuint(mv_scale.x))) rl_needed = 1;
    }
    GroupMemoryBarrierWithGroupSync();
    if (rl_needed == 0) return;
    const int2 cell_first = int2(float2(gid.xy * 8) * float2(rect.zw) / float2(out_size)) / int(groups_x);
    rl_store(id.xy, cell_first);
    GroupMemoryBarrierWithGroupSync();
    if (gi < 4 && rl_marks[gi] != 0) InterlockedMax(rl_dirty_u[cell_first + int2(gi & 1, gi >> 1)], asuint(mv_scale.y));
}
void rl_store(uint2 pid, int2 cell_first) {
    const uint3 id = uint3(pid, 0);
    if (any(id.xy >= out_size)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(out_size);
    const int2 pr = int2(rect.xy) + int2(min(uint2(uv * float2(rect.zw)), rect.zw - 1));
    const int2 cell = int2(uint2(pr - int2(rect.xy)) / groups_x);
    float4 en = rl_encl_t.Load(int3(cell, 0));
    // (the cells next to the window count too, where they are not gun themselves: reticle parts touching the gun - a
    // chevron on the front post - are in cells the gun also reaches)
    if (en.z < 0.5) {
        uint cw, ch;
        rl_encl_t.GetDimensions(cw, ch);
        [unroll] for (uint i = 0; i < 8; ++i) {
            const int2 q = clamp(cell + kRetDirs[i], int2(0, 0), int2(cw, ch) - 1);
            if (rl_encl_t.Load(int3(q, 0)).z > 0.5) en.z = 1;
        }
    }
    float4 L = 0;
    if (en.z > 0.5 && rl_att_t.Load(int3(pr, 0)) < 0.5) {
        // carried along with the reticle (en.xy: its motion to the previous frame, output px, see cs_ret_align)
        if (!(flags & 2)) L = rl_hist_t.SampleLevel(rl_linear, uv + en.xy / float2(out_size), 0);
        const float4 pv = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, rl_depth_t.Load(int3(pr, 0)), 1), clip_to_prev);
        if (pv.w > 0) {
            const float2 from = float2(pv.x / pv.w * 0.5 + 0.5, 0.5 - pv.y / pv.w * 0.5);  // where the scenery was
            const int2 fr = int2(rect.xy) + int2(min(uint2(saturate(from) * float2(rect.zw)), rect.zw - 1));
            // (not scenery that was behind the gun or off the screen: the previous frame does not show it)
            const float3 before = (flags & 2) ? float3(0, 0, 0) : rl_hist_t.SampleLevel(rl_linear, from, 0).rgb;
            const float here = max(max(L.r, L.g), L.b);
            if (all(from > 0) && all(from < 1) && rl_att_t.Load(int3(fr, 0)) < 0.5 && max(max(before.r, before.g), before.b) < 0.03 + 0.5 * here) {
                const float3 r = rl_cur_t.Load(int3(id.xy, 0)).rgb - (rl_prev_t.SampleLevel(rl_linear, from, 0).rgb - before);
                const float3 d = r - L.rgb;
                const float tol = 0.06 + 0.15 * max(max(abs(L.r), abs(L.g)), abs(L.b));
                if (max(max(abs(d.r), abs(d.g)), abs(d.b)) < tol) {
                    L.rgb += 0.5 * d;
                    L.a = min(1.0, L.a + 0.2);
                } else {
                    L.rgb += (0.5 * (1.0 - L.a) * (1.0 - L.a) + 0.05) * d;
                    L.a *= 0.7;
                }
                L.rgb = max(L.rgb, 0.0);
            }
        }
    }
    rl_layer_u[id.xy] = L;
    if (any(L != 0)) {
        const int2 k = clamp(cell - cell_first, int2(0, 0), int2(1, 1));
        rl_marks[k.y * 2 + k.x] = 1;
    }
}

// Stretch around the character/weapon (option, XPAR engine): how far each render pixel is from the
// camera-attached ones, as a share of the stretch width mv_size.x (render px, up to 32): 0 next to them,
// 1 from the width on. Two passes: the distance along rows (px / 255), then the Euclidean one.
Texture2D<unorm float> ramp_att_t : register(t0);
Texture2D<unorm float> ramp_row_t : register(t0);
RWTexture2D<unorm float> ramp_u : register(u0);
[numthreads(8, 8, 1)] void cs_ramp_rows(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    const int2 pr = int2(rect.xy + id.xy);
    const int b = int(clamp(mv_size.x, 1u, 32u));
    int best = b;
    [loop] for (int x = -b; x <= b; ++x) {
        const int px = pr.x + x;
        if (px >= int(rect.x) && px < int(rect.x + rect.z) && abs(x) < best && ramp_att_t.Load(int3(px, pr.y, 0)) > 0.5)
            best = abs(x);
    }
    ramp_u[pr] = float(best) / 255.0;
}
[numthreads(8, 8, 1)] void cs_ramp(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    const int2 pr = int2(rect.xy + id.xy);
    const int b = int(clamp(mv_size.x, 1u, 32u));
    float best = float(b * b);
    [loop] for (int y = -b; y <= b; ++y) {
        const int py = pr.y + y;
        if (py < int(rect.y) || py >= int(rect.y + rect.w)) continue;
        const float dx = round(ramp_row_t.Load(int3(pr.x, py, 0)) * 255.0);
        best = min(best, dx * dx + float(y * y));
    }
    ramp_u[pr] = saturate(sqrt(best) / float(b));
}

// No-warp mask (output resolution, R8): HUD (score, widened by 1 px for anti-aliased edges) and
// camera-attached pixels (widened by 1 render px, see cs_attached). A second one for the XPAR warp (u1):
// 1 held; elsewhere 0.9 * (1 - the share of the warp's motion applied there) - with the stretch (flag
// 128, t3 the distance share from cs_ramp) less and less towards the character/weapon, otherwise all.
Texture2D<float> mask_score_t : register(t0);
Texture2D<float> mask_attached_t : register(t1);
Texture2D<float> mask_world_t : register(t2);  // combined HUD detection (flag 64): see cs_hud_world
// (t3: the stretch's distance share - flag 128, R8, in x - or, with the share, the sight windows - flag 2048, see mask_in_sight)
Texture2D<float4> mask_ramp_t : register(t3);
Texture2D<unorm float> mask_tiles_t : register(t4);  // (flag 256) tiles of HUD the learned map confirms (cs_hud_spread)
// (flag 512: t5, the shares of the input's turn and of the rest each render pixel follows, Renderer::follow_share - bilinear
// at uv)
Texture2D<float4> mask_share_t : register(t5);
// (flag 2048, with the share: t3 - mask_ramp_t - the sight windows found this frame, cs_ret_enclose, per cell of groups_x render px)
// Inside a sight's window - within 2 cells of one - what this frame's analysis finds attached (widened by a render pixel,
// t1): a reticle drawn small on the glass (S.T.A.L.K.E.R. 2's red dot: the gun's motion at its centre, the scenery's motion
// and distance in its glow and ring) takes the scenery's share where the share is spread at that distance - it moved
// with the turn, a second dot and ring and the frame's inner edge beside the real ones. Held there, as before the share.
// Only what is farther than the window's frame, by 10% or more (the frame's farthest side, its nearest pixels): on the glass
// is what the game draws at the distance of the scenery behind, or past it (the front sight's ring). A gap in a character
// enclosed by itself - between strands of hair, fingers - is a window too, but what borders it is as near as what encloses
// it: held, RE2 Claire's hair and hands came apart in straight-edged cracks while the rest of her moved with her share.
float mask_near(float w);
bool mask_in_sight(int2 pr) {
    if (!(flags & 2048) || !(flags & 8) || mask_attached_t.Load(int3(pr, 0)) < 0.5) return false;
    uint cw, ch;
    mask_ramp_t.GetDimensions(cw, ch);
    const int2 c = (pr - int2(rect.xy)) / int(max(groups_x, 1u));
    const float near = mask_near(mask_share_t.Load(int3(pr, 0)).w);
    [loop] for (int dy = -2; dy <= 2; ++dy)
        [loop] for (int dx = -2; dx <= 2; ++dx) {
            const int2 q = clamp(c + int2(dx, dy), int2(0, 0), int2(cw, ch) - 1);
            const float4 e = mask_ramp_t.Load(int3(q, 0));
            if (e.z > 0.5 && near < e.w - 0.15 / 32.0) return true;
        }
    return false;
}
// Next to what the share holds (a render pixel away, any of the 8): the outline. Its pixels blend the held thing's colour
// with what is behind, and many carry what is behind's distance and motion - spread by distance, they took the scenery's
// share and slid off with it, a ghost of the outline left in the scenery (Cyberpunk's gun and hand while turning, RE2's
// character, a car's dashboard ornament). Held with it, as the widened attached mask held them before the share.
// (the share's w: the nearness, and whether the camera carries it - see cs_share_up)
float mask_near(float w) { return 2.0 * (w >= 0.5 ? w - 0.5 : w); }
bool mask_carried(int2 pr) { return mask_share_t.Load(int3(pr, 0)).w >= 0.5; }
bool mask_next_to_carried(int2 pr) {
    const int2 lo = int2(rect.xy), hi = int2(rect.xy + rect.zw) - 1;
    // (only where what the share holds is in front - nearer by 10% or more: an outline against what is behind it. Inside
    // one surface - a gun whose sway gives it 0.05 here and 0.2 there, a body - a border of the share is no outline, and
    // holding it drew lines across the gun while turning, Stalker 2's rifle, RE2's Claire)
    const float near = mask_near(mask_share_t.Load(int3(pr, 0)).w);
    const int reach = (flags & 16384) ? 2 : 1;  // (flag 16384: two render pixels out - see set_outline_wide)
    [loop] for (int dy = -reach; dy <= reach; ++dy)
        [loop] for (int dx = -reach; dx <= reach; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const int2 q = clamp(pr + int2(dx, dy), lo, hi);
            const float4 n = mask_share_t.Load(int3(q, 0));
            if (n.x < 0.1 && mask_near(n.w) > near + 0.15 / 32.0) return true;
        }
    return false;
}
float4 mask_share(float2 uv) {
    const float2 p = clamp(uv * float2(rect.zw) - 0.5, 0, float2(rect.zw) - 1.001);
    const int2 i = int2(rect.xy) + int2(floor(p));
    const float2 f = p - floor(p);
    const float4 a = mask_share_t.Load(int3(i, 0)), b = mask_share_t.Load(int3(i + int2(1, 0), 0));
    const float4 c = mask_share_t.Load(int3(i + int2(0, 1), 0)), d = mask_share_t.Load(int3(i + int2(1, 1), 0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
bool mask_follows_world(int3 q) {
    const float v = mask_world_t.Load(int3((flags & 65536) ? q.xy / 2 : q.xy, 0));  // (flag 65536: the camera check's maps at half the size)
    return world_part(v) >= 0.5 && persist_part(v) < float(out_size.x) / 12.0;
}
RWTexture2D<unorm float> mask_u : register(u0);
RWTexture2D<unorm float4> warp_mask_u : register(u1);  // (x as above; y the share of the rest of the warp's turn, z of the camera's movement - see ow_lands)
groupshared uint mask_hud_gs[10 * 10];  // the group's pixels and a 1 px border: HUD kept there (see cs_mask)
// (flag 268435456 - set_pass_limits, with the share and the mask alone (512, 1024): a group whose rendered pixels, 2 around
// them too, hold nothing carried (w 0.5 and up), nothing following under a tenth of the turn (x under 0.1 - what an outline
// borders) and no camera-attached pixel (with flag 8) has no sight, no outline, nothing carried: each pixel is the HUD or 0,
// as the full test below gives it - worked out once a group, not at every output pixel)
groupshared uint mask_live;
int2 mask_pr_of(uint2 o) {
    const float2 uv = (float2(o) + 0.5) / float2(out_size);
    return int2(rect.xy) + int2(min(uint2(uv * float2(rect.zw)), rect.zw - 1));
}
bool mask_group_plain(uint3 gid, uint gi) {
    if (gi == 0) mask_live = 0;
    GroupMemoryBarrierWithGroupSync();
    const int2 lo = int2(rect.xy), hi = int2(rect.xy + rect.zw) - 1;
    const int2 a = max(mask_pr_of(gid.xy * 8) - 2, lo);
    const int2 b = min(mask_pr_of(min(gid.xy * 8 + 7, out_size - 1)) + 2, hi);
    const int2 n = b - a + 1;
    for (int k = int(gi); k < n.x * n.y; k += 64) {
        const int2 q = a + int2(k % n.x, k / n.x);
        const float4 sh = mask_share_t.Load(int3(q, 0));
        bool live = sh.w >= 0.5 || sh.x < 0.1;
        if (flags & 8) live = live || mask_attached_t.Load(int3(q, 0)) >= 0.5;
        if (live) InterlockedOr(mask_live, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    return mask_live == 0;
}
[numthreads(8, 8, 1)] void cs_mask(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 gid : SV_GroupID) {
    bool plain = false;
    if ((flags & 268435456u) && (flags & 512) && (flags & 1024)) plain = mask_group_plain(gid, gi);
    // Whether the HUD is kept at each pixel of the group and its 1 px border, worked out once per pixel
    // (positions clamped to the screen, as the 3x3 test below reads them).
    if (flags & 4) {
        for (uint k = gi; k < 100; k += 64) {
            const int3 q = int3(clamp(int2(gid.xy * 8) + int2(k % 10, k / 10) - 1, int2(0, 0), int2(out_size) - 1), 0);
            // (combined detection, flag 256: only in a tile the learned map's confirmation reached, cs_hud_spread)
            if (flags & 536870912u) {
                // (flag 536870912 - set_progressive_exact: the same test, its reads only where the one before passed - HLSL's
                // && and || read both sides: the tiles and the camera check's map were read at every pixel)
                uint kept = 0;
                [branch] if (mask_score_t.Load(q) > 0.6) {
                    [branch] if (!(flags & 256) || mask_tiles_t.Load(int3(q.xy / 8, 0)) > 0.75) kept = (!(flags & 64) || !mask_follows_world(q)) ? 1u : 0u;
                }
                mask_hud_gs[k] = kept;
                continue;
            }
            const bool confirmed = !(flags & 256) || mask_tiles_t.Load(int3(q.xy / 8, 0)) > 0.75;
            mask_hud_gs[k] = (confirmed &&mask_score_t.Load(q) > 0.6 && (!(flags & 64) || !mask_follows_world(q))) ? 1u : 0u;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= out_size)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(out_size);
    const int2 pr = int2(rect.xy) + int2(min(uint2(uv * float2(rect.zw)), rect.zw - 1));
    bool keep = false;
    if (flags & 4) {
        const uint2 l = id.xy - gid.xy * 8;
        [unroll] for (int y = 0; y <= 2; ++y)
            [unroll] for (int x = 0; x <= 2; ++x) keep = keep || mask_hud_gs[(l.y + y) * 10 + l.x + x] != 0;
    }
    const bool hud = keep;
    if (plain) { mask_u[id.xy] = hud ? 1.0 : 0.0; return; }
    if (flags & 512) {
        // The share of the turn followed: the warp moves the spot by that much of its motion; held only the HUD. (As
        // character/weapon where it follows under half of its band's share: kept out of the background memory, XPAR frame
        // generation - 0.75 where held, under 0.1, 0.7 where it follows a little: the mask view shows only what is held, see
        // cs_tint. Not where the scenery itself follows little: the ground at an orbited character's distance - Elden Ring
        // 0.12-0.16 of the turn, RE2's floor beside Claire 0.23 - was marked by its share alone, under half, and the memory
        // never took it in: 39% of the screen in RE2, the gaps beside her filled with streaks of her outline instead)
        const float4 share = mask_share(uv);
        // (held in a sight: 0.96 - held like the HUD by the warp, which reads > 0.9 from this mask - see ow_mask_at; an
        // outline 0.95 - not held, see ow_held)
        bool sight = false, outline = false;
        // (the outline: not where the share holds already - only where it would slide off)
        // (flag 4096: only on what the share counts as scenery - not carried, see mask_carried: an edge against the road
        // that would slide off with it, Cyberpunk's hand. Within a character that follows part of the turn - hair, hands -
        // what borders a nearer strand is the character itself: held, it parted from the rest of it, RE2 Claire)
        if (flags & 536870912u) {
            // (flag 536870912 - set_progressive_exact: the same tests in turn, each only where the ones before passed - HLSL's &&
            // reads both sides: the sight's 25 reads and the outline's 8-24 at every pixel)
            [branch] if (!hud) {
                sight = mask_in_sight(pr);
                [branch] if (!sight && share.x >= 0.1 && (!(flags & 4096) || !mask_carried(pr))) outline = mask_next_to_carried(pr);
            }
        } else {
            sight = !hud && mask_in_sight(pr);
            outline = !hud && !sight && share.x >= 0.1 && (!(flags & 4096) || !mask_carried(pr)) && mask_next_to_carried(pr);
        }
        const bool held = sight || outline;
        // (flag 8192, default: 0.73 - carried, held by the warp - share under 1/60, see ow_mask_at - beside a carried render
        // pixel it moves a little: not held, see ow_held. Held, it stayed where the frame had it while the part beside it moved
        // a few pixels with its share - a crack with the floor behind, RE2 Claire's hair and hands while turning; scored
        // between game frames, character false edges -1% to -9%. Held elsewhere: carried pixels freed everywhere left a
        // striped copy of Cyberpunk's hand edge on the road (capture 19) - its hand does not border a moving part)
        float carried = !mask_carried(pr) ? 0.0 : share.x < 0.1 ? 0.75 : 0.7;
        if ((flags & 8192) && carried > 0.7 && mask_share_t.Load(int3(pr, 0)).x < 1.0 / 60.0) {
            const int2 lo = int2(rect.xy), hi = int2(rect.xy + rect.zw) - 1;
            [unroll] for (int k = 0; k < 9; ++k) {
                if (k == 4) continue;
                const float4 n = mask_share_t.Load(int3(clamp(pr + int2(k % 3 - 1, k / 3 - 1), lo, hi), 0));
                if (n.w >= 0.5 && n.x >= 1.0 / 60.0) carried = 0.73;
            }
        }
        mask_u[id.xy] = hud ? 1.0 : sight ? 0.96 : outline ? 0.95 : carried;
        if (!(flags & 1024)) warp_mask_u[id.xy] = (hud || held) ? float4(1, 0, 0, 0) : float4(0.9 * (1.0 - share.x), share.y, share.z, 0);
        return;
    }
    // (flag 32768 - set_motion_reference: t1 is what moves on its own, cs_ref_pick - not held, every pixel carried along its
    // motion; the background memory alone leaves it out, cs_mem_mask. Marked in this mask instead - 0.73, carried - Leon's
    // false edges rose 40-75%, seq_21 and seq_23: the warp reads the mask for more than holding)
    if (!keep && (flags & 8) && !(flags & 32768)) keep = mask_attached_t.Load(int3(pr, 0)) > 0.5;
    // (1 the HUD, 0.75 the character/weapon: held alike - above 0.5 - except by XPAR frame generation, which keeps
    // only the HUD where it is)
    mask_u[id.xy] = hud ? 1.0 : keep ? 0.75 : 0.0;
    const float follow = (flags & 128) ? mask_ramp_t.Load(int3(pr, 0)).x : 1.0;
    warp_mask_u[id.xy] = keep ? float4(1, 0, 0, 0) : float4(0.9 * (1.0 - follow), follow, follow, 0);
}

// HUD from the upscaler's output (opt-in). The upscaler's output is the scene before post-processing
// and HUD; the game's frame is that scene tone-mapped and post-processed, plus the HUD. Predict the
// frame from the scene and what the prediction misses is HUD, in this very frame. The model only holds
// what tone mapping generally does:
//  - a tone curve per channel over the whole screen;
//  - highlights washing out towards grey/white (filmic and ACES-style tone mappers): per brightness
//    level, how far the colour moves towards that level's grey - only in bright levels, where it
//    happens; in dark ones HUD over dark scenery would teach it the HUD;
//  - a smooth affine colour correction per 128 px tile (vignette, damage tint, bloom).
// Fits sample every fourth pixel (kStride; every eighth tried 2026-11-07: too few samples on a small washed-out highlight, taken
// for HUD - pipeline test N); each is fitted first from every pixel, then again without the pixels the previous stage missed
// (the HUD must not bend them).
// rect: x predictor/curve read, y slot or tile set written, z which pixels count (0 all, 1 near curve 0,
// 2 near tile set 0 over predictor 1); grid: tile counts.
Texture2D<float4> sc_frame_t : register(t0);
Texture2D<float4> sc_scene_t : register(t1);
RWTexture2D<float> sc_hud_u : register(u0);
RWByteAddressBuffer sc_fit_u : register(u1);
static const uint kBins = 64, kTile = 128, kMaxTiles = 4096, kStride = 4;
// Byte offsets in the fit buffer.
static const uint kCurveAcc = 0;                                  // 3 curves x 3 ch x 64 bins x (sum, count)
static const uint kMeanBase = kCurveAcc + 3 * kBins * 3 * 2 * 4;   // 3 curves x 3 ch x 64 means
static const uint kDesatAcc = kMeanBase + 3 * kBins * 3 * 4;       // 2 x 64 bins x (grey sum, count, k num, k den)
static const uint kDesatBase = kDesatAcc + 2 * kBins * 4 * 4;      // 2 x 64 bins x (grey, k)
static const uint kTileBase = kDesatBase + 2 * kBins * 2 * 4;      // 2 tile sets x tiles x 3 ch x (a, b)
static const uint kHudCount = kTileBase + 2 * kMaxTiles * 3 * 2 * 4;
static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);
static const float kHighlight = 0.5;  // grey level (display) from which highlights may wash out
float bin_pos(float v) { return (log2(max(v, 1.0 / 4096.0)) + 12.0) * (float(kBins) / 20.0); }
uint bin_of(float v) { return min(uint(max(bin_pos(v), 0.0)), kBins - 1); }
float mean_of(uint slot, uint c, int b) { return asfloat(sc_fit_u.Load(kMeanBase + ((slot * 3 + c) * kBins + uint(b)) * 4)); }
// The curve and its slope per doubling of the scene value.
float curve_slope(uint slot, uint c, float v, out float slope) {
    const float f = bin_pos(v) - 0.5, fl = floor(f);
    const int i0 = clamp(int(fl), 0, int(kBins) - 1), i1 = clamp(int(fl) + 1, 0, int(kBins) - 1);
    const float m0 = mean_of(slot, c, i0), m1 = mean_of(slot, c, i1);
    slope = (m1 - m0) * (float(kBins) / 20.0);
    return lerp(m0, m1, saturate(f - fl));
}
float curve(uint slot, uint c, float v) { float s; return curve_slope(slot, c, v, s); }
float3 curve3(uint slot, float3 s) { return float3(curve(slot, 0, s.r), curve(slot, 1, s.g), curve(slot, 2, s.b)); }
float grey_of(uint d, int b) { return asfloat(sc_fit_u.Load(kDesatBase + ((d * kBins + uint(b)) * 2) * 4)); }
float wash_of(uint d, int b) { return asfloat(sc_fit_u.Load(kDesatBase + ((d * kBins + uint(b)) * 2 + 1) * 4)); }
// Curve, then washed towards the grey of the scene's brightness level.
float3 washed(uint d, uint slot, float3 s) {
    const float3 a = curve3(slot, s);
    const float f = bin_pos(dot(s, kLuma)) - 0.5, fl = floor(f);
    const int i0 = clamp(int(fl), 0, int(kBins) - 1), i1 = clamp(int(fl) + 1, 0, int(kBins) - 1);
    const float t = saturate(f - fl);
    const float grey = lerp(grey_of(d, i0), grey_of(d, i1), t), k = lerp(wash_of(d, i0), wash_of(d, i1), t);
    return a + k * (grey - a);
}
// Predictor 1: curve 1 + wash-out 0; predictor 2: curve 2 + wash-out 1.
float3 predictor(uint sel, float3 s) { return sel == 1 ? washed(0, 1, s) : washed(1, 2, s); }
// Tile correction (a, b per channel), bilinear between tile centres.
void correction(uint set, uint2 p, out float3 a, out float3 b) {
    const float2 t = (float2(p) + 0.5) / float(kTile) - 0.5;
    const float2 fl = floor(t), f = saturate(t - fl);
    const int2 last = int2(grid) - 1;
    a = 0; b = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 q = clamp(int2(fl) + int2(k & 1, k >> 1), int2(0, 0), last);
        const float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
        const uint base = kTileBase + ((set * kMaxTiles + uint(q.y) * grid.x + uint(q.x)) * 3) * 8;
        [unroll] for (uint c = 0; c < 3; ++c) {
            a[c] += w * asfloat(sc_fit_u.Load(base + c * 8));
            b[c] += w * asfloat(sc_fit_u.Load(base + c * 8 + 4));
        }
    }
}
float miss(float3 frame, float3 pred) { const float3 d = abs(frame - pred); return max(d.r, max(d.g, d.b)); }
bool counts(uint rule, uint2 p, float3 frame, float3 scene) {
    if (rule == 1) return miss(frame, curve3(0, scene)) < 0.1;
    if (rule == 2) { float3 a, b; correction(0, p, a, b); return miss(frame, a * predictor(1, scene) + b) < 0.08; }
    return true;
}
[numthreads(64, 1, 1)] void cs_scene_clear(uint3 id : SV_DispatchThreadID) {
    for (uint i = id.x; i < 3 * kBins * 3 * 2; i += 64) sc_fit_u.Store(kCurveAcc + i * 4, 0);
    for (uint j = id.x; j < 2 * kBins * 4; j += 64) sc_fit_u.Store(kDesatAcc + j * 4, 0);
    if (id.x == 0) sc_fit_u.Store(kHudCount, 0);
}
bool sample_at(uint3 id, out uint2 p, out float3 frame, out float3 scene) {
    p = id.xy * kStride;
    frame = 0; scene = 0;
    if (any(p >= out_size)) return false;
    frame = seen(sc_frame_t.Load(int3(p, 0)).rgb);
    scene = max(sc_scene_t.Load(int3(p, 0)).rgb, 0);
    return true;
}
// Tone curve rect.y: mean frame value per scene-value bin, per channel.
groupshared uint sc_bins[kBins * 3 * 2];
[numthreads(8, 8, 1)] void cs_scene_accum(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    for (uint i = gi; i < kBins * 3 * 2; i += 64) sc_bins[i] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint2 p; float3 frame, scene;
    if (sample_at(id, p, frame, scene) && counts(rect.z, p, frame, scene))
        [unroll] for (uint c = 0; c < 3; ++c) {
            const uint b = bin_of(scene[c]);
            InterlockedAdd(sc_bins[(c * kBins + b) * 2], uint(saturate(frame[c]) * 1024.0 + 0.5));
            InterlockedAdd(sc_bins[(c * kBins + b) * 2 + 1], 1);
        }
    GroupMemoryBarrierWithGroupSync();
    for (uint j = gi; j < kBins * 3 * 2; j += 64)
        if (sc_bins[j]) sc_fit_u.InterlockedAdd(kCurveAcc + (rect.y * kBins * 3 * 2 + j) * 4, sc_bins[j]);
}
// Mean per bin; empty bins take the line between their nearest filled neighbours. `acc`: word index of
// bin 0's (sum, count) pair; `stride`: words between bins.
float filled_mean(uint acc, uint stride, uint b) {
    int lo = -1, hi = -1;
    for (int k = int(b); k >= 0; --k) if (sc_fit_u.Load((acc + uint(k) * stride + 1) * 4)) { lo = k; break; }
    for (int m = int(b); m < int(kBins); ++m) if (sc_fit_u.Load((acc + uint(m) * stride + 1) * 4)) { hi = m; break; }
    if (lo < 0 && hi < 0) return 0;
    const int l = lo >= 0 ? lo : hi, h = hi >= 0 ? hi : lo;
    const uint el = (acc + uint(l) * stride) * 4, eh = (acc + uint(h) * stride) * 4;
    const float vl = float(sc_fit_u.Load(el)) / 1024.0 / float(sc_fit_u.Load(el + 4));
    const float vh = float(sc_fit_u.Load(eh)) / 1024.0 / float(sc_fit_u.Load(eh + 4));
    return h > l ? lerp(vl, vh, float(int(b) - l) / float(h - l)) : vl;
}
[numthreads(64, 3, 1)] void cs_scene_finish(uint3 id : SV_DispatchThreadID) {
    const uint b = id.x, c = id.y;
    const float v = filled_mean(kCurveAcc / 4 + (rect.y * 3 + c) * kBins * 2, 2, b);
    sc_fit_u.Store(kMeanBase + ((rect.y * 3 + c) * kBins + b) * 4, asuint(v));
}
// Wash-out rect.y, step 1: the frame's grey (luminance) per scene-luminance bin.
groupshared uint sc_grey[kBins * 2];
[numthreads(8, 8, 1)] void cs_scene_grey(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    for (uint i = gi; i < kBins * 2; i += 64) sc_grey[i] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint2 p; float3 frame, scene;
    if (sample_at(id, p, frame, scene) && counts(rect.z, p, frame, scene)) {
        const uint b = bin_of(dot(scene, kLuma));
        InterlockedAdd(sc_grey[b * 2], uint(saturate(dot(frame, kLuma)) * 1024.0 + 0.5));
        InterlockedAdd(sc_grey[b * 2 + 1], 1);
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint j = gi; j < kBins * 2; j += 64)
        if (sc_grey[j]) sc_fit_u.InterlockedAdd(kDesatAcc + ((rect.y * kBins + j / 2) * 4 + (j & 1)) * 4, sc_grey[j]);
}
[numthreads(64, 1, 1)] void cs_scene_grey_finish(uint3 id : SV_DispatchThreadID) {
    const uint b = id.x;
    const float grey = filled_mean(kDesatAcc / 4 + rect.y * kBins * 4, 4, b);
    sc_fit_u.Store(kDesatBase + ((rect.y * kBins + b) * 2) * 4, asuint(grey));
}
// Step 2: per bin, how far the curve's colour moves towards that grey (least squares over channels).
groupshared int sc_num[kBins];
groupshared uint sc_den[kBins];
[numthreads(8, 8, 1)] void cs_scene_wash(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    sc_num[gi] = 0; sc_den[gi] = 0;  // 64 threads, 64 bins
    GroupMemoryBarrierWithGroupSync();
    uint2 p; float3 frame, scene;
    if (sample_at(id, p, frame, scene) && counts(rect.z, p, frame, scene)) {
        const uint b = bin_of(dot(scene, kLuma));
        const float3 a = curve3(rect.x, scene), towards = grey_of(rect.y, int(b)) - a;
        InterlockedAdd(sc_num[b], int(round(dot(frame - a, towards) * 1024.0)));
        InterlockedAdd(sc_den[b], uint(dot(towards, towards) * 1024.0 + 0.5));
    }
    GroupMemoryBarrierWithGroupSync();
    if (sc_den[gi]) {
        sc_fit_u.InterlockedAdd(kDesatAcc + ((rect.y * kBins + gi) * 4 + 2) * 4, asuint(sc_num[gi]));
        sc_fit_u.InterlockedAdd(kDesatAcc + ((rect.y * kBins + gi) * 4 + 3) * 4, sc_den[gi]);
    }
}
[numthreads(64, 1, 1)] void cs_scene_wash_finish(uint3 id : SV_DispatchThreadID) {
    const uint b = id.x, acc = kDesatAcc + (rect.y * kBins + b) * 16;
    const float num = float(asint(sc_fit_u.Load(acc + 8))), den = float(sc_fit_u.Load(acc + 12));
    float k = den > 0 ? saturate(num / den) : 0.0;
    if (grey_of(rect.y, int(b)) < kHighlight) k = 0;
    sc_fit_u.Store(kDesatBase + ((rect.y * kBins + b) * 2 + 1) * 4, asuint(k));
}
groupshared float sc_red[256];
groupshared float sc_tot[13];
[numthreads(16, 16, 1)] void cs_scene_tiles(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    float v[13];
    [unroll] for (uint q = 0; q < 13; ++q) v[q] = 0;
    for (uint y = 0; y < kTile / (16 * kStride); ++y)  // (16x16 threads over the tile, a sample every kStride px)
        for (uint x = 0; x < kTile / (16 * kStride); ++x) {
            const uint2 p = gid.xy * kTile + (tid.xy * (kTile / (16 * kStride)) + uint2(x, y)) * kStride;
            if (any(p >= out_size)) continue;
            const float3 frame = seen(sc_frame_t.Load(int3(p, 0)).rgb), scene = max(sc_scene_t.Load(int3(p, 0)).rgb, 0);
            if (!counts(rect.z, p, frame, scene)) continue;
            const float3 pr = predictor(rect.x, scene);
            [unroll] for (uint c = 0; c < 3; ++c) {
                v[c * 4] += pr[c]; v[c * 4 + 1] += frame[c]; v[c * 4 + 2] += pr[c] * pr[c]; v[c * 4 + 3] += pr[c] * frame[c];
            }
            v[12] += 1;
        }
    [unroll] for (uint k = 0; k < 13; ++k) {
        sc_red[gi] = v[k];
        GroupMemoryBarrierWithGroupSync();
        for (uint s = 128; s > 0; s >>= 1) {
            if (gi < s) sc_red[gi] += sc_red[gi + s];
            GroupMemoryBarrierWithGroupSync();
        }
        if (gi == 0) sc_tot[k] = sc_red[0];
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi != 0) return;
    const float n = sc_tot[12];
    const uint base = kTileBase + ((rect.y * kMaxTiles + gid.y * grid.x + gid.x) * 3) * 8;
    [unroll] for (uint c = 0; c < 3; ++c) {
        float a = 1, b = 0;
        if (n >= float(kTile * kTile / (kStride * kStride * 8))) {  // an eighth of the tile's samples
            const float sp = sc_tot[c * 4], sf = sc_tot[c * 4 + 1], spp = sc_tot[c * 4 + 2], spf = sc_tot[c * 4 + 3];
            const float var = spp - sp * sp / n;
            a = var > 1e-4 * n ? clamp((spf - sp * sf / n) / var, 0.4, 2.5) : 1.0;
            b = (sf - a * sp) / n;
        }
        sc_fit_u.Store(base + c * 8, asuint(a));
        sc_fit_u.Store(base + c * 8 + 4, asuint(b));
    }
}
// Final prediction (predictor 2, tile set 1) at full resolution. The tolerance grows with the
// prediction's own gradient (sharpening, sub-pixel differences between the two images): the tone
// curve's slope times the scene's gradient, per channel.
groupshared uint sc_hud_pixels;
// What every pixel of the group reads, loaded once per group: curve 2, wash-out 1, and tile set 1 at the
// group's four tile centres (a group of 8x8 never straddles a tile centre: 64 is a multiple of 8).
groupshared float sh_mean[3 * kBins], sh_grey[kBins], sh_wash[kBins], sh_tile[4 * 6];
float sh_curve_slope(uint c, float v, out float slope) {
    const float f = bin_pos(v) - 0.5, fl = floor(f);
    const int i0 = clamp(int(fl), 0, int(kBins) - 1), i1 = clamp(int(fl) + 1, 0, int(kBins) - 1);
    const float m0 = sh_mean[c * kBins + uint(i0)], m1 = sh_mean[c * kBins + uint(i1)];
    slope = (m1 - m0) * (float(kBins) / 20.0);
    return lerp(m0, m1, saturate(f - fl));
}
float3 sh_predictor(float3 s) {  // predictor(2): curve 2, then wash-out 1
    float unused;
    const float3 a = float3(sh_curve_slope(0, s.r, unused), sh_curve_slope(1, s.g, unused), sh_curve_slope(2, s.b, unused));
    const float f = bin_pos(dot(s, kLuma)) - 0.5, fl = floor(f);
    const int i0 = clamp(int(fl), 0, int(kBins) - 1), i1 = clamp(int(fl) + 1, 0, int(kBins) - 1);
    const float t = saturate(f - fl);
    const float grey = lerp(sh_grey[i0], sh_grey[i1], t), k = lerp(sh_wash[i0], sh_wash[i1], t);
    return a + k * (grey - a);
}
// (origin: the group's first pixel - 8x8 pixels a group in cs_scene_fill, 16x16 in cs_scene_hud; a group never straddles a tile
// centre either way: 64 is a multiple of 16)
void sh_load(uint2 origin, uint gi) {
    for (uint i = gi; i < 3 * kBins; i += 64) sh_mean[i] = mean_of(2, i / kBins, int(i % kBins));
    sh_grey[gi] = grey_of(1, int(gi));  // 64 threads, 64 bins
    sh_wash[gi] = wash_of(1, int(gi));
    const float2 t0 = (float2(origin) + 0.5) / float(kTile) - 0.5;
    const int2 fl0 = int2(floor(t0));
    if (gi < 24) {  // corner k, channel c, a or b
        const uint k = gi / 6, c = (gi % 6) / 2, ab = gi & 1;
        const int2 q = clamp(fl0 + int2(k & 1, k >> 1), int2(0, 0), int2(grid) - 1);
        sh_tile[gi] = asfloat(sc_fit_u.Load(kTileBase + ((1 * kMaxTiles + uint(q.y) * grid.x + uint(q.x)) * 3) * 8 + c * 8 + ab * 4));
    }
}
// Tile correction (set 1), bilinear between tile centres.
void sh_tile_ab(uint2 id, out float3 a, out float3 b) {
    const float2 t = (float2(id) + 0.5) / float(kTile) - 0.5;
    const float2 f = saturate(t - floor(t));
    a = 0; b = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        const float w = ((k & 1) ? f.x : 1 - f.x) * ((k >> 1) ? f.y : 1 - f.y);
        [unroll] for (uint c = 0; c < 3; ++c) { a[c] += w * sh_tile[k * 6 + c * 2]; b[c] += w * sh_tile[k * 6 + c * 2 + 1]; }
    }
}
// (2x2 pixels a thread, 16x16 a group, 2026-11-07: the tables each group loads - sh_load - serve four times the pixels; every pixel
// decided as before, at full size - averaged to half the size, a washed-out highlight's edges were taken for HUD and the fill came
// out twice as far off, pipeline tests N and P. Metro 2033 Redux at 4K: the detection ~4 ms of the presenter's GPU per game frame)
[numthreads(8, 8, 1)] void cs_scene_hud(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (gi == 0) sc_hud_pixels = 0;
    sh_load(gid.xy * 16, gi);
    GroupMemoryBarrierWithGroupSync();
    uint found = 0;
    [unroll] for (uint k = 0; k < 4; ++k) {
        const uint2 q = id.xy * 2 + uint2(k & 1, k >> 1);
        if (any(q >= out_size)) continue;
        float3 a, b;
        sh_tile_ab(q, a, b);
        const int2 p = int2(q), last = int2(out_size) - 1;
        const float3 scene = max(sc_scene_t.Load(int3(p, 0)).rgb, 0);
        float3 slope;
        sh_curve_slope(0, scene.r, slope.r); sh_curve_slope(1, scene.g, slope.g); sh_curve_slope(2, scene.b, slope.b);
        const float3 pred = a * sh_predictor(scene) + b;
        float3 ls[4];
        const int2 offs[4] = {int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
        [unroll] for (uint j = 0; j < 4; ++j)
            ls[j] = log2(max(sc_scene_t.Load(int3(clamp(p + offs[j], int2(0, 0), last), 0)).rgb, 1.0 / 4096.0));
        const float3 g = max(abs(ls[1] - ls[0]), abs(ls[3] - ls[2]));
        const float gradient = dot(abs(a * slope) * g, float3(1, 1, 1) / 3.0);
        const bool hud = miss(seen(sc_frame_t.Load(int3(p, 0)).rgb), pred) > 0.06 + 0.5 * gradient;
        sc_hud_u[q] = hud ? 1.0 : 0.0;
        found += hud ? 1u : 0u;
    }
    if (found) InterlockedAdd(sc_hud_pixels, found);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && sc_hud_pixels) sc_fit_u.InterlockedAdd(kHudCount, sc_hud_pixels);
}
// Fill behind the HUD (opt-in): where the HUD was found, the same prediction - the scene the HUD covers,
// in the frame's colours - for the warp to show where the HUD moves away from (instead of stretching the
// surroundings). Effects the game adds after upscaling (bloom, grain) are only there as far as the
// colour model holds them.
Texture2D<float> sc_score_t : register(t2);
RWTexture2D<float4> sc_fill_u : register(u0);
// The HUD as the mask holds it: found here or next to it (the mask widens the HUD by 1 px, cs_mask).
bool hud_near(Texture2D<float> score, int2 p) {
    bool near = false;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
            near = near || score.Load(int3(clamp(p + int2(x, y), int2(0, 0), int2(out_size) - 1), 0)) > 0.5;
    return near;
}
[numthreads(8, 8, 1)] void cs_scene_fill(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    sh_load(gid.xy * 8, gi);
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= out_size)) return;
    // Every pixel is written (alpha 1: filled here), so the warp needs nothing but this texture.
    if (!hud_near(sc_score_t, int2(id.xy))) { sc_fill_u[id.xy] = float4(0, 0, 0, 0); return; }
    float3 a, b;
    sh_tile_ab(id.xy, a, b);
    const float3 scene = max(sc_scene_t.Load(int3(id.xy, 0)).rgb, 0);
    sc_fill_u[id.xy] = float4(max(a * sh_predictor(scene) + b, 0), 1);
}

// FrameWarp's own warp engine (experimental; used when chosen, or when NVIDIA's Latewarp is not available).
// clip_to_prev here maps the rendered frame's clip space (with depth) to the displayed camera's: rotation
// and movement together. For each output pixel we look for the rendered pixel that lands there once put
// at its own depth - a short fixed-point search (start at the same spot, move by the remaining miss),
// which converges in a few steps because the mapping is close to a shift. Rotation needs no depth; the
// depth makes near objects shift more than far ones when the camera moves (parallax), and the sky (at
// infinity) not at all.
// Where the search leaves the rendered frame (screen edges while turning), the edge is extended inwards
// with a short blend. No-warp mask pixels stay where they are, and warped pixels never take their colour
// from under the mask (they step past it to the nearest scene pixel). Games with HUD layers get their UI
// composited on top afterwards.
// With the fill behind the HUD (flag 4), a warped pixel landing on the HUD takes the scene predicted
// there from the upscaler's output instead (see cs_scene_fill; alpha 1 where filled).
// With the stretch (flag 128), the scenery around the character/weapon follows the warp less and less
// towards it (see cs_mask), so what the warp uncovers beside it is covered by stretched scenery instead of
// being filled, and the outline its motion vectors miss stays with it.
// rect: the valid depth region; grid: depth texture size. flags: 1 UI layer, 2 mask, 4 fill behind the
// HUD, 16 depth inverted, 32 depth-independent (rotation only), 64 background memory (t4), 128 stretch,
// 1024 soft edge (ow_soft_edge). (256, 512: once XPAR's own moving objects and frame generation, removed 2026-10-30.)
// Flag 4096: forward splat (t12, cs_warp_claim) - every rendered pixel first claims the spot it lands on, the nearest
// winning, and each output pixel takes the nearest claimant around it whose surface reaches it (see ow_find).
// t2: the XPAR warp's mask (cs_mask u1): held above 0.95. Flag 2048: sight reticles (t11, see cs_ret_layer) - the layer
// on a sight's glass: where it covers the glass (the reticle, ow_cover) the game frame's own pixel is shown, as
// held; where it is faint (glow) it is taken out where the warp takes the scenery from and added back here. The
// scenery is never taken from under the reticle: the warp steps past it, as past held pixels.
Texture2D<float4> ow_color_t : register(t0);
Texture2D<float4> ow_ui_t : register(t1);
Texture2D<float4> ow_mask_t : register(t2);  // (x: held / the input's share, y: the rest's share, z: the movement's - see cs_mask)
Texture2D<float> ow_depth_t : register(t3);
Texture2D<float4> ow_fill_t : register(t5);  // the scene behind the HUD (alpha 1 where filled)
Texture2D<float4> ow_prev_t : register(t8);   // (ow_dev 32: the refresh warped at the game's resolution - cs_own_warp_up)
Texture2D<uint> ow_out_tiles_t : register(t10); // (ow_dev 16: the HUD layer's 8x8 tiles with anything in them - see ow_ui_at)
Texture2D<float4> ow_layer_t : register(t11);  // sight reticles: the layer on the glass (cs_ret_layer)
Texture2D<uint> ow_claims_t : register(t12);   // forward splat: the claims on the displayed spots (cs_warp_claim)
Texture2D<float2> ow_memz_t : register(t13);   // background memory's depth (flag 64), and where its content lies (see mem_off)
// How much the layer covers the glass at a spot: 0 up to faint glow, 1 on the reticle itself.
float ow_cover(float4 l) { return saturate((max(max(l.r, l.g), l.b) - 0.03) / 0.2); }
RWTexture2D<float4> ow_out_u : register(u0);
SamplerState ow_linear : register(s0);  // bilinear, clamped to the edge
float4 ow_bilinear(float2 uv) { return ow_color_t.SampleLevel(ow_linear, uv, 0); }
// The warp's picture: the nearest of the game's own pixels, never a blend of neighbours - a blend softens fine detail by how far
// between pixels the warp lands (up to half its contrast at half a pixel, none at a whole one), so a turn went from sharp to soft
// and back with its speed (Dark Souls, 2026-11-19). Things sit up to half a pixel from their exact place instead.
float4 ow_nearest(float2 uv) { uint w, h; ow_color_t.GetDimensions(w, h); return ow_color_t.Load(int3(min(uint2(uv * float2(w, h)), uint2(w - 1, h - 1)), 0)); }
// (held: the HUD - 1 - and, with the follow share, what follows none of the turn - 0.9: shown as the frame has it and never
// taken as scenery for what the turn uncovers beside it, as when it was held; following any of it, the mask is at most
// 0.9 * (1 - 1/64))
// (flag 16384, the follow share: no warp mask at output resolution - t2 is the no-warp mask, R8: 1 the HUD; t14 the shares at
// render resolution, as cs_share_up wrote them. The same values the warp mask held - 0.9 * (1 - the input's share), the
// rest's, the movement's; 1, 0, 0 on the HUD - with the shares interpolated once instead of twice: 64 MB less at 4K, and
// as much again for the shown copy)
Texture2D<float4> ow_share_t : register(t14);
float4 ow_mask_at(float2 s) {
    if (!(flags & 16384)) return ow_mask_t.SampleLevel(ow_linear, s, 0);
    uint sw, sh;
    ow_share_t.GetDimensions(sw, sh);
    const float2 size = float2(sw, sh);
    const float2 su = clamp((float2(rect.xy) + s * float2(rect.zw)) / size, (float2(rect.xy) + 0.5) / size, (float2(rect.xy + rect.zw) - 0.5) / size);
    const float4 share = ow_share_t.SampleLevel(ow_linear, su, 0);
    // (the HUD, bilinear as the mask had it: the four output pixels around, gathered - w top-left, z top-right, x and y below)
    const float2 p = s * float2(out_size) - 0.5;
    const float2 f = p - floor(p);
    const float4 g = ow_mask_t.GatherRed(ow_linear, (floor(p) + 1.0) / float2(out_size));
    const float4 hud = float4(g > 0.9);
    const float h = lerp(lerp(hud.w, hud.z, f.x), lerp(hud.x, hud.y, f.x), f.y);
    return float4(lerp(0.9 * (1.0 - share.x), 1.0, h), share.y * (1.0 - h), share.z * (1.0 - h), 0);
}
float2 ow_own(float2 s);
// Continuous warp (ow_dev 131072 - set_tether, development key ContinuousWarp): each rendered pixel's displacement - its share
// of the turn, its own motion, as ow_lands gives it - corrected so that no two neighbours pull apart by more than kTetherL
// rendered px per px between them (the nearer of the two keeps its motion; pushing together, an occlusion, stays free):
// cs_tether_init / cs_tether_step, t19 in rendered px. No gap can open, so nothing is held but the HUD and a sight's glass:
// a gun or a character drags the scenery beside it (stretched up to 1 + kTetherL), nothing is filled from elsewhere.
// (see dev/plan_continuous_warp.md)
static const float kTetherL = 0.5;
bool ow_tether() { return (uint(threshold + 0.5) & 131072u) != 0; }
Texture2D<float2> ow_tether_t : register(t19);
// (the Feature test "no stretch, gaps dithered" - see ow_scene_from: the solve's span tiles, cs_tether_span, at t20 - code bit 13
// set when bound, bits 14-18 the solve's block in rendered px. A tile with no tear within reach was left as it was by every
// pass - no block there corrected - so nothing in it can have been dragged: the test's own reads skipped there)
Texture2D<float> ow_span_t : register(t20);
bool ow_tether_quiet(float2 src) {
    const uint code = uint(floor((wh2.y + 0.5) / 8.0));
    if (!((code >> 13) & 1u)) return false;
    const float b = float(max((code >> 14) & 31u, 1u));
    const int2 hs = int2((rect.zw + uint(b) - 1) / uint(b));
    const int2 bl = clamp(int2(floor(src * float2(rect.zw) / b - 0.5)), int2(0, 0), hs - 1);
    const int2 tl = bl / 8, th = min(bl + 1, hs - 1) / 8;  // (the four blocks tether_field_with takes - their tiles)
    // (FXC reads every operand of && anyway: four loads, the same tile mostly)
    const float m = max(max(ow_span_t.Load(int3(tl, 0)), ow_span_t.Load(int3(th.x, tl.y, 0))),
                        max(ow_span_t.Load(int3(tl.x, th.y, 0)), ow_span_t.Load(int3(th, 0))));
    return m < 0.5;  // (as cs_tether_step's skip)
}
bool ow_held(int3 p) {
    // (the continuous warp holds the HUD alone - a sight's glass, 0.96, moves with the camera through the field instead: see
    // cs_tether_init. Held, it was the old way's hold, and false sight windows in third-person games held parts of the
    // character)
    if (ow_tether()) return ow_mask_t.Load(p).x > 0.97;
    if (flags & 16384) {
        const float2 uv = (float2(p.xy) + 0.5) / float2(out_size);
        if (ow_mask_at(uv).x <= 0.885) return false;
        // (held with the character - an outline, a sight's glass, 0.95 - when characters are carried on along their own motion
        // (flag 65536): warped as what the camera carries instead - the mask's share there is none - and carried on with the
        // character beside it, if it moves; held, a copy of the outline was left where it had been, or a seam where it moved a
        // little. The HUD, 1, stays held)
        // (flag 131072 - set_outlines_held(false), off by default: outlines, 0.95, the same without own motion. Held they
        // stay (Cyberpunk capture 19: free, the hand's edge left a wide striped copy on the road - error 0.023 held, 0.056
        // free; RE2's false edges on Claire +2-14% held, the big cracks were the false sight windows below). Held, the outline pixels learned through hair and hands sat in patches beside pixels carried by the
        // share - the two moved apart and the floor showed through in straight-edged lines, RE2 Claire's hair; scored
        // between game frames (seq_replay FW_STRIDE=2), not holding them: character false edges -3% to -14%, error the
        // same. What is on a sight's glass, 0.96, stays held: at the distance of the scenery behind the glass but not moving
        // with it, the warp's search over that surface took the red dot and the front sight's ring along with the scenery -
        // doubled, Stalker 2)
        // (dev: flag 131072 frees the outlines alone, 262144 the carried pixels alone - share ~0, mask 0.7/0.75, held by
        // ow_mask_at's 0.9 - own motion, 65536, both)
        const float mv = ow_mask_t.Load(p).x;
        if ((flags & 65536) && mv < 0.955) return false;
        if ((flags & 131072) && mv >= 0.94 && mv < 0.955) return false;
        if ((flags & 262144) && mv < 0.94) return false;
        if ((flags & 524288) && mv > 0.72 && mv < 0.74) return false;  // (0.73: see cs_mask, flag 8192)
        return true;
    }
    // (ow_dev 65536 - set_motion_reference: the HUD alone, 1. The mask's x is 0.9 x (1 - share) there, and a share under 1/60 read
    // as held: the first-person gun's shares of 0.01-0.02 held the hand below that line and warped it above - a tear across it
    // along the line, going forward - Cyberpunk seq_3 in game)
    if (uint(threshold + 0.5) & 65536u) return ow_mask_t.Load(p).x > 0.97;
    return ow_mask_t.Load(p).x > 0.885;
}
// The share of the warp's motion applied at this spot (the stretch).
float ow_follow(float2 uv) { return saturate(1.0 - ow_mask_at(uv).x / 0.9); }
float ow_depth(float2 uv) {
    if (flags & 32) return 0;  // the warp does not depend on depth (the camera only turns): no reads
    const uint2 p = rect.xy + min(uint2(saturate(uv) * float2(rect.zw)), rect.zw - 1);
    return ow_depth_t.Load(int3(p, 0));
}
// Background memory (flag 64, see cs_memory): the scenery last seen at this spot of the source frame -
// behind held pixels, or outside the frame - if seen within the last 60 game frames. Bilinear where all
// four texels hold something, the nearest texel otherwise.
// Nearness from the stored depth alone (32 steps per doubling of the distance; reversed or standard depth, flag 16), so
// depths compare without the projection (the forward splat's claims, the background memory's depth).
float ow_near(float d) {
    const float x = (flags & 16) ? d : 1.0 - d;
    return 1.0 + saturate((log2(max(x, 1e-12)) + 30.0) / 32.0) * 1022.0;
}
static const float kMemMargin = 0.125;  // the memory covers the screen plus this much on every side
static const float kMemForget = 60.0;   // game frames
// Where a memory pixel's content lies: off its centre by up to a memory pixel each way, kept beside its depth as two 8-bit
// steps of 1/127 (y of the depth texture; 0: on its centre - so that the depth alone, one channel without y, reads as the
// centre: the depth texture is R32 unless flag 512 keeps offsets, half its memory). Carried from one memory pixel to another, the content
// went with the nearest one - a fraction of a pixel off every game frame, the same way all the while the camera moved
// so: at the picture's resolution the scenery behind and beyond the frame drifted from where it was, edges in it out of
// place (strafing, an orbit: false edges +12..22%). Its own position kept, nothing is lost to the rounding. (Kept only with
// cs_memory's flag 512, a dev choice; by default the content is resampled onto the centres - see mem_carry - offsets 0.)
float2 mem_off(float packed) {
    const uint q = uint(packed + 32639.5);  // (127 * 256 + 127: the centre)
    return (float2(q >> 8, q & 255u) - 127.0) / 127.0;
}
float mem_pack(float2 off) {
    const uint2 q = uint2(clamp(round(off * 127.0), -127.0, 127.0) + 127.0);
    return float(q.x * 256u + q.y) - 32639.0;
}
Texture2D<float4> ow_mem_t : register(t4);
// (the memory's uv mu -> where to read it: its content lies off its pixels' centres - see mem_off)
float2 ow_mem_at(float2 mu) {
    uint zw, zh;
    ow_memz_t.GetDimensions(zw, zh);
    const float2 o = mem_off(ow_memz_t.Load(int3(min(uint2(mu * float2(zw, zh)), uint2(zw, zh) - 1), 0)).y);
    return mu - o / float2(zw, zh);
}
// ...or only what it keeps from before (not seen now: behind what is in front, or held, or outside the frame), and only
// where what it keeps is the scenery behind (far_near: its nearness, ow_near) - not a copy of what has moved on from
// there (the character a few frames ago: a ghost of it in the gap it leaves).
bool ow_from_memory_behind(float2 s, float far_near, out float4 c) {
    c = 0;
    float2 mu = (s + kMemMargin) / (1.0 + 2.0 * kMemMargin);
    if (any(mu < 0) || any(mu > 1)) return false;
    {
        uint zw, zh;
        ow_memz_t.GetDimensions(zw, zh);
        const float z = ow_memz_t.Load(int3(min(uint2(mu * float2(zw, zh)), uint2(zw, zh) - 1), 0)).x;
        if (abs(ow_near(z) - far_near) > 10.0) return false;
    }
    mu = ow_mem_at(mu);
    const float4 ages = ow_mem_t.GatherAlpha(ow_linear, mu);
    if (min(min(ages.x, ages.y), min(ages.z, ages.w)) >= 1.0 && max(max(ages.x, ages.y), max(ages.z, ages.w)) < kMemForget) {
        c = float4(ow_mem_t.SampleLevel(ow_linear, mu, 0).rgb, 1);
        return true;
    }
    uint mw, mh;
    ow_mem_t.GetDimensions(mw, mh);
    const float4 v = ow_mem_t.Load(int3(min(uint2(mu * float2(mw, mh)), uint2(mw, mh) - 1), 0));
    if (v.a < 1.0 || v.a >= kMemForget) return false;
    c = float4(v.rgb, 1);
    return true;
}
bool ow_from_memory(float2 s, out float4 c) {
    c = 0;
    float2 mu = (s + kMemMargin) / (1.0 + 2.0 * kMemMargin);
    if (any(mu < 0) || any(mu > 1)) return false;
    mu = ow_mem_at(mu);
    const float4 ages = ow_mem_t.GatherAlpha(ow_linear, mu);
    if (max(max(ages.x, ages.y), max(ages.z, ages.w)) < kMemForget) {
        c = float4(ow_mem_t.SampleLevel(ow_linear, mu, 0).rgb, 1);
        return true;
    }
    uint mw, mh;
    ow_mem_t.GetDimensions(mw, mh);
    const float4 v = ow_mem_t.Load(int3(min(uint2(mu * float2(mw, mh)), uint2(mw, mh) - 1), 0));
    if (v.a >= kMemForget) return false;
    c = float4(v.rgb, 1);
    return true;
}
// Rendered-frame uv (at its depth) -> displayed uv; w <= 0: behind the displayed camera.
float3 ow_forward_at(float2 uv, float d) {
    const float4 f = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), clip_to_prev);
    return float3(f.x / f.w * 0.5 + 0.5, 0.5 - f.y / f.w * 0.5, f.w);
}
float3 ow_forward(float2 uv) { return ow_forward_at(uv, ow_depth(uv)); }
// Soft edge (flag 1024): beyond the rendered frame, a blur of the pixels along the edge that widens with the
// distance past it (no streaks: neighbouring rows mix). Neither darkened nor desaturated: either made the band
// stand out more.
float4 ow_soft_edge(float2 src, float2 inside) {
    const float2 px = float2(out_size);
    const float2 beyond = (src - inside) * px;  // from the edge to this pixel, in output pixels
    const float d = length(beyond);
    const float2 inward = -beyond / max(d, 1e-3);
    const float2 along = float2(-inward.y, inward.x);
    const float spread = min(4.0 + 0.6 * d, 192.0);
    const float2 lo = 0.5 / px, hi = 1.0 - lo;
    float4 c = 0;
    float total = 0;
    [unroll] for (int i = -3; i <= 3; ++i)
        [unroll] for (int j = 0; j < 3; ++j) {
            const float2 q = inside + (along * (float(i) * spread / 3.0) + inward * (float(j) * spread * 0.5 + 0.5)) / px;
            const float w = 1.0 / (1.0 + 0.25 * float(i * i) + float(j));
            c += ow_bilinear(clamp(q, lo, hi)) * w;
            total += w;
        }
    return c / total;
}
// Where the point at rendered-frame uv s is shown (f: ow_forward(s)), with the stretch's share of the warp.
// (two shares, flag 8192: the input's part of the warp's turn - wmat: the rendered frame's clip -> the camera turned by the
// input alone, rotation only, so any depth - by the first, the rest of it by the second; see follow_share)
float2 ow_input_at(float2 s) {
    const float4 f = mul(float4(s.x * 2 - 1, 1 - s.y * 2, 0, 1), wmat);
    return f.w > 1e-6 ? float2(f.x / f.w * 0.5 + 0.5, 0.5 - f.y / f.w * 0.5) : s;
}
// (the camera's movement apart, with a share of its own: f is where the spot lands with the turn and the movement, the turn
// alone moves it as it moves what is infinitely far - fr; see ShareSums)
float2 ow_lands_by(float2 s, float3 f, float input_share, float rest_share, float moved_share) {
    const float4 inf = mul(float4(s.x * 2 - 1, 1 - s.y * 2, (flags & 16) ? 0.0 : 1.0, 1), clip_to_prev);
    const float2 fr = inf.w > 1e-6 ? float2(inf.x / inf.w * 0.5 + 0.5, 0.5 - inf.y / inf.w * 0.5) : f.xy;
    const float2 moved = (f.xy - fr) * moved_share;
    if (flags & 8192) {
        const float2 fi = ow_input_at(s);
        return s + (fi - s) * input_share + (fr - fi) * rest_share + moved;
    }
    return s + (fr - s) * input_share + moved;
}
// (flag 65536: a character's own motion carried on - cs_own_up, t15, render px per game frame - for wproj.w game frames past
// the shown frame)
Texture2D<float4> ow_own_t : register(t15);
// (ow_dev 16384 - set_mem_two, development: the background memory's front layer - the nearest scenery seen at each spot, what
// is visible always replacing it - at t16, its depth at t17. The memory itself, the back layer, keeps a remembered surface
// clearly farther than what is visible now - the scenery behind a pole that passes in front of it. One surface a spot: grass
// it saw beside the beacon stayed under the beacon once the camera circled on, and came back in the strip a turn opened
// beside the character, where the beacon went on - Enshrouded capture 27. Taken alone the front layer lost the scenery
// behind: the synthetic orbit's uncovered areas +27-30%. Both: see ow_mem_fill)
Texture2D<float4> ow_memf_t : register(t16);
Texture2D<float2> ow_memfz_t : register(t17);
float2 ow_own(float2 s) {
    // (between game frames - wproj.w below 0, set_objects_between - none here: the continuous warp's field takes it per rendered
    // pixel, ow_between_px)
    if (!(flags & 65536) || wproj.w < 0) return float2(0, 0);
    uint mw, mh;
    ow_own_t.GetDimensions(mw, mh);
    const float2 size = float2(mw, mh);
    const float2 su = clamp((float2(rect.xy) + s * float2(rect.zw)) / size, (float2(rect.xy) + 0.5) / size, (float2(rect.xy + rect.zw) - 0.5) / size);
    return ow_own_t.SampleLevel(ow_linear, su, 0).xy / float2(rect.zw) * wproj.w;
}
// (set_objects_between: a rendered pixel's part of a mover's motion, rendered px - the mover's own whole, the scenery ahead of
// it stretched after it: cs_own_halo_v)
float2 ow_between_px(int2 p) {
    if (!(flags & 65536) || wproj.w >= 0) return float2(0, 0);
    const float4 o = ow_own_t.Load(int3(int2(rect.xy) + p, 0));
    return o.xy * o.z * wproj.w;
}
// (...and where a search for the pixel landing on uv begins: as if a mover around covered it. Begun at uv itself, the scenery
// the mover covers was found first - it lands there too - and the mover's outline cut off or not, row by row)
float2 ow_between_guess(float2 uv) {
    if (!(flags & 65536) || wproj.w >= 0) return float2(0, 0);
    const float4 o = ow_own_t.Load(int3(int2(rect.xy) + int2(min(uint2(saturate(uv) * float2(rect.zw)), rect.zw - 1)), 0));
    return o.xy / float2(rect.zw) * wproj.w;
}
// (whether a rendered spot is a character carried on along its own motion - cs_own_up writes none elsewhere)
bool ow_moves_on(float2 s) {
    uint mw, mh;
    ow_own_t.GetDimensions(mw, mh);
    const float2 size = float2(mw, mh);
    const int2 p = int2(rect.xy) + int2(min(uint2(saturate(s) * float2(rect.zw)), rect.zw - 1));
    const float4 o = ow_own_t.Load(int3(p, 0));
    return wproj.w < 0 ? o.w > 0.5 : any(abs(o.xy) > 0.01);
}
// The two frames blended (set_objects_between 2 - ow_dev 1048576, with flag 65536 between game frames): the shown frame and the
// one before it - t21 its picture, t23 its cs_to_prev; t22 the shown frame's. c: the shown frame's colour at src, where the
// search for uv ended.
// - Something of the shown frame lands on uv (the search's end lands within half an output pixel of it): that spot in the
//   frame before, along its own motion; where that shows the same surface - its nearness within 6 steps, moving on its own or
//   not as here, not the HUD - the two blended by how far back the moment shown lies (-wproj.w: 1 the frame before, 0 this
//   one). Shading and whatever has no usable motion fade from one frame to the next instead of stepping.
// - Nothing lands there, and the shown frame has a mover at uv: the strip the mover leaves when shown part of a frame back.
//   The shown frame has it covered; the frame before shows it - taken from there alone, at the scenery's own spot: by the
//   camera's part of the warp and of the motion as the scenery beside it has them (the search's end, if that is scenery;
//   else uv's own less the mover's part). The camera moving sideways, that is the neighbouring scenery's parallax, not
//   exactly the hidden scenery's.
Texture2D<float4> ow_prevc_t : register(t21);
Texture2D<float4> ow_toprev_t : register(t22);
Texture2D<float4> ow_prevto_t : register(t23);
int2 ow_rpx(float2 s) { return int2(rect.xy) + int2(min(uint2(saturate(s) * float2(rect.zw)), rect.zw - 1)); }
float2 tether_target(uint2 p, out bool held);
// (a rendered pixel's displacement as asked for - its own, before the continuous warp's solve pulls it towards what is beside
// it. The strip's scenery is found by it: beside an orbited character the scenery passes 50 px a refresh, the solved field
// there holds it back by tens of px, and the frame before was read that far off - on the character: pieces of it stood
// beside it, Armored Core VI. ow_dev 4194304, development: by the solved field, as before)
float2 ow_asked(int2 p, bool with_mover) {
    if (uint(threshold + 0.5) & 4194304u) return ow_tether_t.Load(int3(p, 0)) - (with_mover ? float2(0, 0) : ow_between_px(p));
    bool held;
    return tether_target(uint2(p), held) + (with_mover ? ow_between_px(p) : float2(0, 0));
}
float4 ow_two_frames(float4 c, float2 uv, float2 src) {
    if (!(flags & 65536) || wproj.w >= 0 || !(uint(threshold + 0.5) & 1048576u)) return c;
    const float2 rs = float2(rect.zw);
    const bool dbg = (uint(threshold + 0.5) & 2097152u) != 0;  // (FW_TWO_DEBUG, development: which case each pixel took, tinted)
    const float4 tn = ow_toprev_t.Load(int3(ow_rpx(src), 0));
    const float2 dl = ow_tether_t.SampleLevel(ow_linear, src, 0);
    const float2 miss = uv - (src + dl / rs);
    // (...and not between a mover's outline pixel and the scenery beside it, where the field read between the two jumps by the
    // mover's shift: the search can end there by chance - on neither - and the spot was blended with the frame before as the
    // one or the other: light and dark specks along the outline, Cyberpunk's walker. Within a surface the field differs from
    // its nearest pixel's by a quarter of a pixel at most - the continuous warp's limit)
    const bool on_one = all(abs(dl - ow_tether_t.Load(int3(ow_rpx(src) - int2(rect.xy), 0))) < 0.5);
    if (on_one && all(abs(miss * float2(out_size)) < 0.5)) {
        // (the user's rule, 2026-11-17: the frame before mixed in by the motion the camera does not explain - none
        // where it explains all of it, the warp by the camera shows that exactly; all from a rendered pixel of the pixel's own
        // motion up - see cs_to_prev)
        const float wb = tn.w > 0.5 ? (tn.w - 0.51) / 0.49 : tn.w / 0.49;
        if (wb <= 0.0) return c;
        const float2 q = src + tn.xy / rs;
        if (any(q < 0) || any(q > 1)) return c;
        const float4 tq = ow_prevto_t.Load(int3(ow_rpx(q), 0));
        // (...the four rendered pixels around it alike: the picture is finer than they are, and a mover's outline in the frame
        // before reaches a pixel past its mark - blended into the scenery beside it, a thin dark line stood where the mover had
        // been, Cyberpunk's walker with the camera moving)
        uint pw, ph;
        ow_prevto_t.GetDimensions(pw, ph);
        const float4 around = ow_prevto_t.GatherAlpha(ow_linear, (float2(rect.xy) + clamp(floor(q * rs - 0.5) + 1.0, 1.0, rs - 1.0)) / float2(pw, ph));
        const bool alike = tn.w > 0.5 ? all(around > 0.5) : !any(around > 0.5);
        if (abs(tq.z - tn.z) > 6.0 || !alike) return dbg ? lerp(c, float4(0, 0, 1, 1), 0.6) : c;
        if ((flags & 2) && ow_held(int3(min(uint2(q * float2(out_size)), out_size - 1), 0))) return c;
        if (dbg) return lerp(lerp(c, ow_prevc_t.SampleLevel(ow_linear, q, 0), saturate(-wproj.w) * saturate(wb)), float4(0, 1, 0, 1), tn.w > 0.5 ? 0.5 : 0.0);
        return lerp(c, ow_prevc_t.SampleLevel(ow_linear, q, 0), saturate(-wproj.w) * saturate(wb));
    }
    const int2 pu = ow_rpx(uv);
    const float4 ou = ow_own_t.Load(int3(pu, 0));
    float2 dc, tp;
    float ref_n = -1.0;  // (the nearness the hidden scenery has beside it, where known - see below)
    if (ou.w < 0.5) {
        // (scenery at uv, the search's end between a mover's outline pixel and the scenery: the shown frame's pixels right at
        // the mover's front. Their colour has the mover's edge in it - the picture is finer than the rendered pixels that say
        // what moves - and stayed behind as a dark line where the mover had been: from the frame before too, by uv's own)
        uint mw, mh;
        ow_own_t.GetDimensions(mw, mh);
        const float2 corner = floor(src * rs - 0.5) + 1.0;
        if (!any(ow_own_t.GatherAlpha(ow_linear, (float2(rect.xy) + clamp(corner, 1.0, rs - 1.0)) / float2(mw, mh)) > 0.5))
            return dbg ? lerp(c, float4(1, 1, 0, 1), 0.6) : c;
        dc = ow_asked(pu - int2(rect.xy), true);
        const float4 tu = ow_toprev_t.Load(int3(pu, 0));
        tp = tu.xy;
        ref_n = tu.z;
    } else if (tn.w < 0.5) {
        dc = ow_asked(ow_rpx(src) - int2(rect.xy), true);
        tp = tn.xy;
        ref_n = tn.z;
    } else {
        dc = ow_asked(pu - int2(rect.xy), false);
        tp = ow_toprev_t.Load(int3(pu, 0)).xy + ou.xy;
    }
    const float2 q = uv - dc / rs + tp / rs;
    if (any(q < 0) || any(q > 1)) return c;
    // (whatever the frame before shows there - the mover too, if it covered the spot then as well: it does now)
    if ((flags & 2) && ow_held(int3(min(uint2(q * float2(out_size)), out_size - 1), 0))) return c;
    // (2026-11-18: ...only scenery from the frame before - what was there then moved on its own (a mover, the weapon), or
    // is not as near as the scenery beside the strip (within 6 steps, as above): the strip's scenery was not there to take. In a
    // fast turn the frame before had the weapon or a mover's edge at that spot: a black crack beside the weapon, the outline frayed
    // - Cyberpunk seq_3 f190/196. Then the shown frame's own)
    const float4 tq = ow_prevto_t.Load(int3(ow_rpx(q), 0));
    if (tq.w > 0.5 || (ref_n >= 0.0 && abs(tq.z - ref_n) > 6.0)) return dbg ? lerp(c, float4(1, 0, 1, 1), 0.6) : c;
    if (dbg) return lerp(ow_prevc_t.SampleLevel(ow_linear, q, 0), float4(1, 0, 0, 1), 0.6);
    return ow_prevc_t.SampleLevel(ow_linear, q, 0);
}
// (ow_dev 256 - set_held_between: what is attached to the camera where it was alpha game frames before the shown frame - the
// moment the camera's position is shown for - each rendered pixel along its own motion to the previous frame, t18
// (cs_gun_motion: none where not attached). The HUD stays.)
Texture2D<float2> ow_gun_t : register(t18);
float2 ow_gun_shift(float2 s) {
    if (!(uint(threshold + 0.5) & 256u) || alpha == 0.0) return float2(0, 0);  // (ow_dev 256 - ow_dev comes later)
    return ow_gun_t.Load(int3(int2(rect.xy) + int2(min(uint2(saturate(s) * float2(rect.zw)), rect.zw - 1)), 0)) * alpha;
}
// (...the pixels carried with it - the mask's 0.65..0.9: warped by their share, not held - land there too: the gun, carried since
// CarriedFree, went on stepping with the game's frames, held pixels alone moved - Cyberpunk capture 22, 99% of it carried)
float2 ow_gun_carried(float2 s) {
    const float2 g = ow_gun_shift(s);
    if (all(g == 0)) return float2(0, 0);
    const float raw = ow_mask_t.Load(int3(clamp(int2(s * float2(out_size)), int2(0, 0), int2(out_size) - 1), 0)).x;
    // (ow_dev 65536 - set_motion_reference: every pixel's rest of its own motion, cs_ref_pick - the HUD alone stays)
    return raw < 0.9 && (raw >= 0.65 || (uint(threshold + 0.5) & 65536u)) ? g : float2(0, 0);
}
float2 ow_lands_raw(float2 s, float3 f);
float2 ow_lands(float2 s, float3 f) {
    if (ow_tether()) return s + ow_tether_t.SampleLevel(ow_linear, s, 0) / float2(rect.zw);
    return ow_lands_raw(s, f);
}
float2 ow_lands_raw(float2 s, float3 f) {
    if (!(flags & 128)) return f.xy + ow_gun_carried(s);
    const float4 m = ow_mask_at(s);
    return ow_lands_by(s, f, saturate(1.0 - m.x / 0.9), m.y, m.z) + ow_own(s) + ow_gun_carried(s);
}
// The rendered pixel that lands on uv, searched from it; false: none (behind the displayed camera). Where several
// surfaces land on uv (a near object passing in front of the scenery) or none does (what it uncovers), the search
// ends on whichever its steps happen to reach: neighbouring pixels can take different ones (doubled edges).
bool ow_search(float2 uv, out float2 src) {
    src = uv;
    if ((flags & 65536) && wproj.w < 0) src -= ow_between_guess(uv);
    const int steps = (flags & 128) ? 12 : 6;
    [loop] for (int it = 0; it < steps; ++it) {
        const float3 f = ow_forward(src);
        if (f.z <= 1e-6) return false;
        const float2 miss = uv - ow_lands(src, f);
        src += miss;
        if (all(abs(miss * float2(out_size)) < 0.25)) break;
    }
    return true;
}
// Forward splat (flag 4096): see ow_near.
// Every rendered pixel (not held) claims the spot it lands on, in rendered-pixel cells of the displayed picture:
// nearness << 22 | the claimant's offset from the cell (11 bits each, +1024). The nearest claim wins.
RWTexture2D<uint> wc_claims_u : register(u0);
[numthreads(8, 8, 1)] void cs_warp_claims_clear(uint3 id : SV_DispatchThreadID) {
    if (all(id.xy < rect.zw)) wc_claims_u[id.xy] = 0;
}
// (with uncovered areas filled from the memory - flag 2097152: a rendered pixel within two of a held one claims nothing.
// Its colour blends the held thing's edge - the halo of Cyberpunk's sharpened hand - and warped with the street it drew
// a dotted bright line where the street the turn uncovers began; left unclaimed, its spot is filled from the memory, which
// does not keep those pixels either - see mem_beside_held. Known: parts of a gun beside held ones are left unclaimed too -
// cracks of remembered street inside it, Cyberpunk; Requiem Leon. Since 2026-10-20 (flag 16384, the follow share): a held
// hand or character counts only where it is clearly nearer than this pixel - more than 6 nearness steps, ~14%: in front of
// it, this pixel the scenery at its edge. Its own held and carried parts, at its own depth, claim as before - left
// unclaimed, their spots were holes with no claims around, filled from the memory (synthetic turn: memory inside the gun
// 28128 -> 1835 px) - but only where it lands (l) on the object's own pixels (the mask there 0.65 or more: carried or
// held - inside it): carried by its share while the
// held part beside it stays, the hand's outer band slides; landing out on the scenery, it drew a dotted copy of the hand's
// edge a few px off it (synthetic strafe: "behind" false edges +10%) - Stalker 2's outline following the movement. The
// HUD counts at any depth: it stands at the scenery's depth (counted by depth alone, the scenery beside the text claimed
// again - faint panels +25-40%).
// (the part of it that depends on the rendered pixel alone - cs_warp_beside: 1 beside a held thing, claims nothing; 2 beside
// its own held part only, claims only where it lands on the object's own pixels - see cs_warp_claim; 0 neither)
// (over the rendered pixels' own tests - cs_warp_held, t12: each pixel's at its own spot, not again at each of the 32 spots
// around every pixel)
float ow_near_at(int2 r) { return ow_near(ow_depth_t.Load(int3(int2(rect.xy) + r, 0))); }
// (cs_warp_held's bits of the rendered pixels around a group of cs_warp_beside - its 8 x 8 and 2 more on every side - read
// once into the group's memory: each pixel looked at its 16 neighbours in the texture, 0.45 ms of the warp's 1.7 at Metro's
// 2227 x 1253 render, 7.6 times cs_warp_held itself. Outside the frame 0 - nothing held, nothing carried - as the bounds
// test skipped them)
groupshared uint wb_bits[12 * 12];
static int2 wb_base = int2(0, 0);
uint wb_at(int2 q) { const int2 l = q - wb_base; return wb_bits[l.y * 12 + l.x]; }
uint ow_beside_held(int2 r) {
    if (flags & 33554432) {  // (development, set_claim_rule_old: the rule as before 2026-10-20 - any held pixel within 2)
        [unroll] for (int k0 = 0; k0 < 16; ++k0) {
            const int2 q = r + kRetDirs[k0 & 7] * ((k0 >> 3) + 1);
            if (wb_at(q) & 1u) return 1;
        }
        return 0;
    }
    // (this pixel's nearness only where a held neighbour is compared with it - most have none)
    float here = 0;
    bool have_here = false;
    bool held_by = false;
    [unroll] for (int k = 0; k < 16; ++k) {
        const int2 q = r + kRetDirs[k & 7] * ((k >> 3) + 1);
        const uint h = wb_at(q);
        if (h & 1u) {
            // (ow_dev 128, development: only the HUD keeps its neighbours from claiming)
            if ((uint(threshold + 0.5) & 128u) && !(h & 2u)) continue;  // (ow_dev 128 - ow_dev comes later)
            if (!(flags & 16384) || (h & 2u)) return 1;
            if (!have_here) { here = ow_near_at(r); have_here = true; }
            if (ow_near_at(q) > here + 6.0) return 17;  // (16: a held character or weapon - not the HUD - see cs_warp_claim)
            held_by = true;
        }
    }
    return held_by ? 18 : 0;  // (16 too: a character's own part - see cs_warp_claim)
}
// A spot the scenery's surface (nearness nk) is stretched onto - the steps' end - whose rendered pixel is clearly nearer than
// that surface (> 6 nearness steps), or a held outline (0.95): not taken. The steps over a surface accept a spot with any of
// the four rendered pixels around on it (ow_on_surface: a near object's anti-aliased edge goes with it), so the scenery a
// turn uncovers beside a character took its colour from the character's own edge - a bright line at the strip's far side,
// moving with the scenery, opposite to the camera (Enshrouded captures 5-6: paths 7 and 1, 0.25-0.30 against 0.09). The
// claim then tries the next claimant, the ring the scenery behind / the memory. (By depth, not by the mask or ow_held: the
// character's last output pixel has a share blended from the scenery beside it - 0.70, it follows a little - and with
// characters carried on along their own motion none of it counts as held: tested that way, capture 6 kept the line.)
// set_rim_mode - read from `threshold` (ow_dev), unused by the warp (no flag bits left): 0 off, 1 the ring's stretch (path 7) alone,
// 2 (default) the claims' own steps too (paths 1/2). Synthetic suite, 2 against 0 (2026-10-22): "behind" false edges
// -14..-21% in the orbits, -2..-7% in the first-person scenes, error behind up to -6%, uncovered false edges -1..-2%;
// nothing worse. (Tried: by the mask - the character's 0.65 up - the same less 1-2% uncovered; also not taking rendered
// pixels beside a held nearer thing - the estimated turn's error behind +10-16%.)
// (the warp's development switches, carried in `threshold` - no flag bits left: bits 0-1 the rim mode, 4 ow_behind's steps at
// the far surface's own share - see ow_behind)
uint ow_dev() { return uint(threshold + 0.5); }
// (wh2.y 4 and up - the "Whole pixels" setting: the warp's picture from the nearest game pixel, see ow_nearest; off: bilinear)
float4 ow_pick(float2 uv) { return ow_wh2_base() >= 3.5 ? ow_nearest(uv) : ow_bilinear(uv); }
bool ow_rim(float2 s, float nk) {
    if ((ow_dev() & 3u) == 0) return false;
    const float m = ow_mask_t.Load(int3(min(uint2(saturate(s) * float2(out_size)), out_size - 1), 0)).x;
    return (m >= 0.94 && m < 0.955) || ow_near(ow_depth(s)) > nk + 6.0;
}
bool ow_beside_carried(int2 r) {
    float here = 0;
    bool have_here = false;
    [unroll] for (int k = 0; k < 16; ++k) {
        const int2 q = r + kRetDirs[k & 7] * ((k >> 3) + 1);
        if (!(wb_at(q) & 4u)) continue;
        if (!have_here) { here = ow_near_at(r); have_here = true; }
        if (ow_near_at(q) > here + 6.0) return true;
    }
    return false;
}
// What of the claim's rules depends on the rendered pixel alone, once per shown game frame (the warp's inputs are the same
// for all its refreshes): 4 held, claims nothing; 1 beside a held thing (ow_beside_held) or a carried one (ow_beside_carried),
// claims nothing; 2 beside its own held part, claims only landing on the object's own pixels. Read by cs_warp_claim at t12.
// (Each of the two looks at 16 rendered pixels around, the share and the mask at each: done for every refresh, they were
// 0.33 of the warp's 1.8 ms at 4K, AC6)
// (first each rendered pixel's own tests at its spot - cs_warp_held: 1 held, 2 the HUD - the mask above 0.97 -, 4 carried -
// the mask 0.65 to 0.9; then cs_warp_beside over them, t12)
[numthreads(8, 8, 1)] void cs_warp_held(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    const int3 qi = int3(min(uint2((float2(id.xy) + 0.5) / float2(rect.zw) * float2(out_size)), out_size - 1), 0);
    const float m = ow_mask_t.Load(qi).x;
    wc_claims_u[id.xy] = (ow_held(qi) ? 1u : 0u) | (m > 0.97 ? 2u : 0u) | (m >= 0.65 && m < 0.9 ? 4u : 0u);
}
[numthreads(8, 8, 1)] void cs_warp_beside(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    wb_base = int2(gid.xy) * 8 - 2;
    for (uint t = gi; t < 144; t += 64) {
        const int2 q = wb_base + int2(t % 12, t / 12);
        wb_bits[t] = all(q >= 0) && all(q < int2(rect.zw)) ? ow_claims_t.Load(int3(q, 0)) : 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= rect.zw)) return;
    const int2 r = int2(id.xy);
    uint rule = 0;
    if (flags & 2) {
        // (the bits of the 16 neighbours together first: no held or carried one around - most pixels - no rule)
        uint around = 0;
        [unroll] for (int k = 0; k < 16; ++k) around |= wb_at(r + kRetDirs[k & 7] * ((k >> 3) + 1));
        if (wb_at(r) & 1u) rule = 4;
        else if (around & 5u) {
            if (flags & 2097152) rule = ow_beside_held(r);
            // (ow_dev 8 - the character marked carried under a measured orbit, cs_share_up's flag 64: not held, it moves with
            // the orbit, so ow_beside_held does not see it. Its rim - rendered pixels at the scenery's depth carrying its colour -
            // claimed as scenery and slid off with it: a bright outline round the area behind it the turn uncovers, Enshrouded
            // seq_2. A rendered pixel within two of a carried one clearly nearer - more than 6 nearness steps - claims nothing
            // either - a character, not the HUD: 16, see cs_warp_claim)
            if ((ow_dev() & 8u) && ow_beside_carried(r)) rule = 17;
        }
    }
    wc_claims_u[id.xy] = rule;
}
// (the continuous warp: each rendered pixel's place in its field worked out here, where the claim needs it anyway, and kept
// for the warp's steps (u1, t19 of the warp) - a pass of its own did the same work again: see cs_tether_final)
float2 tether_field_at(uint2 p);
RWTexture2D<float2> tt_field_u : register(u1);
[numthreads(8, 8, 1)] void cs_warp_claim(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    const float2 s = (float2(id.xy) + 0.5) / float2(rect.zw);
    float2 tether_d = 0;
    if (ow_tether()) {
        tether_d = tether_field_at(id.xy);
        tt_field_u[id.xy] = tether_d;
    }
    const uint rule = ow_claims_t.Load(int3(id.xy, 0));  // (cs_warp_beside's)
    if (rule & 4) return;
    const float3 f = ow_forward(s);
    if (f.z <= 1e-6) return;
    const float2 l = ow_tether() ? s + tether_d / float2(rect.zw) : ow_lands_raw(s, f);  // (raw: t19 is the blocks here, see ow_lands)
    // (ow_dev 512 / 1024 - set_beside_moved, development: beside a held character the rule only once this pixel has moved a
    // rendered pixel - 512 - or half of one - 1024 - from where it is in the rendered frame. The held character stays where
    // the frame shows it; the copy of its edge this pixel carries is then within the edge's own soft rendered pixel, as in
    // the frame itself. Always, its spot was refilled from elsewhere even standing still: the edge came out in steps of
    // whole rendered pixels - 3x3 at 4K from 720p, Enshrouded's head and shoulders)
    const float moved_max = (ow_dev() & 512u) ? 1.0 : (ow_dev() & 1024u) ? 0.5 : -1.0;
    // (the same beside its own held part - 2: standing still, a hair strand in front of the held outline, the mask there the
    // scenery's, was left unclaimed and filled from the memory's old hair - dark notches round the head, Enshrouded capture 21)
    const bool near_edge = (rule & 16) && all(abs((l - s) * float2(rect.zw)) < moved_max);
    if (((rule & 1) && !near_edge) || ((rule & 2) && !near_edge && ow_mask_t.Load(int3(min(uint2(saturate(l) * float2(out_size)), out_size - 1), 0)).x < 0.65)) return;
    if (any(l < 0) || any(l >= 1)) return;
    const int2 cell = int2(l * float2(rect.zw));
    const int2 d = int2(id.xy) - cell;
    if (any(abs(d) > 1023)) return;
    InterlockedMax(wc_claims_u[cell], (uint(ow_near(ow_depth(s))) << 22) | (uint(d.x + 1024) << 11) | uint(d.y + 1024));
}
// The continuous warp's field (see ow_tether). Solved on blocks of 2x2 rendered pixels - a quarter of the work: each block the
// displacement of its nearest pixel as the warp asks for it, in rendered px (the shares without the HUD's hold - the HUD is
// laid over, it drags nothing), with that pixel's nearness beside it; then coarse to fine (alpha: the step, in blocks), every
// pair of the 8 neighbours `step` apart: how far they pull apart or slide past each other beyond kTetherL px a px, each taking
// its part by nearness - weight ~ (1 / distance)^2, the nearer keeps its motion - ping-pong between two textures; last, each
// rendered pixel its own displacement plus the corrections of the blocks around it at its own distance (cs_tether_final).
// (At every rendered pixel, its depth read and its nearness worked out again at each of the 8 neighbours in each of 20
// passes, it cost 1.3-1.6 ms a refresh in game: refreshes missed in AC6, Requiem, Cyberpunk, RE2 - user 2026-11-07)
// (ow_dev 524288 - one of the game's generated images: what is carried with the camera - the weapon and hand, the mask's 0.65..0.9 -
// stays where the image has it, which shows it at its own moment already. Moved by its share of the camera's movement since then
// - at the weapon's depth a strafe's hundreds of pixels - and pulled along by the scenery beside it in the solve, it went 10-22 px
// aside and tore, Cyberpunk DLSS FG seq_5: 5-30% of the weapon off the image. Pinned: no displacement asked, none taken from the
// solve - its blocks nearer than anything, see cs_tether_init)
// (The mask is the frame's, the image's weapon a few px off it - and its outline, the mask's 0.95, is no part of the 0.65..0.9:
// up to 800 of the weapon's pixels outside it, up to 5 rendered px from it, Cyberpunk DLSS FG seq_6 strafing. Each asked for the
// weapon's hundreds of pixels and, the nearest of its block, dragged the distant scenery above the weapon after it in a cone, up
// to 6 px off what it asks for: the distance wobbled. So also a pixel with a carried one within 6 rendered px - 8 directions, 3
// distances, in rendered px: the offset is the game's, the same at any output size - on the same surface as it: within a doubling
// of its distance.)
bool tether_gen_held(float2 s) {
    if (!(ow_dev() & 524288u)) return false;
    const float mo = ow_mask_t.Load(int3(min(uint2(s * float2(out_size)), out_size - 1), 0)).x;
    if (mo >= 0.65 && mo < 0.9) return true;
    const float n = ow_near(ow_depth(s));
    [loop] for (int r = 2; r <= 6; r += 2)
        [loop] for (int k = 0; k < 8; ++k) {
            const float2 q = saturate(s + float2(kRetDirs[k] * r) / float2(rect.zw));
            const float mq = ow_mask_t.Load(int3(min(uint2(q * float2(out_size)), out_size - 1), 0)).x;
            if (mq >= 0.65 && mq < 0.9 && n >= ow_near(ow_depth(q)) - 32.0) return true;
        }
    return false;
}
// (held: tether_gen_held at p - handed back, so that its callers do not work it out a second time)
float2 tether_target(uint2 p, out bool held) {
    const float2 s = (float2(p) + 0.5) / float2(rect.zw);
    const float3 f = ow_forward(s);
    float2 l = s;
    held = tether_gen_held(s);
    if (f.z > 1e-6) {
        if (flags & 128) {
            // (with the follow share, the shares alone - ow_mask_at would also gather the HUD, laid over instead: see above)
            float4 m;
            if (!(flags & 16384)) m = ow_mask_at(s);
            else {
                uint sw, sh;
                ow_share_t.GetDimensions(sw, sh);
                const float2 size = float2(sw, sh);
                const float2 su = clamp((float2(rect.xy) + s * float2(rect.zw)) / size, (float2(rect.xy) + 0.5) / size, (float2(rect.xy + rect.zw) - 0.5) / size);
                const float4 share = ow_share_t.SampleLevel(ow_linear, su, 0);
                m = float4(0.9 * (1.0 - share.x), share.y, share.z, 0);
            }
            l = ow_lands_by(s, f, saturate(1.0 - m.x / 0.9), m.y, m.z) + ow_own(s) + ow_gun_carried(s);
        } else {
            l = f.xy + ow_gun_carried(s);
        }
        // (what is on a sight's glass - the mask's 0.96, see cs_mask - goes with the camera: the red dot drawn at the
        // distance of the scenery behind the glass, not moving with it)
        const float mo = ow_mask_t.Load(int3(min(uint2(s * float2(out_size)), out_size - 1), 0)).x;
        if (mo > 0.955 && mo < 0.97) l = s;
        if (held) l = s;  // (a generated image's weapon: see tether_gen_held)
    }
    return (l - s) * float2(rect.zw);
}
// (blocks of B x B rendered pixels, B = groups_x: sized so that there are about 960 x 540 of them whatever the game renders at)
uint tether_b() { return max(1u, groups_x & 65535u); }  // (the high bits: the no-stretch test's picks on the final warp - ow_fill_mode)
uint2 tether_blocks() { return (rect.zw + tether_b() - 1) / tether_b(); }
RWTexture2D<float4> tt_half_u : register(u0);  // (the blocks: displacement xy, rendered px; z its nearness)
RWTexture2D<float2> tt_tb_u : register(u1);    // (the blocks' displacement as asked for - their corrections are against it)
Texture2D<float4> tt_half_t : register(t19);
Texture2D<float2> tt_tb_t : register(t20);
RWTexture2D<float2> tt_out_u : register(u0);
// (each block's nearest pixel, x | y << 16, and its nearness: from the depth alone, so once per shown game frame - cs_tether_pick, for
// every refresh of it; picked again at each, it was B x B depth reads a block, 16 at 1080p, 64 at 4K)
RWTexture2D<uint2> tt_pick_u : register(u0);
static const int2 kTpDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(1, -1), int2(-1, 1), int2(-1, -1)};
Texture2D<uint2> tt_pick_t : register(t20);
// (a thread per piece of 4 x 4 rendered pixels of a block, walking them in turn as one thread a block walked its pixels
// before; the pieces' answers - each the first pixel of its nearest, in the block's reading order - joined in the group's
// memory. Up to 4 x 4 blocks that is one thread a block, as before; bigger blocks split: one thread a block left the GPU short
// of threads - 8 x 8 blocks at 1080p, 32k threads of 64 reads in turn, cost 1.7-2.1x the 4 x 4 blocks' (EDF6, Dark Souls
// seq_1, clock locked) - and every 4K render, 8 x 8 by default, paid it. A thread per pixel instead cost 2.3x the old pass at
// 4 x 4: the same picks either way)
groupshared uint tp_n[64], tp_kn[64], tp_s[64], tp_ks[64];
bool tether_pick_alone(uint2 p, float n) {
    // (ow_dev 8388608, default - a surface, not a point: the nearest pixel that has a neighbour on its own surface (within 6
    // nearness steps, ~14% of the distance - as the two frames' same-surface test). A pixel alone at its distance - Returnal's
    // specks at the lens, ~375 of them in grass, each nearer than anything and none with a neighbour at its depth - stood for
    // its block and held the scenery around to its own motion, 1,000-20,000 px: the picture torn (seq_3 frame 114). Such a pixel
    // still moves by its own motion; it only no longer holds others. A block of such pixels alone keeps its nearest)
    bool alone = (uint(threshold + 0.5) & 8388608u) != 0;
    [unroll] for (int j = 0; j < 8 && alone; ++j) {
        const int2 qq = int2(p) + kTpDirs[j];
        if (any(qq < 0) || any(qq >= int2(rect.zw))) continue;
        alone = abs(ow_near_at(qq) - n) > 6.0;
    }
    return alone;
}
[numthreads(64, 1, 1)] void cs_tether_pick(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    const uint bs = tether_b(), side = alpha > 0.5 ? 4u : bs, ns = (bs + side - 1) / side, pieces = ns * ns, per = 64u / pieces;  // (blocks a group; B <= 32; alpha 0 - set_progressive_exact off: the block whole, as before)
    const uint2 hs = tether_blocks();
    const uint sub = gi / pieces, piece = gi % pieces;
    const uint bi = (gid.y * 1024u + gid.x) * per + sub;
    const bool mine = sub < per && bi < hs.x * hs.y;
    const uint2 blk = uint2(bi % hs.x, bi / hs.x);
    // (the piece's walk, as the block's was: the first of its nearest, and the first of its nearest with a neighbour on its surface)
    float bn = -1.0, bn_any = -1.0;
    uint bk = 0xFFFFFFFFu, bk_any = 0xFFFFFFFFu;
    if (mine) {
        const uint2 o = uint2(piece % ns, piece / ns) * side;
        const uint2 e = min(o + side, uint2(bs, bs));
        [loop] for (uint y = o.y; y < e.y; ++y)
            [loop] for (uint x = o.x; x < e.x; ++x) {
                const uint2 p = blk * bs + uint2(x, y);
                if (any(p >= rect.zw)) continue;
                const uint k = y * bs + x;
                const float n = ow_near_at(int2(p));
                if (n > bn_any) { bn_any = n; bk_any = k; }
                if (n <= bn) continue;
                if (!tether_pick_alone(p, n)) { bn = n; bk = k; }
            }
    }
    if (pieces == 1) {  // (the block whole: as before, no joining - pieces is the same for the whole dispatch)
        if (mine) {
            if (bn < 0) { bn = bn_any; bk = bk_any; }
            const uint2 bp = bk == 0xFFFFFFFFu ? blk * bs : blk * bs + uint2(bk % bs, bk / bs);
            tt_pick_u[blk] = uint2(bp.x | (bp.y << 16), asuint(bn));
        }
        return;
    }
    // (joined: the nearest of the pieces', the first in reading order among those at it - nearness is > 0, so its bits order as it)
    if (gi < per) { tp_n[gi] = 0; tp_s[gi] = 0; tp_kn[gi] = 0xFFFFFFFFu; tp_ks[gi] = 0xFFFFFFFFu; }
    GroupMemoryBarrierWithGroupSync();
    if (mine) {
        if (bn_any > 0) InterlockedMax(tp_n[sub], asuint(bn_any));
        if (bn > 0) InterlockedMax(tp_s[sub], asuint(bn));
    }
    GroupMemoryBarrierWithGroupSync();
    if (mine) {
        if (bn_any > 0 && asuint(bn_any) == tp_n[sub]) InterlockedMin(tp_kn[sub], bk_any);
        if (bn > 0 && asuint(bn) == tp_s[sub]) InterlockedMin(tp_ks[sub], bk);
    }
    GroupMemoryBarrierWithGroupSync();
    if (mine && piece == 0) {
        const bool on_surface = tp_s[sub] != 0;
        const uint kk = on_surface ? tp_ks[sub] : tp_kn[sub];
        float n = on_surface ? asfloat(tp_s[sub]) : asfloat(tp_n[sub]);
        uint2 bp = blk * bs + uint2(kk % bs, kk / bs);
        if (tp_n[sub] == 0) { n = -1.0; bp = blk * bs; }  // (no pixel of it inside the frame)
        tt_pick_u[blk] = uint2(bp.x | (bp.y << 16), asuint(n));
    }
}
// How far each block's surface runs on unbroken in each of the 8 directions (kRetDirs), in blocks, up to 64 - one byte each,
// directions 0-3 in x, 4-7 in y: every block on the way within 6 nearness steps a block of distance of the one before. From the
// picks' nearness, so once per shown game frame with them: cs_tether_reach0 the first block, then cs_tether_reach doubling it
// (alpha 1, 2, ..., 32). The solve's coarse passes pair blocks up to 64 apart: whether two are one surface is whether the run
// reaches from one to the other - see tether_pull.
Texture2D<uint2> tt_reach_t : register(t21);
RWTexture2D<uint2> tt_reach_u : register(u0);
uint tether_reach(uint2 r, int k) { return ((k < 4 ? r.x : r.y) >> (8u * uint(k & 3))) & 255u; }
uint2 tether_reach_set(uint2 r, int k, uint v) {
    const uint s = 8u * uint(k & 3);
    if (k < 4) r.x = (r.x & ~(255u << s)) | (v << s); else r.y = (r.y & ~(255u << s)) | (v << s);
    return r;
}
[numthreads(8, 8, 1)] void cs_tether_reach0(uint3 id : SV_DispatchThreadID) {
    const int2 hs = int2(tether_blocks());
    if (any(int2(id.xy) >= hs)) return;
    const float n = asfloat(tt_pick_t.Load(int3(id.xy, 0)).y);
    uint2 r = 0;
    [unroll] for (int k = 0; k < 8; ++k) {
        const int2 q = int2(id.xy) + kRetDirs[k];
        if (any(q < 0) || any(q >= hs)) continue;
        if (abs(asfloat(tt_pick_t.Load(int3(q, 0)).y) - n) <= 6.0 * length(float2(kRetDirs[k]))) r = tether_reach_set(r, k, 1u);
    }
    tt_reach_u[id.xy] = r;
}
[numthreads(8, 8, 1)] void cs_tether_reach(uint3 id : SV_DispatchThreadID) {
    const int2 hs = int2(tether_blocks());
    if (any(int2(id.xy) >= hs)) return;
    const uint L = uint(alpha + 0.5);
    const uint2 r = tt_reach_t.Load(int3(id.xy, 0));
    uint2 o = r;
    [unroll] for (int k = 0; k < 8; ++k) {
        if (tether_reach(r, k) < L) continue;  // (broken within L: as it is)
        const int2 q = int2(id.xy) + kRetDirs[k] * int(L);
        const uint w = all(q >= 0) && all(q < hs) ? min(tether_reach(tt_reach_t.Load(int3(q, 0)), k), L) : 0u;
        o = tether_reach_set(o, k, L + w);
    }
    tt_reach_u[id.xy] = o;
}
[numthreads(8, 8, 1)] void cs_tether_init(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= tether_blocks())) return;
    const uint2 pick = tt_pick_t.Load(int3(id.xy, 0));
    const uint2 bp = uint2(pick.x & 0xFFFFu, pick.x >> 16);
    // (a generated image's weapon - tether_gen_held: its block nearer than anything by far - the solve's pulls weigh by nearness,
    // so it takes none and what is beside it takes all; and no rendered pixel takes its correction, see tether_field_at)
    bool held;
    float2 d = tether_target(bp, held);
    // (asked to land off the screen: as far as a block past its edge - how far beyond does not show, but it is what the block
    // holds the others to. A gauntlet's pixel coming in at the screen's foot, taken as scenery a hand's breadth from the lens,
    // asked 9,962 px walking backwards and dragged the floor 50-290 px at the limit's slope - specks, DOOM seq_3 f110)
    const float2 sp = float2(bp) + 0.5, m = float(tether_b());
    const float2 tx = d > 0 ? (float2(rect.zw) + m - sp) / max(d, 1e-6) : d < 0 ? (-m - sp) / min(d, -1e-6) : float2(1, 1);
    d *= saturate(min(tx.x, tx.y));
    const float bn = asfloat(pick.y) + (held ? 4096.0 : 0.0);
    // (development, TetherDetail - see tether_limit_at: the block's detail, the shown frame's luma range over a 3 x 3 grid of the
    // block, tone-compressed l / (1 + l); kept in w through the passes. 0 without the variant, as always)
    float det = 0;
    [branch] if (((uint(floor((wh2.y + 0.5) / 8.0)) >> 8) & 15u) != 0) {
        float lo = 1e9, hi = -1e9;
        [unroll] for (int j = 0; j < 9; ++j) {
            const float2 s = (float2(id.xy * tether_b()) + float(tether_b()) * (float2(j % 3, j / 3) + 0.5) / 3.0) / float2(rect.zw);
            const float l = dot(ow_color_t.SampleLevel(ow_linear, s, 0).rgb, float3(0.2126, 0.7152, 0.0722));
            const float c = max(l, 0.0) / (1.0 + max(l, 0.0));
            lo = min(lo, c); hi = max(hi, c);
        }
        det = hi - lo;
    }
    tt_half_u[id.xy] = float4(d, bn, det);
    tt_tb_u[id.xy] = d;
}
// One pair of blocks, dp and its neighbour dq in direction k, step blocks apart (ap, aq: their displacements as asked for): the
// pull on dp if they part by more than the limit, added to corr (true then)
// (the stretch limit, rendered px a px, of the block being solved - set by its pass before its pairs, see tether_limit_at)
static float tp_lim = kTetherL;
bool tether_pull(float3 dp, float3 dq, float2 ap, float2 aq, bool same, int k, int step, inout float2 corr) {
    const float len = length(float2(kRetDirs[k]));
    const float2 n = float2(kRetDirs[k]) / len;
    // (pulling apart along the pair, and sliding past each other across it: both bounded - a slide unbounded tore the
    // scenery above a held gun from the rows beside it, held back by the stretch; pushing together stays free)
    // (one surface - same: every block from one to the other within 6 nearness steps of the one before, as "the same surface"
    // everywhere else - keeps the shape it asks for: what bounds the pair is how far they part beyond what they asked for. Spreading apart as asked - nearer to the camera
    // shown at an earlier moment, walking backwards - is the surface magnified, nothing uncovered: bounded as it is, the floor
    // at the screen's foot, asking thousands of px off the screen, dragged the floor above it 100-250 px at the limit's slope -
    // the floor speckled, DOOM seq_3 f110. Whether two blocks far apart are one surface is not how near their nearness is: 6
    // steps a block of the way, the pillar beside the scenery behind it - 85 apart - was one surface 16 blocks apart and more,
    // the coarse passes never dragged the scenery and the pillar filled the strip it tore from, 80 px too wide - f112; 6 steps
    // at most, the floor 16 blocks apart was two and the coarse passes dragged it as before - specks)
    const float2 dd = dq.xy - dp.xy - (same ? aq - ap : float2(0, 0));
    const float2 t = float2(-n.y, n.x);
    const float lim = tp_lim * float(tether_b()) * len * float(step);  // (a block is B rendered px)
    const float a = dot(dd, n) - lim, b = abs(dot(dd, t)) - lim;
    if (!(a > 0 || b > 0)) return false;
    const float2 v = n * max(a, 0.0) + t * (sign(dot(dd, t)) * max(b, 0.0));
    corr += v / (1.0 + exp2(clamp((dp.z - dq.z) / 16.0, -60.0, 60.0)));
    return true;
}
// Steps chosen per area (development, set_tether_adaptive - the Feature test's variant): a far step only does anything where a
// large tear has to be spread - each far step left out on its own, 92-100% of what changed in the field lay where this finds
// such a tear, 0.3-11% of the picture (synthetic turn / cross_turn at 30 fps, 2026-11-20). A tear of e rendered px beyond the
// limit, between neighbours on different surfaces, takes e / kTetherL rendered px of stretch to close: that, in blocks, is the
// reach it needs. cs_tether_need: each 8 x 8 blocks' largest, from the displacements asked for (nothing else is torn at the
// start: a surface asks for its own shape); cs_tether_span: each 8 x 8 blocks' step - the largest power of 2 a need within
// twice that step's distance asks for (a need in [s, 2s) reaches at most 2s blocks), up to 64; cs_tether_step then takes
// per block the far step of the pass where that is needed, the near one elsewhere (alpha = far + 128 x near).
RWTexture2D<float> tt_need_u : register(u0);
Texture2D<float> tt_need_t : register(t22);
Texture2D<float> tt_span_t : register(t22);
groupshared float tn_max[64];
[numthreads(8, 8, 1)] void cs_tether_need(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    const int2 hs = int2(tether_blocks());
    const int2 p = int2(id.xy);
    float e = 0;
    if (all(p < hs)) {
        const float z = tt_half_t.Load(int3(p, 0)).z;
        const float2 ap = tt_tb_t.Load(int3(p, 0));
        [unroll] for (int k = 0; k < 8; ++k) {
            const int2 q = p + kRetDirs[k];
            if (any(q < 0) || any(q >= hs)) continue;
            const float len = length(float2(kRetDirs[k]));
            if (abs(tt_half_t.Load(int3(q, 0)).z - z) <= 6.0 * len) continue;  // (one surface: nothing torn at the start)
            const float2 n = float2(kRetDirs[k]) / len, t = float2(-n.y, n.x);
            const float2 dd = tt_tb_t.Load(int3(q, 0)) - ap;
            e = max(e, max(dot(dd, n), abs(dot(dd, t))) - kTetherL * float(tether_b()) * len);
        }
    }
    tn_max[gi] = e / (kTetherL * float(tether_b()));
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (gi < s) tn_max[gi] = max(tn_max[gi], tn_max[gi + s]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) tt_need_u[gid.xy] = tn_max[0];
}
// (a group a tile, its 64 threads sharing the 35 x 35 tiles around - one thread a tile did all 1,225 alone, at 2,000 threads
// in all it cost as much as the skip saved, synthetic turn FW_PROFILE 2026-11-20)
groupshared float ts_max[64];
[numthreads(64, 1, 1)] void cs_tether_span(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    const int2 ts = int2((tether_blocks() + 7) / 8);
    float r = 0;
    for (uint i = gi; i < 35u * 35u; i += 64u) {
        const int2 d = int2(int(i % 35u) - 17, int(i / 35u) - 17);
        const int2 u = int2(gid.xy) + d;
        if (any(u < 0) || any(u >= ts)) continue;
        const float need = min(tt_need_t.Load(int3(u, 0)), 64.0);
        // (any tear at all: one under a block's limit - a strafe's parallax edge - closed by the passes as any other; left out, the
        // uncovered strips of the synthetic strafes came out 4-12% worse, 2026-11-20)
        if (need <= 0.0) continue;
        const float s = need < 1.0 ? 1.0 : exp2(floor(log2(need)));
        if (float(max(max(abs(d.x), abs(d.y)) - 1, 0)) * 8.0 <= 2.0 * s) r = max(r, s);  // (the blocks between the two tiles, at the least)
    }
    ts_max[gi] = r;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (gi < s) ts_max[gi] = max(ts_max[gi], ts_max[gi + s]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0 && all(int2(gid.xy) < ts)) tt_need_u[gid.xy] = ts_max[0];  // (u0: the span's own texture)
}
// The stretch limit at block p (development, dev keys TetherLimit / TetherWidth - set_tether_limit; code 0: kTetherL as always).
// code = floor(wh2.y / 8): its low 4 bits the limit in quarters of a px a px (0: kTetherL), the next 4 the band's width cap in
// 16 output px at 1080p (0: none). With a cap the limit grows with the tear within reach - the span (see cs_tether_need: the
// reach a tear needs at kTetherL, in blocks, a power of 2 at most 2x under) - so that the band is about that wide whatever
// the tear: limit = max(L, tear / W). Needs the span (set_tether_skip, on by default); without it, L alone.
// Bits 8-11 (TetherDetail, d): flat blocks may stretch more - the limit times 1 + d where the block's detail (see cs_tether_init)
// is 0, falling to 1x by a luma range of 0.04 (tone-compressed): the stretch goes where the eye finds nothing to compare.
float tether_limit_at(int2 p, bool have_span, float detail) {
    const uint code = uint(floor((wh2.y + 0.5) / 8.0));
    if (code == 0) return kTetherL;
    const uint lq = code & 15u, wq = (code >> 4) & 15u, dq = (code >> 8) & 15u;
    float l = lq == 0 ? kTetherL : 0.25 * float(lq);
    if (dq != 0) l *= lerp(1.0 + float(dq), 1.0, saturate(detail / 0.04));
    if (wq != 0 && have_span) {
        const float w = 16.0 * float(wq) * float(rect.w) / 1080.0;  // (the cap in rendered px)
        const float tear = tt_span_t.Load(int3(p / 8, 0)) * kTetherL * float(tether_b());
        l = max(l, tear / max(w, 1.0));
    }
    return l;
}
[numthreads(8, 8, 1)] void cs_tether_step(uint3 id : SV_DispatchThreadID) {
    const uint2 hs = tether_blocks();
    if (any(id.xy >= hs)) return;
    const int2 p = int2(id.xy);
    // (alpha < 0: the last pass - its blocks' correction against the displacement asked for written in place of the displacement, for
    // tether_field_at: one texture read a block there instead of two, for every rendered pixel)
    int step = max(1, int(abs(alpha) + 0.5));
    // (+16384: blocks with no tear within reach - span 0, see cs_tether_need - as they were: nothing to correct there; set_tether_skip.
    // The first pass copies them across; +32768, every later one: both textures hold them already - nothing read or written)
    const bool skip_quiet = (step & 16384) != 0, copied = (step & 32768) != 0;
    step &= 16383;
    const float span = step >= 128 || skip_quiet ? tt_span_t.Load(int3(p / 8, 0)) : 0.0;
    if (skip_quiet && span < 0.5) {
        if (!copied) tt_half_u[p] = tt_half_t.Load(int3(p, 0));
        return;
    }
    const float4 dp = tt_half_t.Load(int3(p, 0));
    if (step >= 128) step = max(step >> 7, min(step & 127, int(span + 0.5)));  // (per area - see cs_tether_need)
    // (averaged projections: each violated pair's correction, their mean - summed, a pixel between two pulling neighbours
    // overshot and the band came out streaked)
    float2 corr = 0;
    float count = 0;
    tp_lim = tether_limit_at(p, skip_quiet, dp.w);
    const uint2 reach = tt_reach_t.Load(int3(p, 0));
    [unroll] for (int k = 0; k < 8; ++k) {
        const int2 q = p + kRetDirs[k] * step;
        if (any(q < 0) || any(q >= int2(hs))) continue;
        const float4 dq = tt_half_t.Load(int3(q, 0));
        // (one surface - see tether_pull: steps 1 and 2 through the block between, as cs_tether_fine; further, the run)
        const float lim_z = 6.0 * length(float2(kRetDirs[k]));
        const float zm = tt_half_t.Load(int3(p + kRetDirs[k] * (step >> 1), 0)).z;
        const bool same = step <= 2 ? abs(dp.z - zm) <= lim_z && abs(zm - dq.z) <= lim_z : tether_reach(reach, k) >= uint(step);
        if (tether_pull(dp.xyz, dq.xyz, tt_tb_t.Load(int3(p, 0)), tt_tb_t.Load(int3(q, 0)), same, k, step, corr)) count += 1.0;
    }
    const float2 solved = dp.xy + (count > 0 ? corr / count : float2(0, 0));
    tt_half_u[p] = float4(alpha < 0 ? solved - tt_tb_t.Load(int3(p, 0)) : solved, dp.z, dp.w);  // (w: the block's detail - see cs_tether_init)
}
// The solver's fine end - step 2 once, then step 1 four times, the default (set_tether_iterations) - in one dispatch: a 16 x 16
// group's blocks and 6 around them (2 + 4 x 1, as far as five passes reach) in groupshared, the five passes between barriers.
// The same pairs, the same arithmetic, the same order: the same result as five cs_tether_step passes, without four dispatches
// and the round trips through memory between them. Blocks by the tile's edge go wrong pass by pass - their neighbours outside
// it are missing - but none of them reaches the 16 x 16 the group writes.
static const int kTfOut = 16, kTfHalo = 6, kTfSide = kTfOut + 2 * kTfHalo;
groupshared float2 tf_a[kTfSide * kTfSide];
groupshared float2 tf_b[kTfSide * kTfSide];
groupshared float tf_z[kTfSide * kTfSide];  // (the nearness: no pass changes it)
groupshared float2 tf_t[kTfSide * kTfSide];  // (the displacement asked for - see tether_pull)
[numthreads(16, 16, 1)] void cs_tether_fine(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    const int2 hs = int2(tether_blocks());
    const int2 o = int2(gid.xy) * kTfOut - kTfHalo;
    // (alpha + 16384, set_tether_skip: a group whose 16 x 16 blocks - 2 x 2 spans' tiles - have no tear within reach writes them as
    // they are; the work skipped, the barriers kept - every thread of the group alike)
    bool quiet = false;
    if (int(abs(alpha) + 0.5) & 16384) {
        const int2 ts = (hs + 7) / 8;
        quiet = true;
        [unroll] for (int k = 0; k < 4; ++k) {
            const int2 tl = int2(gid.xy) * 2 + int2(k & 1, k >> 1);
            if (all(tl < ts) && tt_span_t.Load(int3(tl, 0)) >= 0.5) quiet = false;
        }
    }
    for (uint i = quiet ? uint(kTfSide * kTfSide) : gi; i < uint(kTfSide * kTfSide); i += 256u) {
        const int2 q = o + int2(i % uint(kTfSide), i / uint(kTfSide));
        const float4 d = all(q >= 0) && all(q < hs) ? tt_half_t.Load(int3(q, 0)) : float4(0, 0, 0, 0);
        tf_a[i] = d.xy;
        tf_z[i] = d.z;
        tf_t[i] = all(q >= 0) && all(q < hs) ? tt_tb_t.Load(int3(q, 0)) : float2(0, 0);
    }
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (int it = 0; it < 5; ++it) {
        // (2, then 1: from the constants, alpha = 2, not literals - folded at compile time, the limits came out rounded unlike
        // cs_tether_step's and the result differed)
        const int step = (max(1, int(abs(alpha) + 0.5)) & 16383) >> (it == 0 ? 0 : 1);
        // (only what a later pass still reads: the tile less 2 at the first pass, then 1 more each - their neighbours were all
        // worked out by the pass before)
        const int lo = it == 0 ? 2 : 2 + it, side = kTfSide - 2 * lo;
        for (uint i = quiet ? uint(side * side) : gi; i < uint(side * side); i += 256u) {
            const int2 l = lo + int2(i % uint(side), i / uint(side));
            const int2 p = o + l;
            const uint c = uint(l.x + l.y * kTfSide);
            const float3 dp = float3((it & 1) ? tf_b[c] : tf_a[c], tf_z[c]);
            float2 corr = 0;
            float count = 0;
            float det = 0;
            [branch] if (((uint(floor((wh2.y + 0.5) / 8.0)) >> 8) & 15u) != 0) det = tt_half_t.Load(int3(clamp(p, int2(0, 0), hs - 1), 0)).w;
            tp_lim = tether_limit_at(p, (int(abs(alpha) + 0.5) & 16384) != 0, det);
            [unroll] for (int k = 0; k < 8; ++k) {
                const int2 q = p + kRetDirs[k] * step;
                if (any(q < 0) || any(q >= hs)) continue;
                const int2 lq = l + kRetDirs[k] * step;
                const uint j = uint(lq.x + lq.y * kTfSide);
                // (one surface - see tether_pull: through the block between at step 2; at step 1 that is the block itself)
                const int2 lm = l + kRetDirs[k] * (step >> 1);
                const float zm = tf_z[uint(lm.x + lm.y * kTfSide)], lim_z = 6.0 * length(float2(kRetDirs[k]));
                const bool same = abs(dp.z - zm) <= lim_z && abs(zm - tf_z[j]) <= lim_z;
                if (tether_pull(dp, float3((it & 1) ? tf_b[j] : tf_a[j], tf_z[j]), tf_t[c], tf_t[j], same, k, step, corr)) count += 1.0;
            }
            const float2 r = dp.xy + (count > 0 ? corr / count : float2(0, 0));
            if (it & 1) tf_a[c] = r; else tf_b[c] = r;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    const int2 p = int2(gid.xy) * kTfOut + int2(gt.xy);
    if (any(p >= hs)) return;
    const uint c = uint(int(gt.x) + kTfHalo + (int(gt.y) + kTfHalo) * kTfSide);  // (five passes: a > b > a > b > a > b)
    if (quiet) {
        const float4 d = tt_half_t.Load(int3(p, 0));
        tt_half_u[p] = float4(d.xy - tt_tb_t.Load(int3(p, 0)), d.z, 0);
        return;
    }
    tt_half_u[p] = float4(tf_b[c] - tt_tb_t.Load(int3(p, 0)), tf_z[c], 0);  // (the last pass's correction - see cs_tether_step)
}
// Each rendered pixel: its own displacement plus the correction of the four blocks around it, bilinear, each weighted by how
// close its nearness is to the pixel's (halved every 2 steps, ~4%): a gun's edge pixel takes the gun's blocks' correction -
// none - and the scenery's edge pixel the scenery's.
// A rendered pixel on none of the four blocks' surfaces - more than 6 nearness steps from all four picks, ~fading out by 12:
// a sliver of the farther surface between a near object's blocks (each block stands for its nearest pixel), or an outline's
// anti-aliased depth between the two - has no block solved for it: its own displacement plus a correction made for another
// surface was nothing the solve held, up to 47 px off its neighbours, and the near object's edge pixels were found scattered
// round it - specks off AC6's machine while turning, 4x4 blocks at 1080p (none with every rendered pixel its own block). It
// takes the blocks' solved displacement instead, the nearest in nearness first: it goes with the surface beside it, held as
// the solve holds that one. (Weights against the nearest block's: far from all four, they no longer all underflow to 0.)
float2 tether_field_with(uint2 id, float2 target, bool held);
float2 tether_field_at(uint2 id) {
    bool held;
    const float2 target = tether_target(id, held);
    return tether_field_with(id, target, held);
}
float2 tether_field_with(uint2 id, float2 target, bool held) {
    const int2 hs = int2(tether_blocks());
    const float np = ow_near_at(int2(id));
    const float2 hp = (float2(id) + 0.5) / float(tether_b()) - 0.5;
    const int2 b0 = int2(floor(hp));
    const float2 f = hp - float2(b0);
    float4 h[4];
    int2 bb[4];
    float dmin = 1e9;
    [unroll] for (int k = 0; k < 4; ++k) {
        bb[k] = clamp(b0 + int2(k & 1, k >> 1), int2(0, 0), hs - 1);
        h[k] = tt_half_t.Load(int3(bb[k], 0));
        dmin = min(dmin, abs(h[k].z - np));
    }
    float2 c = 0, solved = 0;
    float wsum = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 o = int2(k & 1, k >> 1);
        const float wb = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
        const float w = max(wb, 1e-4) * exp2(-(abs(h[k].z - np) - dmin) / 2.0);
        c += w * h[k].xy;  // (the block's correction - see cs_tether_step's last pass)
        solved += w * (h[k].xy + tt_tb_t.Load(int3(bb[k], 0)));  // (and its displacement as solved: correction + asked)
        wsum += w;
    }
    float2 d = lerp(solved / wsum, target + c / wsum, saturate(exp2(-dmin / 2.0) * 8.0));
    if ((flags & 65536) && wproj.w < 0) d += ow_between_px(int2(id));  // (the movers between game frames: no part of the blocks' solve)
    return held ? float2(0, 0) : d;  // (a generated image's weapon: see tether_gen_held)
}
// (only where no claims are made - the forward splat off: the claims pass works it out otherwise)
[numthreads(8, 8, 1)] void cs_tether_final(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= rect.zw)) return;
    tt_out_u[id.xy] = tether_field_at(id.xy);
}
// Is the rendered frame's spot s on the surface of nearness nk: any of the four rendered pixels around it within 6
// steps (~14%). (One rendered pixel spans several output pixels: tested on the nearest alone, a near object's outline
// came out in steps of whole rendered pixels; this way its anti-aliased edge goes with it, as the frame shows it.)
bool ow_on_surface(float2 s, float nk) {
    const float2 p = clamp(s * float2(rect.zw) - 0.5, 0, float2(rect.zw) - 1.001);
    const int2 i = int2(rect.xy) + int2(floor(p));
    // (the four texels in one gather - their raw values, the texel corner between them: the same four the loads read)
    uint dw, dh;
    ow_depth_t.GetDimensions(dw, dh);
    const float4 g = ow_depth_t.GatherRed(ow_linear, (float2(i) + 1.0) / float2(dw, dh));
    const float4 x = (flags & 16) ? g : 1.0 - g;
    const float4 n = 1.0 + saturate((log2(max(x, 1e-12)) + 30.0) / 32.0) * 1022.0;  // (ow_near, each)
    return any(abs(n - nk) <= 6.0);
}
// A claim: its claimant's rendered pixel (the cell it claimed + the offset in the key).
int2 ow_claimant(int2 cell, uint key) { return cell + int2(int((key >> 11) & 2047u) - 1024, int(key & 2047u) - 1024); }
// From a claimant, the steps of the search over its own surface: true if they end on uv (< 0.5 px), still on that surface.
// (the steps at the claimant's own depth: the claimant is within a rendered pixel of uv, so its surface is as good as
// flat there - and steady where the depth changes every rendered pixel: with the depth under each step, hair and foliage
// against what is behind them made the steps jump between the two, and the claim was dropped - the hair came out
// speckled with the scenery behind it)
// (...and the claimant's own share of the warp's motion, flag 128 - where it follows by depth, a grass blade and the
// ground behind it each their own: read at every step, the steps jumped between the two and most of the grass was left to
// the full warp)
bool ow_refine(float2 uv, int2 p, float nk, out float2 s) {
    s = (float2(p) + 0.5) / float2(rect.zw);
    const float dp = ow_depth(s);
    // (the shares and the own motion only for the old method's steps: the continuous warp lands by its field - ow_lands)
    const bool by_share = (flags & 128) && !ow_tether();
    const float4 m = by_share ? ow_mask_at(s) : float4(0, 1, 1, 0);
    const float fo = by_share ? saturate(1.0 - m.x / 0.9) : 1.0, fr = by_share ? m.y : 1.0, fm = by_share ? m.z : 1.0;
    // (and its own motion, as its share: read once - and the weapon's between game frames, as ow_lands has it: without it the
    // claims landed the gun where it was a part of a frame before and the steps here, not knowing it, never reached them back)
    const float2 own = ow_tether() ? float2(0, 0) : ((flags & 128) ? ow_own(s) : float2(0, 0)) + ow_gun_carried(s);
    [loop] for (int it = 0; it < 6; ++it) {
        const float3 f = ow_forward_at(s, dp);
        if (f.z <= 1e-6) return false;
        const float2 miss = uv - (ow_tether() ? ow_lands(s, f) : ow_lands_by(s, f, fo, fr, fm) + own);
        s += miss;
        if (all(abs(miss * float2(out_size)) < 0.25)) break;
    }
    const float3 f = ow_forward_at(s, dp);
    // (checked with the motion of the pixel it ended on: read where the steps began only, a step onto the suppressor from the
    // wall beside it kept the wall's - none - and the suppressor landed twice, with its own motion and without - seq_23 162,
    // every pixel carrying its rest since set_motion_reference)
    const float2 own_end = ow_tether() ? float2(0, 0) : ((flags & 128) ? ow_own(s) : float2(0, 0)) + ow_gun_carried(s);
    const float2 lands_end = ow_tether() ? ow_lands(s, f) : ow_lands_by(s, f, fo, fr, fm) + own_end;
    return f.z > 1e-6 && all(abs((uv - lands_end) * float2(out_size)) < 0.5) && ow_on_surface(s, nk);
}
// Uncovered at uv: the farthest claimant's surface (the scenery behind), carried on to uv at its own depth - as far as the
// rendered frame still shows that surface on the way there; beyond, the nearer thing in front hides it: stopped at its
// edge (stretched scenery, not a copy of what is in front, nor blocks of one pixel).
// (with background memory, flag 64: where a nearer thing hides that surface in the rendered frame, the memory may have
// seen it before - ow_hidden is set, and ow_scene shows the memory's)
static bool ow_hidden = false;
static float4 ow_hidden_c = 0;
// (flag 32768, debug: the way each output pixel was found, written instead of its colour - r the path, g 1. 1 the nearest
// claim, 2 a farther claim, 3 uncovered: the scenery behind stretched (ow_behind), 4 uncovered: the memory, 5 uncovered
// next to held pixels: the search's way, 6 no claims around: past the frame or held pixels (the search), 7 the ring: a
// claim reaching it, 8 the ring: the scenery behind, 9 no claims and no ring: the search, 10 stepped past held pixels,
// 11 the memory past held pixels, 12 the frame's edge, 13 none (behind the camera), 14 a held pixel)
static uint ow_path = 0;
// (flag 32768 too: what the fill's rules decided at this pixel, a bit each - written as the path map's green, / 16:
// ow_ring: 1 scenery clearly farther than the nearest claim found, 4 the gap taken as inside the near surface, 8 a way the
// move goes along (parallax), 16 a way met nothing within 64 px, 32 a way met the scenery first, 64 the object at uv in
// the mask)
static uint ow_why = 0;
// (flag 2097152: an uncovered spot from the background memory first - the scenery remembered at the spot of the source
// frame that lands at uv as scenery, found at the remembered depth. The street a hand covered for a few game frames while
// the camera turned: remembered, but asked only on some of the fill's ways - the rest stretched the edge or copied
// scenery from beside the hand, a seam along its outline)
// (near_n: the nearness of what is in front of the gap - the nearest claim around it: what the memory gives must be clearly
// farther, more than 6 steps - the scenery behind it, not a remembered copy of that thing. RE Requiem's Leon lagging a
// turn's start: his parts briefly not carried, the memory took them in as scenery, and the band his move uncovered was
// filled with his own dark edge - a line along his head and fist (seq_1 frame 290, character false edges 0.0109 against
// 0.0074 with no memory fill). 1e9: no such test. Flag 134217728: as before, none)
// (force: also without flag 2097152 - see ow_finish's landing on the HUD)
// (far_n - ow_dev 4096, set_beside_moved 4, development: the nearness of the farthest surface the frame shows around the gap.
// What the memory gives must not be clearly farther - more than 6 steps - than even that: everything around would hide it.
// The memory is a picture, not the world: grass it saw beside the beacon before the camera circled on lay behind the
// beacon by now, and the strip a turn uncovered beside the character showed it there - grass and a glow where the beacon
// went on, Enshrouded capture 27. There: the surface around, continued)
// (ow_dev 16384: the front layer first - taken where its surface lies clearly behind what covers the gap, cover_n: the
// nearest claim around - near_n - or for a wider gap the nearest surface the ring met around it (ow_ring). That is what
// would be seen there: the nearest scenery behind the cover. Otherwise the back layer, as before - the front's surface
// the cover itself, or something in front of it)
bool ow_mem_front(float2 uv, float cover_n) {
    // (ow_dev 32768 - set_mem_last: the layer is the frame before, seen a moment ago: wanted with no cover around too)
    if (!(ow_dev() & 16384u) || (cover_n > 1e8 && !(ow_dev() & 32768u))) return false;
    uint zw, zh;
    ow_memfz_t.GetDimensions(zw, zh);
    float2 s = uv;
    float d = (flags & 16) ? 0.0 : 1.0;
    [loop] for (int it = 0; it < 5; ++it) {
        const float3 f = ow_forward_at(s, d);
        if (f.z <= 1e-6) return false;
        s += uv - ow_lands_by(s, f, 1.0, 1.0, 1.0);
        const float2 mu = (s + kMemMargin) / (1.0 + 2.0 * kMemMargin);
        if (any(mu < 0) || any(mu > 1)) return false;
        d = ow_memfz_t.Load(int3(min(uint2(mu * float2(zw, zh)), uint2(zw, zh) - 1), 0)).x;
    }
    const float3 f = ow_forward_at(s, d);
    if (f.z <= 1e-6 || any(abs((ow_lands_by(s, f, 1.0, 1.0, 1.0) - uv) * float2(out_size)) > 1.5)) return false;
    // (set_mem_last: the frame before saw the spot itself - the same surface as around it, on a flat wall, or behind; only not in front)
    if (ow_near(d) > cover_n + ((ow_dev() & 32768u) ? 6.0 : -6.0)) return false;
    // (read where its content lies, as ow_mem_at: with the memory's own positions - set_mem_pos - read at the pixel's centre
    // it took a neighbour's colour at every offset pixel, dark specks in the fill - Enshrouded seq_1, synthetic strafe)
    float2 mu = (s + kMemMargin) / (1.0 + 2.0 * kMemMargin);
    mu -= mem_off(ow_memfz_t.Load(int3(min(uint2(mu * float2(zw, zh)), uint2(zw, zh) - 1), 0)).y) / float2(zw, zh);
    const float4 ages = ow_memf_t.GatherAlpha(ow_linear, mu);
    float4 c;
    if (max(max(ages.x, ages.y), max(ages.z, ages.w)) < kMemForget) c = float4(ow_memf_t.SampleLevel(ow_linear, mu, 0).rgb, 1);
    else {
        uint mw, mh;
        ow_memf_t.GetDimensions(mw, mh);
        const float4 v = ow_memf_t.Load(int3(min(uint2(mu * float2(mw, mh)), uint2(mw, mh) - 1), 0));
        if (v.a >= kMemForget) return false;
        c = float4(v.rgb, 1);
    }
    ow_hidden = true;
    ow_hidden_c = c;
    return true;
}
bool ow_mem_fill(float2 uv, float near_n, bool force = false, float far_n = -1e9, float cover_n = 1e9, float far_band = -1e9) {
    if (!(flags & 64) || (!(flags & 2097152) && !force)) return false;
    if (ow_mem_front(uv, min(near_n, cover_n))) return true;
    uint zw, zh;
    ow_memz_t.GetDimensions(zw, zh);
    float2 s = uv;
    float d = (flags & 16) ? 0.0 : 1.0;
    [loop] for (int it = 0; it < 5; ++it) {
        const float3 f = ow_forward_at(s, d);
        if (f.z <= 1e-6) return false;
        s += uv - ow_lands_by(s, f, 1.0, 1.0, 1.0);
        const float2 mu = (s + kMemMargin) / (1.0 + 2.0 * kMemMargin);
        if (any(mu < 0) || any(mu > 1)) return false;
        d = ow_memz_t.Load(int3(min(uint2(mu * float2(zw, zh)), uint2(zw, zh) - 1), 0)).x;
    }
    const float3 f = ow_forward_at(s, d);
    if (f.z <= 1e-6 || any(abs((ow_lands_by(s, f, 1.0, 1.0, 1.0) - uv) * float2(out_size)) > 1.5)) return false;
    if (!(flags & 134217728u) && ow_near(d) > near_n - 6.0) return false;
    if ((ow_dev() & 4096u) && ow_near(d) < far_n - 6.0) return false;
    // (far_band - the no-stretch test's gap, see ow_scene_from: nothing farther than the dragged far surface either - remembered sky
    // came in as a block where the wall beside it was uncovered, test game orbit 2026-11-28)
    if (far_band > -1e8 && ow_near(d) < far_band - 6.0) return false;
    float4 c;
    if (!ow_from_memory(s, c)) return false;
    ow_hidden = true;
    ow_hidden_c = c;
    return true;
}
bool ow_behind_same(float2 s, float far_near, bool rest, float2 own0) {
    if (abs(ow_near(ow_depth(s)) - far_near) > 6.0) return false;
    if (!rest) return true;
    const float2 own = ((flags & 128) ? ow_own(s) : float2(0, 0)) + ow_gun_carried(s);
    return all(abs((own - own0) * float2(out_size)) < 1.0);
}
float2 ow_behind(float2 uv, int2 p, float far_near) {
    const float2 s0 = (float2(p) + 0.5) / float2(rect.zw);
    const float far_d = ow_depth(s0);
    float2 s = s0;
    // (ow_dev 4: the steps at the far surface's own share, read once at its claimant - as ow_refine. Read at every step, a
    // step that went under the held character took its share - none - and stopped following the scenery: the memory was
    // asked at the character's own spot, not where the scenery behind it came from, and the strip a turn uncovers beside
    // an orbited character showed a dark copy of her outline, moving with the scenery - Enshrouded capture 9, the wall
    // beside her following 0.3-0.5 of the turn)
    const bool own_share = (ow_dev() & 4u) != 0 && (flags & 128);
    const float4 m0 = own_share ? ow_mask_at(s0) : float4(0, 1, 1, 0);
    // (ow_dev 65536 - set_motion_reference: the far surface's own motion too, read once at its claimant - and what moves
    // otherwise is not it. Every pixel carrying its own, the steps went under the suppressor, took its motion and its spot
    // passed for the wall's: the gap it left showed a second suppressor - seq_23 162)
    const bool rest = (uint(threshold + 0.5) & 65536u) != 0;
    const float2 own0 = rest ? ((flags & 128) ? ow_own(s0) : float2(0, 0)) + ow_gun_carried(s0) : float2(0, 0);
    [loop] for (int it = 0; it < 4; ++it) {
        const float3 f = ow_forward_at(s, far_d);
        if (f.z <= 1e-6) break;
        if (rest) s += uv - ((flags & 128) ? ow_lands_by(s, f, saturate(1.0 - ow_mask_at(s).x / 0.9), ow_mask_at(s).y, ow_mask_at(s).z) : f.xy) - own0;
        else s += uv - (own_share ? ow_lands_by(s, f, saturate(1.0 - m0.x / 0.9), m0.y, m0.z) : ow_lands(s, f));
    }
    if (all(s >= 0) && all(s <= 1) && !ow_behind_same(s, far_near, rest, own0)) {
        if (flags & 64) ow_hidden = ow_from_memory_behind(s, far_near, ow_hidden_c);
        float lo = 0, hi = 1;
        [unroll] for (int b = 0; b < 5; ++b) {
            const float m = 0.5 * (lo + hi);
            if (ow_behind_same(lerp(s0, s, m), far_near, rest, own0)) lo = m; else hi = m;
        }
        // (flag 1048576: mirrored at the far surface's edge - as far before the edge as uv's own spot lies past it, if
        // that is still the far surface: its texture carried on into the gap, meeting the edge with no seam. The edge's
        // last pixel repeated instead drew a streak, and a line where it met the warped scenery - Cyberpunk's hand)
        const float2 e = lerp(s0, s, lo);
        const float2 m = e - (s - e);
        if ((flags & 1048576) && all(m >= 0) && all(m <= 1) && ow_behind_same(m, far_near, rest, own0)) return m;
        s = e;
    }
    return s;
}
// The claims around uv (3x3 cells), nearest first: the first claimant whose surface reaches uv (ow_refine) is what is
// shown there - the nearest surface that reaches it. None: uncovered here (hole: ow_behind from the farthest), or no
// claims around at all (false).
static bool ow_first = false;  // (ow_claimed: the nearest claim around was the one taken)
static float ow_src_near = 0;  // (ow_claimed: the nearness of the claim the warp took)
static float ow_hole_near = 1e9;  // (ow_claimed, a hole: the nearest claim around's nearness - see ow_mem_fill)
// Where the claims for uv are: with claims made for an earlier refresh of the same game frame (wh2.y, see own_warp's
// claims_reuse_), where uv's spot was for that refresh's camera - between two refreshes the camera mostly turns, which
// moves every point alike (a homography, at any depth); the steps then find the spot for this refresh's camera as ever.
float2 ow_claims_uv(float2 uv) {
    if (ow_claims_kind() < 0.5) return uv;
    const float3 p = float3(uv.x * 2 - 1, 1 - uv.y * 2, 1);
    const float3 q = float3(dot(p, float3(wh0.x, wh0.w, wh1.z)), dot(p, float3(wh0.y, wh1.x, wh1.w)), dot(p, float3(wh0.z, wh1.y, wh2.x)));
    if (q.z <= 1e-6) return uv;
    const float2 n = q.xy / q.z;
    // (...by its own share of the turn, as the warp moves it: what the camera carries - a gun, a held character - not at
    // all, an orbited character's surroundings part of the way. Mapped by the camera's turn alone, their claimants were
    // missed: the synthetic aim's gun error +10..18%, the orbits' character +12..42%. The share read at uv - where the
    // spot is now, as the warp's own reads at the output)
    const float f = (flags & 128) ? ow_follow(uv) : 1.0;
    const float2 turned = lerp(uv, float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5), f);
    if (ow_claims_kind() < 1.5) return turned;
    // (wh2.y 2 - by depth: the camera moving too, Armored Core VI's orbit around the mech, a near thing shifts against a far
    // one between two refreshes - the turn's map put it up to ~20 rendered px off its claims. The claim found by the turn
    // tells which rendered pixel claimed there and the cell it landed in for that refresh's camera; where it lands for this
    // one - its own depth, its own share, as the warp moves it - shifts uv's claims by the same, exact for that surface)
    const int2 cell = clamp(int2(turned * float2(rect.zw)), int2(0, 0), int2(rect.zw) - 1);
    const uint key = ow_claims_t.Load(int3(cell, 0));
    if (!key) return turned;
    const float2 s = (float2(ow_claimant(cell, key)) + 0.5) / float2(rect.zw);
    const float3 fw = ow_forward(s);
    if (fw.z <= 1e-6) return turned;
    return uv - (ow_lands(s, fw) - (float2(cell) + 0.5) / float2(rect.zw));
}
static bool ow_tether_found = false;  // (ow_claimed, a hole in the continuous warp: the search over the field found it)
bool ow_claimed(float2 uv, out float2 src, out bool hole) {
    src = uv;
    hole = false;
    ow_first = false;
    const int2 c0 = int2(ow_claims_uv(uv) * float2(rect.zw));
    uint keys[9];
    uint far_key = 0xFFFFFFFFu;
    int2 far_cell = c0;
    [unroll] for (int k = 0; k < 9; ++k) {
        const int2 cell = clamp(c0 + int2(k % 3 - 1, k / 3 - 1), int2(0, 0), int2(rect.zw) - 1);
        keys[k] = ow_claims_t.Load(int3(cell, 0));
        if (keys[k] && (keys[k] >> 22) < (far_key >> 22)) { far_key = keys[k]; far_cell = cell; }
    }
    if (far_key == 0xFFFFFFFFu) return false;
    uint near0 = 0;
    [unroll] for (int k0 = 0; k0 < 9; ++k0) near0 = max(near0, keys[k0]);
    ow_hole_near = float(near0 >> 22);
    float2 first_s = uv;  // (the nearest claimant's own steps' end, reaching uv or not)
    [loop] for (int attempt = 0; attempt < 3; ++attempt) {
        uint best = 0;
        int bi = 0;
        [unroll] for (int k = 0; k < 9; ++k) if (keys[k] > best) { best = keys[k]; bi = k; }
        if (best == 0) break;
        const int2 pb = ow_claimant(clamp(c0 + int2(bi % 3 - 1, bi / 3 - 1), int2(0, 0), int2(rect.zw) - 1), best);
        // (the same claimant may hold several cells around: tried once)
        [unroll] for (int k = 0; k < 9; ++k)
            if (keys[k] && all(ow_claimant(clamp(c0 + int2(k % 3 - 1, k / 3 - 1), int2(0, 0), int2(rect.zw) - 1), keys[k]) == pb)) keys[k] = 0;
        float2 s;
        if (ow_refine(uv, pb, float(best >> 22), s) && !((ow_dev() & 3u) >= 2 && ow_rim(s, float(best >> 22)))) { src = s; ow_first = attempt == 0; ow_path = attempt == 0 ? 1 : 2; ow_src_near = float(best >> 22); return true; }
        if (attempt == 0) first_s = s;
    }
    // (none reaches it, and even the farthest around is a character carried on along its own motion - flag 65536: a crack
    // inside the moving body, not what it uncovers: the nearest claimant's surface, stretched. Taken from behind, the
    // farthest - in hair, the strands and scalp beneath - drew dark lines through it that flickered from refresh to refresh)
    if ((flags & 65536) && ow_moves_on((float2(ow_claimant(far_cell, far_key)) + 0.5) / float2(rect.zw))) { src = first_s; ow_path = 2; return true; }
    ow_src_near = float(far_key >> 22);
    hole = true;
    // (the continuous warp: a spot no claim reaches lies inside a stretch - the field is continuous there, so the search's own steps
    // over it land on the stretched scenery; the scenery behind - ow_behind, which ow_find threw away then - only if they find nothing)
    ow_tether_found = false;
    if (ow_tether()) { float2 b; if (ow_search(uv, b)) { src = b; ow_tether_found = true; return true; } }
    src = ow_behind(uv, ow_claimant(far_cell, far_key), float(far_key >> 22));
    ow_path = ow_hidden ? 4 : 3;
    return true;
}
// No claims in the 3x3 around uv: an uncovered area wider than that (a near object moved off it), or a surface stretched
// that much. Looked for along the way near things move against far ones here (the camera's moving: what the depth at uv
// does against infinity), first behind - where the scenery the gap uncovers continues - then ahead, then all 8
// directions (no such way: a turn alone): the same way for every pixel of the gap, so they agree (picked per pixel
// among 8 directions, neighbours took different scenery: a criss-cross).
// A gap beside something nearer - claims around it more than 6 nearness steps (~14%) nearer than farther ones: what the
// near thing's move uncovered - is the farther surface continued into it (ow_behind from the farthest such claim).
// Stretched, the nearest surface drew the hand's outline into the band its move uncovered (Cyberpunk captures 2-3 of
// 2026-10-20, the ring's yellow along the hand's edge). Told by depth alone: the hand's edge pixels claiming there are not
// marked as carried in the mask (a rule by the mask's 0.65 fired in the synthetic scenes only - traced in the path map's
// green). The near surface stretched instead where the gap is inside it - its claims met first every way (along the move,
// or all 4 axes in a pure turn) within 64 rendered px - or where the frame has the near thing at uv itself (the depth
// there is the near surface's: its own outline, a gap at its edge). Otherwise as before: the nearest claimant's surface if
// it reaches uv (stretched), else the scenery behind from the farthest.
static float ow_ring_far = -1e9;  // (the farthest claim the ring met first - see ow_mem_fill's far_n)
static float ow_ring_near = 1e9;  // (...and the nearest - see ow_mem_front's cover_n)
bool ow_ring(float2 uv, out float2 src) {
    src = uv;
    ow_ring_far = -1e9;
    ow_ring_near = 1e9;
    const int2 c0 = int2(ow_claims_uv(uv) * float2(rect.zw));
    static const int kRadii[13] = {2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128};
    // (flag 4194304: out to 128 rendered pixels - a band a fast turn uncovers beside a held hand is wider than 32: with no
    // claim found it fell back on the search, which copied scenery from beside the hand into it)
    const int radii = (flags & 4194304) ? 13 : 9;
    uint near_key = 0, far_key = 0xFFFFFFFFu, scene_key = 0xFFFFFFFFu;
    int2 near_cell = c0, far_cell = c0, scene_cell = c0;
    bool settled = false;  // (the ring where claims were first met is done: near and far as before - only the scenery's goes on)
    const float3 fn = ow_forward(uv), ff = ow_forward_at(uv, (flags & 16) ? 0.0 : 1.0);
    float2 way = (ow_lands(uv, fn) - ow_lands(uv, ff)) * float2(rect.zw);
    const bool along = fn.z > 1e-6 && ff.z > 1e-6 && dot(way, way) > 0.25;
    way = along ? normalize(way) : float2(1, 0);
    [loop] for (int way_try = 0; way_try < 3 && (near_key == 0 || scene_key == 0xFFFFFFFFu); ++way_try) {
        if (way_try < 2 && !along) continue;
        [loop] for (int r = 0; r < radii && (near_key == 0 || scene_key == 0xFFFFFFFFu); ++r) {
            settled = near_key != 0;
            [loop] for (int d = 0; d < (way_try < 2 ? 1 : 8); ++d) {
                const float2 dir = way_try == 0 ? -way : way_try == 1 ? way
                                 : float2(d == 0 || d == 1 || d == 7 ? 1 : d == 3 || d == 4 || d == 5 ? -1 : 0,
                                          d == 1 || d == 2 || d == 3 ? 1 : d == 5 || d == 6 || d == 7 ? -1 : 0);
                const int2 cell = c0 + int2(round(dir * float(kRadii[r])));
                if (any(cell < 0) || any(cell >= int2(rect.zw))) continue;
                const uint key = ow_claims_t.Load(int3(cell, 0));
                if (!key) continue;
                if (!settled && key > near_key) { near_key = key; near_cell = cell; }
                if (!settled && (key >> 22) < (far_key >> 22)) { far_key = key; far_cell = cell; }
                // (the scenery: a claim clearly farther than the nearest - once the nearest is known)
                if (near_key != 0 && float(near_key >> 22) - float(key >> 22) > 6.0 && (key >> 22) < (scene_key >> 22)) { scene_key = key; scene_cell = cell; }
            }
        }
    }
    if (near_key == 0) return false;
    ow_ring_far = float(far_key >> 22);
    ow_ring_near = float(near_key >> 22);
    const float near_n = float(near_key >> 22);
    // (a gap inside the near surface: its claims - within 6 steps of the nearest - met first every way within 64 px)
    bool inside = scene_key != 0xFFFFFFFFu;
    uint why_sides = 0;  // (16: a way met nothing within 64 px, 32: a way met the scenery first)
    const int sides = along ? 2 : 4;
    [unroll] for (int side = 0; side < 4 && inside; ++side) {
        if (side >= sides) break;
        const float2 dir = along ? (side ? way : -way) : float2(side == 0 ? 1 : side == 1 ? -1 : 0, side == 2 ? 1 : side == 3 ? -1 : 0);
        bool met = false;
        [loop] for (int r2 = 1; r2 <= 64 && !met; r2 += (r2 < 8 ? 1 : 4)) {
            const int2 cell = c0 + int2(round(dir * float(r2)));
            if (any(cell < 0) || any(cell >= int2(rect.zw))) break;
            const uint key = ow_claims_t.Load(int3(cell, 0));
            if (!key) continue;
            met = true;
            inside = near_n - float(key >> 22) <= 6.0;
            if (!inside) why_sides |= 32u;
        }
        if (!met) why_sides |= 16u;
        inside = inside && met;
    }
    // (the frame has the near thing at uv itself: its depth there the near surface's)
    const bool object_here = abs(ow_near(ow_depth(uv)) - near_n) <= 6.0;
    // (flag 32768: the decisions in the path map's green - see ow_why)
    ow_why = (scene_key != 0xFFFFFFFFu ? 1u : 0u) | (inside ? 4u : 0u) | (along ? 8u : 0u) | why_sides | (object_here ? 64u : 0u);
    if (scene_key != 0xFFFFFFFFu && !inside && !object_here && !(flags & 67108864u)) {  // (dev 67108864, set_ring_old: as before 2026-10-20)
        src = ow_behind(uv, ow_claimant(scene_cell, scene_key), float(scene_key >> 22));
        ow_path = ow_hidden ? 4 : 8;
        return true;
    }
    float2 s;
    if (ow_refine(uv, ow_claimant(near_cell, near_key), near_n, s) && !ow_rim(s, near_n)) { src = s; ow_path = 7; return true; }
    ow_src_near = float(far_key >> 22);
    src = ow_behind(uv, ow_claimant(far_cell, far_key), float(far_key >> 22));
    ow_path = ow_hidden ? 4 : 8;
    return true;
}
// The rendered pixel shown at uv; false: none (behind the displayed camera). ow_plain: found as the nearest claim around,
// nothing else involved (the 2x2 blocks' shortcut, see cs_own_warp, builds on those only).
static bool ow_plain = false;
// (ow_dev 2048 - set_beside_moved 3, development: whether uv, not held itself, lies in a rendered pixel that is - held is
// decided per output pixel, from the share interpolated between rendered pixels, so the last output pixels of a held one
// beside another held one - the outline - are not; it claims nothing and its neighbour neither: unclaimed, they were filled
// from the memory - a dark line one output pixel wide in steps of rendered pixels round the head, standing still,
// Enshrouded capture 22. There: the frame's own pixel, as the held part beside it)
bool ow_in_held_pixel(float2 uv) {
    if (!(ow_dev() & 2048u) || !(flags & 2)) return false;
    // (all four rendered pixels around held - the spot between two held ones, the outline beside the character's inside; one
    // of them not held - a part that moves with its share - its claim there goes with it: pinned instead, the synthetic aim's
    // gun flickered at its edge, +12-21%)
    const float2 q = clamp(uv * float2(rect.zw) - 0.5, 0, float2(rect.zw) - 1.001);
    [unroll] for (int k = 0; k < 4; ++k) {
        const uint2 r = uint2(floor(q)) + uint2(k & 1, k >> 1);
        const int3 c = int3(min(uint2((float2(r) + 0.5) / float2(rect.zw) * float2(out_size)), out_size - 1), 0);
        if (!ow_held(c) || ow_mask_t.Load(c).x > 0.97) return false;  // (a character or weapon - not the HUD, kept to its own pixels)
    }
    return true;
}
bool ow_find(float2 uv, out float2 src) {
    ow_plain = false;
    if (flags & 4096) {
        // (always, not only where nothing claims it: only then, it switched between the frame's pixel and a claim's from one
        // refresh to the next - the synthetic aim's gun flickered at its edge, +12-21%)
        if (ow_in_held_pixel(uv)) { src = uv; ow_hidden = false; ow_path = 15; return true; }
        bool hole;
        if (ow_claimed(uv, src, hole)) {
            if (!hole) { ow_plain = ow_first; return true; }
            // (the continuous warp: a spot no claim reaches lies inside a stretch - the field is continuous there, so the
            // search's own steps over it land on the stretched scenery; nothing from the memory or another surface)
            if (ow_tether_found) { ow_hidden = false; ow_path = 3; return true; }  // (see ow_claimed)
            if (!ow_hidden && ow_mem_fill(uv, ow_hole_near, false, ow_src_near)) { ow_path = 4; return true; }  // (ow_src_near: the farthest claim around)
            // Uncovered. Next to held pixels (the character/weapon, the HUD: they claim nothing) the search's own
            // way - background memory, or stepping past them - shows what is behind them; elsewhere the scenery behind.
            float2 b;
            if ((flags & 2) && ow_search(uv, b) && all(b >= 0) && all(b <= 1) &&
                ow_held(int3(min(uint2(b * float2(out_size)), out_size - 1), 0))) { src = b; ow_hidden = false; ow_path = 5; }
            return true;
        }
        // No claims around: past the frame's edge or behind held pixels the search's way (soft edge, background memory,
        // stepping past); otherwise uncovered wider than the 3x3 (ow_ring) - the search would end on what moved off it
        // and copy it there (a second, ghost copy beside a near character when strafing).
        if (!ow_search(uv, src)) { ow_path = 13; return false; }
        ow_path = 6;
        if (ow_tether() && all(src >= 0) && all(src <= 1) && !((flags & 2) && ow_held(int3(min(uint2(src * float2(out_size)), out_size - 1), 0)))) return true;
        // (landed on held pixels - the hand that covered the spot: the memory at the scenery's own spot first; asked at
        // the hand's instead - see ow_scene_from - it gave a thin line of other street along the hand's edge, Cyberpunk)
        // (HLSL evaluates both sides of &&: ow_mem_fill is asked here whatever the rest says, and what it finds stays in
        // ow_hidden - so past the frame's edge too the memory at the scenery's own spot is shown first. Kept as it is - the
        // text of this path unchanged keeps its output bit for bit - and done outright with the splat off: see below)
        if ((flags & 2) && all(src >= 0) && all(src <= 1) && ow_held(int3(min(uint2(src * float2(out_size)), out_size - 1), 0)) && ow_mem_fill(uv, ow_near(ow_depth(src)))) {
            ow_path = 4;
            return true;
        }
        if (any(src < 0) || any(src > 1) || ((flags & 2) && ow_held(int3(min(uint2(src * float2(out_size)), out_size - 1), 0)))) return true;
        ow_path = 9;
        // (the ring before the memory - its result kept aside - so it is one call: every call of it is inlined, and two made
        // the warp take minutes to compile, 2026-10-29. ow_dev 4096 / the front layer: the farthest and nearest surfaces
        // around the gap it meets, which the memory's must not lie behind / in front of)
        float2 r;
        const bool hidden0 = ow_hidden;
        const float4 hidden_c0 = ow_hidden_c;
        const bool ring_first = (ow_dev() & (4096u | 16384u)) != 0;  // (the memory-behind test or the front layer: the ring's surfaces)
        const bool ringed = ow_ring(uv, r);
        const uint ring_path = ow_path;
        const bool ring_hidden = ow_hidden;
        const float4 ring_c = ow_hidden_c;
        ow_hidden = hidden0; ow_hidden_c = hidden_c0;
        if (ow_mem_fill(uv, 1e9, false, ring_first && ringed ? ow_ring_far : -1e9, ring_first && ringed ? ow_ring_near : 1e9)) { ow_path = 4; return true; }
        if (ringed) src = r;
        if (ringed || !ring_first) { ow_path = ring_path; ow_hidden = ring_hidden; ow_hidden_c = ring_c; }
        else ow_path = 9;
        return true;
    }
    // The forward splat off - no claims made: every spot by the search, and where it ends past the frame's edge or on held
    // pixels the same rules as above where no claim is around - the memory at the scenery's own spot first. (It was the bare
    // search: the frame's edge filled otherwise than with the splat on, Metro seq_1 112, measured 2026-11-10. The splat
    // decides whether claims are looked up, nothing else)
    if (!ow_search(uv, src)) return false;
    const bool in_frame = all(src >= 0) && all(src <= 1);
    const bool on_held = (flags & 2) && ow_held(int3(min(uint2(src * float2(out_size)), out_size - 1), 0));
    if (in_frame && !on_held) return true;
    if (ow_mem_fill(uv, ow_near(ow_depth(src))) && in_frame) ow_path = 4;
    return true;
}
// (the no-stretch test: src within 2 rendered px of something clearly nearer - 6+ nearness steps - or of what is carried with the
// camera (the mask's 0.65..0.9) is that thing's outline: its anti-aliased edge pixels carry the far surface's depth, and moved with
// the far scenery they floated off it - the gun's dark edge in strips over the pillar beside it, a roof's edge in steps letting the
// sky through (test game aim / orbit, 2026-11-28). There the tether's placing is kept, as with the box off)
// (Feature test "no stretch": its picks, in groups_x's high bits on the final warp's dispatches only - Renderer::set_tether_fill,
// set_tether_outline; the solve's passes take the block size from the low bits, tether_b. Fill 0-6 - see ow_scene_from; the
// outline kept: 0 within 2 rendered px, 1 within 1, 2 none)
uint ow_fill_mode() { return (groups_x >> 16) & 15u; }
int ow_outline_r() { const uint o = (groups_x >> 20) & 3u; return o == 0 ? 2 : o == 1 || o == 3 ? 1 : 0; }
// (outline 3 - 1 rendered px, movers only, 2026-11-29: a nearer thing counts only if its own motion is more than a rendered px off
// src's - a carried gun, a character, a near wall in a strafe. The far ground at the horizon is far nearer than the sky but turns
// with it: counted, every dragged sky pixel along the horizon was its "outline", kept dragged and shown as specks below the
// line where a held gun's band reached it - test game seq_3, the gun just under the horizon)
bool ow_tether_outline(float2 src) {
    const int r = ow_outline_r();
    if (r == 0) return false;
    bool movers = ((groups_x >> 20) & 3u) == 3u;
    const int side = 2 * r + 1;
    const float fn = ow_near(ow_depth(src));
    const float2 rp = 1.0 / float2(rect.zw);
    float2 own = 0;
    [branch] if (movers) {
        const float3 f = ow_forward(src);
        if (f.z <= 1e-6) movers = false;  // (no motion of its own to compare: as outline 1)
        else own = ow_lands_raw(src, f) - src;
    }
    bool near = false;
    [loop] for (int k = 0; k < side * side; ++k) {
        const float2 q = saturate(src + float2(k % side - r, k / side - r) * rp);
        const float m = ow_mask_t.Load(int3(min(uint2(q * float2(out_size)), out_size - 1), 0)).x;
        if (m >= 0.65 && m < 0.9) { near = true; break; }
        [branch] if (ow_near(ow_depth(q)) > fn + 6.0) {
            if (!movers) { near = true; break; }
            const float3 fq = ow_forward(q);
            if (fq.z <= 1e-6 || any(abs((ow_lands_raw(q, fq) - q - own) * float2(rect.zw)) > 1.0)) { near = true; break; }
        }
    }
    return near;
}
// (fill 4 / 6, the steady fill - dev/PLAN_fill_visibility.md part 3: a gap pixel keeps the fill the refresh before showed for the
// same spot of the far scenery - t24 that refresh's output, its gap fills marked by alpha 2/3 (ow_store), t25 its camera rows 0-3 and
// row 4 x 1 when it warped the same game frame. The spot: uv moved by the far surface's own motion between the two refreshes)
Texture2D<float4> ow_fill_prev_t : register(t24);
StructuredBuffer<float4> ow_fill_mat_t : register(t25);
// (fill 5 / 6, push-pull - part 4: the frame's picture at half the output size with the near side of every depth step and what is
// carried weighed 0, averaged down a pyramid and filled back up - cs_pp_init / cs_pp_down / cs_pp_up, once a game frame)
Texture2D<float4> ow_push_t : register(t26);
static bool ow_gapmark = false;  // (this pixel is a gap's fill: marked for the next refresh's steady fill - ow_store)
// (fill 7: a fill's age in game frames - its alpha mark 2/3, 1/3, 0 for 0, 1, 2 frames carried over; t25 row 4 y: the refresh
// before showed another game frame. Older than 2: started again - nothing invented stays longer than three game frames. Three
// levels: what an output with two alpha bits keeps)
static uint ow_gapage = 0;
bool ow_steady(float2 src, float2 uv, out float4 c) {
    c = 0;
    if (ow_fill_mat_t[4].x < 0.5) return false;
    const float4 p = float4(src.x * 2 - 1, 1 - src.y * 2, ow_depth(src), 1);
    const float4 a = mul(p, clip_to_prev);
    const float4 b = mul(p, float4x4(ow_fill_mat_t[0], ow_fill_mat_t[1], ow_fill_mat_t[2], ow_fill_mat_t[3]));
    if (a.w <= 1e-6 || b.w <= 1e-6) return false;
    const float2 up = uv + (float2(b.x / b.w, -b.y / b.w) - float2(a.x / a.w, -a.y / a.w)) * 0.5;
    if (any(up < 0) || any(up >= 1)) return false;
    const float4 v = ow_fill_prev_t.Load(int3(min(uint2(up * float2(out_size)), out_size - 1), 0));
    uint age;
    if (v.a >= 0.55 && v.a <= 0.8) age = 0;
    else if (ow_fill_mode() == 7 && v.a >= 0.2 && v.a <= 0.45) age = 1;  // (the carried ages: fill 7's own marks)
    else if (ow_fill_mode() == 7 && v.a <= 0.1) age = 2;
    else return false;
    age += ow_fill_mat_t[4].y > 0.5 ? 1u : 0u;
    if (age > 2) return false;
    ow_gapage = age;
    c = float4(v.rgb, 1);
    return true;
}
float4 ow_push_at(float2 src, float2 uv) {  // (the far surface's spot that lands on uv - its depth kept - in the push-pull picture)
    const float d = ow_depth(src);
    float2 s = src;
    [unroll] for (int k = 0; k < 3; ++k) {
        const float3 f = ow_forward_at(s, d);
        if (f.z <= 1e-6) break;
        s = saturate(s + uv - f.xy);
    }
    return float4(ow_push_t.SampleLevel(ow_linear, s, 0).rgb, 1);
}
// What the warp shows at an output pixel that is not held (src: where its search landed).
float4 ow_scene_from(uint2 id, float2 uv, float2 src, bool valid);
float4 ow_scene(uint2 id, float2 uv, out float2 src, out bool valid) {
    ow_hidden = false;
    valid = ow_find(uv, src);
    return ow_scene_from(id, uv, src, valid);
}
// Dithered screen edges (flag 16777216 - the "Uncovered screen edges" setting's dithered choice): where the warp needs
// what lies past the edge of the game's frame and the background memory has nothing, the frame as it is at that output
// pixel instead of an invented continuation; in a band inside the edge (3% of the height) each pixel shows the warped
// picture or the frame as it is, by a 4x4 Bayer pattern - more often the warped the further its source is from the edge
// it approaches. Noisy instead of smeared; no band where the memory has the scenery just past that edge.
static const float kOwBayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
bool ow_dither_warped(uint2 id, float2 uv, float2 src) {
    const float2 px = float2(out_size);
    const float width = 0.03 * px.y;
    // (only the edges src approaches - moving from uv towards them)
    const float l = src.x < uv.x ? src.x * px.x : width, r = src.x > uv.x ? (1.0 - src.x) * px.x : width;
    const float t = src.y < uv.y ? src.y * px.y : width, b = src.y > uv.y ? (1.0 - src.y) * px.y : width;
    const float d = min(min(l, r), min(t, b));
    // (ow_dev 64 - set_edge_dither_band(false), development: no band - inside the picture always the warp; the band showed the
    // frame as it is over a correct warp: in the Cyberpunk strafe recording seq_1 error 0.00428 -> 0.00376, the edge strips'
    // false edges 3x fewer; the seam past the edge is left)
    if (d >= width || (ow_dev() & 64u)) return true;
    if (flags & 64) {  // (the memory has what is just past that edge: no band)
        float2 beyond = src;
        if (d == l) beyond.x = -8.0 / px.x; else if (d == r) beyond.x = 1.0 + 8.0 / px.x;
        else if (d == t) beyond.y = -8.0 / px.y; else beyond.y = 1.0 + 8.0 / px.y;
        float4 m;
        if (ow_from_memory(beyond, m)) return true;
    }
    return (kOwBayer[(id.y & 3) * 4 + (id.x & 3)] + 0.5) / 16.0 < smoothstep(0.0, width, d);
}
float4 ow_scene_from(uint2 id, float2 uv, float2 src, bool valid) {
    ow_gapmark = false;
    if (valid && ow_hidden) return ow_hidden_c;  // (uncovered, the memory has what is behind)
    // (ow_dev 8192 - set_dither_holes, development, the user's test of 2026-10-30: what no frame has - uncovered, the memory has nothing,
    // the ring's stretch - every other pixel of a Bayer pattern the frame as it is at that pixel, as the screen's edges; not
    // where that is something held: a copy of it)
    if ((ow_dev() & 8192u) && valid && (ow_path == 3 || ow_path == 7 || ow_path == 8 || ow_path == 9) &&
        kOwBayer[(id.y & 3) * 4 + (id.x & 3)] < 8.0 && !((flags & 2) && ow_held(int3(id.xy, 0)))) return ow_color_t.Load(int3(id.xy, 0));
    // (development, Feature test "Continuous warp: no stretch, gaps dithered" - code bit 12 of wh2.y / 8, see tether_limit_at and
    // Renderer::set_tether_dither, 2026-11-28: the field still decides what holds, but nothing is shown stretched or pulled. A
    // source the field dragged - its displacement more than a rendered px off its own, ow_lands_raw - gives way to the scenery
    // whose own motion lands on uv (two Newton steps from uv - its raw motion); where none does - the gap a held or nearer thing
    // uncovers - every other pixel of a Bayer pattern is the frame as it is at that pixel, the rest the stretched warp, as the
    // dithered screen edges. Not the carried weapon / character (the mask's 0.65..0.9): it keeps its own placing)
    // (the gap's fill - code bits 19-20, Renderer::set_tether_fill, dev/PLAN_tether_dither_fill.md: 0 as above - the frame as it is,
    // which next to a mover is often the mover itself (its colour dotted into the gap); 1-3 only from behind: the background memory
    // where it has the spot and its surface is not nearer than the dragged far one, else 1 the stretched far scenery, 2 half by the
    // Bayer pattern the far surface's own edge - stepped from the dragged source away from the pull, the first undragged pixel on the
    // far surface's depth - and half the stretched far scenery; 3 as 2 with the pattern moved with the far scenery's own motion since
    // the game frame, so the dots go with the scenery instead of crawling over it)
    [branch] if (valid && ow_tether() && ((uint(floor((wh2.y + 0.5) / 8.0)) >> 12) & 1u) && all(src >= 0) && all(src <= 1) && !ow_tether_quiet(src)) {
        const float mk = ow_mask_t.Load(int3(min(uint2(src * float2(out_size)), out_size - 1), 0)).x;
        if (!(mk >= 0.65 && mk < 0.9) && !((flags & 2) && ow_held(int3(min(uint2(src * float2(out_size)), out_size - 1), 0)))) {
            const float2 rpx = float2(rect.zw);
            float2 s = src, raw0 = 0;
            bool dragged = false, landed = false;
            [loop] for (int k = 0; k < 3; ++k) {
                const float3 fk = ow_forward(s);
                if (fk.z <= 1e-6) break;
                const float2 lk = ow_lands_raw(s, fk);
                if (k == 0) {
                    raw0 = lk - src;
                    dragged = any(abs(ow_tether_t.SampleLevel(ow_linear, src, 0) - raw0 * rpx) > 1.0);
                    if (dragged && ow_tether_outline(src)) dragged = false;  // (a nearer thing's outline: kept as the tether places it)
                    if (!dragged) break;
                } else if (all(abs(lk - uv) * rpx < 0.75)) {
                    landed = true;
                    break;
                }
                s += uv - lk;
                if (any(s < 0) || any(s > 1)) break;
            }
            if (landed && !((flags & 2) && ow_held(int3(min(uint2(s * float2(out_size)), out_size - 1), 0)))) src = s;
            else if (dragged && !((flags & 2) && ow_held(int3(id.xy, 0)))) {
                // (4 the steady fill - the refresh before's fill of the same far spot, else as 3; 5 push-pull from behind; 6 the steady
                // fill, else push-pull - after the memory, as 1-3. dev/PLAN_fill_visibility.md parts 3 and 4)
                const uint fill = ow_fill_mode();
                ow_gapmark = fill == 4 || fill == 6 || fill == 7;  // (7: as 4, carried across game frames too - see ow_steady)
                ow_gapage = 0;
                int2 bp = int2(id.xy);
                if (fill >= 3) bp -= int2(floor(raw0 * float2(out_size) + 0.5));  // (with the far scenery's own motion)
                const bool half = kOwBayer[(bp.y & 3) * 4 + (bp.x & 3)] < 8.0;
                if (fill == 8) {
                    // (8, ghosting - the user's pick 2026-11-29: the gap shows what moves, stretched into it - stepped from the dragged
                    // source towards the pull, the first pixel clearly nearer than the far surface; none within reach: as unticked)
                    const float far_n = ow_near(ow_depth(src));
                    const float2 pull = ow_tether_t.SampleLevel(ow_linear, src, 0) - raw0 * rpx;  // (rendered px)
                    const float pl = length(pull);
                    const float2 toward = pull / max(pl, 1e-3) / rpx;
                    const int n = min(int(ceil(pl)) + 2, 32);
                    float2 q = src;
                    [loop] for (int j = 0; j < n; ++j) {
                        q += toward;
                        if (any(q < 0) || any(q > 1)) break;
                        if (ow_near(ow_depth(q)) > far_n + 6.0) { src = q; break; }
                    }
                } else if (fill == 0) {
                    if (half) return ow_color_t.Load(int3(id.xy, 0));
                } else {
                    const float far_n = ow_near(ow_depth(src));
                    if (ow_mem_fill(uv, far_n + 12.0, false, -1e9, 1e9, far_n)) { ow_path = 4; return ow_hidden_c; }  // (only within 6 steps of far_n)
                    if (fill == 4 || fill == 6 || fill == 7) {
                        float4 sc;
                        if (ow_steady(src, uv, sc)) return sc;
                    }
                    if (fill == 5 || fill == 6) return ow_push_at(src, uv);
                    if (fill >= 2 && half) {
                        const float2 pull = ow_tether_t.SampleLevel(ow_linear, src, 0) - raw0 * rpx;  // (rendered px)
                        const float pl = length(pull);
                        const float2 away = -pull / max(pl, 1e-3) / rpx;  // (a rendered px away from the mover)
                        const int n = min(int(ceil(pl)) + 2, 32);
                        float2 q = src;
                        [loop] for (int j = 0; j < n; ++j) {
                            q += away;
                            if (any(q < 0) || any(q > 1)) break;
                            if (abs(ow_near(ow_depth(q)) - far_n) > 6.0) continue;  // (not the far surface)
                            const float3 fq = ow_forward(q);
                            if (fq.z <= 1e-6) break;
                            if (all(abs(ow_tether_t.SampleLevel(ow_linear, q, 0) - (ow_lands_raw(q, fq) - q) * rpx) <= 1.0)) { src = q; break; }
                        }
                    }
                }
            }
        }
    }
    float4 c;
    if (!valid) {
        c = ow_color_t.Load(int3(id.xy, 0));  // nothing sensible to show (e.g. more than 90 degrees away)
    } else {
        const float2 half_px = 0.5 / float2(out_size);
        const float2 inside = clamp(src, half_px, 1.0 - half_px);
        if (all(inside == src)) {
            c = ow_pick(src);
            c = ow_two_frames(c, uv, src);
            if ((flags & 16777216) && !ow_dither_warped(id, uv, src)) return ow_color_t.Load(int3(id.xy, 0));
            // Held (masked) pixels are no scene: a warped pixel landing on them would copy the HUD or the
            // weapon to a second, moving place. Step past them along the warp to the nearest scene pixel.
            if (flags & 2) {
                const int2 last = int2(out_size) - 1;
                const int3 si = int3(clamp(int2(src * float2(out_size)), int2(0, 0), last), 0);
                const float4 filled = (flags & 4) ? ow_fill_t.Load(si) : float4(0, 0, 0, 0);
                if (filled.a > 0.5 && ow_held(si)) {
                    c = float4(filled.rgb, 1);
                } else if (ow_held(si)) {
                    ow_path = 10;
                    const float2 away = normalize((src - uv) * float2(out_size) + float2(1e-3, 0));
                    // (HLSL evaluates both sides of &&: an explicit branch, so nothing is read without the memory)
                    bool found = false;
                    if (flags & 64) {
                        float4 remembered;
                        // (the scenery's own spot first - see ow_mem_fill; src is on the held hand)
                        // (flag 268435456 - the motion estimated with the HUD layer left out, see fl_under_hud: landed on the
                        // HUD, its scenery's own spot from the memory too, as with the game's motion vectors - stepping past it
                        // instead took the scenery beside the HUD, synthetic estimated motion: behind false edges +7..+13%.
                        // Around the hand and characters the memory fill stays off with the estimate: it guessed worse there)
                        if (ow_mem_fill(uv, 1e9, (flags & 268435456u) && ow_mask_t.Load(si).x > 0.97)) { c = ow_hidden_c; found = true; ow_path = 4; }
                        else if (ow_from_memory(src, remembered)) { c = remembered; found = true; ow_path = 11; }
                    }
                    [loop] for (int k = 1; k <= 48 && !found; ++k)
                        [unroll] for (int side = 0; side < 2; ++side) {
                            const float2 q = src * float2(out_size) + away * (side ? -k : k) * 2.0;
                            const int2 qi = clamp(int2(q), int2(0, 0), last);
                            // (with faint panels seen through - flag 8388608 - nothing the HUD layer covers either: held is only
                            // what it covers by half, and the nearest pixel past it was a glyph's or a frame's soft edge - a copy
                            // of it beside the HUD, synthetic estimated motion: behind false edges +8..+13% without this)
                            if (!found && !ow_held(int3(qi, 0)) && !((flags & 8388608) && ow_ui_t.Load(int3(qi, 0)).a > 0.02)) {
                                c = ow_color_t.Load(int3(qi, 0));
                                found = true;
                            }
                        }
                }
            }
        } else {
            ow_path = 12;
            // Revealed edge: the nearest edge pixels, blended with a few taps further in along the same
            // direction, so the band reads as a soft continuation rather than streaks - or dithered: the frame as it is
            // here (flag 16777216, see ow_dither_warped).
            if (flags & 16777216) {
                c = ow_color_t.Load(int3(id.xy, 0));
            } else if (flags & 1024) {
                c = ow_soft_edge(src, inside);
            } else {
                const float2 inward = normalize(inside - src + 1e-9) / float2(out_size);
                const float reach = min(length((src - inside) * float2(out_size)), 24.0);
                c = 0;
                [unroll] for (int k = 0; k < 4; ++k) c += ow_bilinear(inside + inward * (reach * 0.25 * k));
                c *= 0.25;
            }
            if (flags & 64) {
                float4 remembered;
                if (ow_from_memory(src, remembered)) c = remembered;
            }
        }
    }
    return c;
}
// (flag 8388608: the game's HUD layer as its coverage alone, the add-on's - t1, read as (0, 0, 0, a). A pixel not held under a
// faint part of it was moved with the scenery seen through it - see cs_layer_hud; its colour came from a spot the layer
// covered by `there` and shows here under `here`: the panel's tint evened out by the ratio of what each lets through. Exact
// for a dark panel and inside a panel of one tint (the ratio 1); approximate only along a coloured panel's edge)
// (only where the colour came from a faint spot - under half: landed on the HUD itself, held, the colour was taken from
// elsewhere - the memory, or stepping past it - and evened out by the HUD's coverage it brightened up to 4 times: a white
// band beside the minimap, synthetic estimated motion, where those fallbacks run)
// (flag 1073741824: the scenery taken out of the frame - cs_layer_unblend - is t0: a held pixel is the frame itself (t5),
// with its HUD, the layer not laid over it again. Flag 536870912: the layer laid over in linear light - see cs_layer_unblend)
float4 ow_held_colour(int3 p) { return (flags & 1073741824) ? ow_fill_t.Load(p) : ow_color_t.Load(p); }
bool ow_weapon_held(int3 p) { return (flags & 2) && ow_held(p) && ow_mask_t.Load(p).x <= 0.97; }
// (the frame's pixel whose held weapon shows at output pixel p: there it moved by its own shift - a few steps; moved: any)
int3 ow_gun_from(uint2 p, out bool moved) {
    const float2 uv = (float2(p) + 0.5) / float2(out_size);
    float2 s = uv;
    moved = false;
    [unroll] for (int it = 0; it < 3; ++it) {
        const float2 g = ow_gun_shift(s);
        moved = moved || any(g != 0);
        s = uv - g;
    }
    return int3(clamp(int2(floor(s * float2(out_size))), int2(0, 0), int2(out_size) - 1), 0);
}
// (flag 2147483648: the layer's colour is linear already - Requiem's. sRGB both ways, the sign kept, nothing clamped: the
// scenery comes as cs_layer_unblend left it)
float3 ow_slin(float3 c) { const float3 m = abs(c); return sign(c) * (m <= 0.04045 ? m / 12.92 : pow((m + 0.055) / 1.055, 2.4)); }
float3 ow_senc(float3 c) { const float3 m = abs(c); return sign(c) * (m <= 0.0031308 ? m * 12.92 : 1.055 * pow(m, 1.0 / 2.4) - 0.055); }
// The HUD layer at an output pixel - read only in a tile with anything in it (ow_dev 16: the tiles at t10, cs_ui_tiles): an
// empty layer leaves the picture as it is (ow_over)
float4 ow_ui_at(int3 p) {
    if ((ow_dev() & 16u) && ow_out_tiles_t.Load(int3(p.xy / 8, 0)) == 0) return float4(0, 0, 0, 0);
    return ow_ui_t.Load(p);
}
float3 ow_over(float3 c, float4 ui) {
    if (!(flags & 536870912)) return c * (1.0 - ui.a) + ui.rgb;
    return ow_senc(ow_slin(c) * (1.0 - ui.a) + ((flags & 2147483648u) ? ui.rgb : ow_slin(ui.rgb)));
}
float3 ow_faint(float3 c, int2 p, float2 src) {
    const float here = ow_ui_t.Load(int3(p, 0)).a, there = ow_ui_t.SampleLevel(ow_linear, src, 0).a;
    if (there >= 0.5) return c;
    return c * clamp((1.0 - here) / max(1.0 - there, 0.05), 0.0, 4.0);
}
// (ow_dev 32 - set_lowres_between, development: a refresh between two game frames warped at the game's resolution - one
// output pixel of each 2x2 block, into kPLowScene - u0 - at half the size, without the UI layer; cs_own_warp_up scales it
// up and lays held pixels and the UI layer over at full resolution)
bool ow_low() { return (ow_dev() & 32u) != 0; }
void ow_store(uint2 p, float3 c) {
    // (alpha 2/3: a gap's fill, for the next refresh's steady fill - not under the HUD layer, whose colour it took on)
    float a = 1.0;
    [branch] if (ow_gapmark) { a = ow_gapage == 0 ? 0.6667 : ow_gapage == 1 ? 0.3333 : 0.0; if ((flags & 1) && ow_ui_at(int3(p, 0)).a > 0.0) a = 1.0; }  // (a branch: FXC's && reads both)
    if (ow_low()) ow_out_u[p >> 1] = float4(c, 1);
    else ow_out_u[p] = float4(c, a);
}
// ---- push-pull (fill 5 / 6, dev/PLAN_fill_visibility.md part 4): level 0 at pp_u's size (a quarter of the output), premultiplied colour
// and weight - 0 on what is carried or held and on the near side of a depth step (something 6+ nearness steps farther 3, 10 or 32
// rendered px), 1 elsewhere; down: 2 x 2 averages; up: each level's holes filled from the coarser one (pp_src_t at t24)
RWTexture2D<float4> pp_u : register(u0);
Texture2D<float4> pp_src_t : register(t24);
[numthreads(8, 8, 1)] void cs_pp_init(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    pp_u.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(w, h);
    const float3 col = ow_color_t.SampleLevel(ow_linear, uv, 0).rgb;
    const int3 op = int3(min(uint2(uv * float2(out_size)), out_size - 1), 0);
    const float mk = ow_mask_t.Load(op).x;
    float wt = 1.0;
    if ((mk >= 0.65 && mk < 0.9) || ((flags & 2) && ow_held(op))) wt = 0.0;
    else {
        const float n = ow_near(ow_depth(uv));
        const float2 rp = 1.0 / float2(rect.zw);
        [loop] for (int k = 0; k < 24; ++k) {  // (8 directions at 3, 10 and 32 rendered px: 40 taps cost 1.2 ms a game frame at 4K)
            float sa, ca;
            sincos((k & 7) * 0.78539816, sa, ca);
            const float2 q = saturate(uv + float2(ca, sa) * (k < 8 ? 3.0 : k < 16 ? 10.0 : 32.0) * rp);
            if (ow_near(ow_depth(q)) < n - 6.0) { wt = 0.0; break; }
        }
    }
    pp_u[id.xy] = float4(col * wt, wt);
}
[numthreads(8, 8, 1)] void cs_pp_down(uint3 id : SV_DispatchThreadID) {
    uint w, h, sw, sh;
    pp_u.GetDimensions(w, h);
    pp_src_t.GetDimensions(sw, sh);
    if (id.x >= w || id.y >= h) return;
    float4 a = 0;
    [unroll] for (int k = 0; k < 4; ++k) a += pp_src_t.Load(int3(min(id.xy * 2 + uint2(k & 1, k >> 1), uint2(sw, sh) - 1), 0));
    pp_u[id.xy] = a * 0.25;
}
[numthreads(8, 8, 1)] void cs_pp_up(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    pp_u.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const float4 v = pp_u[id.xy];
    const float4 u = pp_src_t.SampleLevel(ow_linear, (float2(id.xy) + 0.5) / float2(w, h), 0);
    pp_u[id.xy] = float4(v.rgb + (1.0 - saturate(v.a)) * u.rgb / max(u.a, 1e-4), 1.0);
}
// The output pixel's colour from where its search landed: the scene there, held pixels as the frame shows them, the
// sight-reticle layer, the UI layer.
void ow_finish(uint2 pid, float2 uv, float2 src, bool valid) {
    const uint3 id = uint3(pid, 0);
    float4 c = ow_scene_from(id.xy, uv, src, valid);
    bool held_here = (flags & 2) && ow_held(int3(id.xy, 0));
    // (the weapon between game frames: here the frame's weapon pixel it came from, or - where it has moved off - the scenery)
    const bool hud_here = held_here && ow_mask_t.Load(int3(id.xy, 0)).x > 0.97;
    bool gun_moved = false;
    const int3 gun_from = ow_gun_from(id.xy, gun_moved);
    if (gun_moved && !hud_here) {
        held_here = ow_weapon_held(gun_from);
        if (held_here) c = ow_held_colour(gun_from);
    } else if (gun_moved && held_here && ow_weapon_held(int3(id.xy, 0))) {
        held_here = false;  // (moved off: the scenery)
    } else if (held_here) {
        c = ow_held_colour(int3(id.xy, 0));
    }
    else if ((flags & 2048) && valid) {
        const float4 here = ow_layer_t.Load(int3(id.xy, 0)), there = ow_layer_t.SampleLevel(ow_linear, src, 0);
        float3 scene = c.rgb - there.rgb;
        const float under = ow_cover(there);
        if (under > 0) {
            // the scenery was taken from under the reticle: the nearest scenery past it along the warp instead
            const int2 last = int2(out_size) - 1;
            const float2 away = normalize((src - uv) * float2(out_size) + float2(1e-3, 0));
            bool found = false;
            float3 past = scene;
            [loop] for (int k = 1; k <= 32 && !found; ++k)
                [unroll] for (int side = 0; side < 2; ++side) {
                    // (steps of 1/1080 of the height: up to 3% of it)
                    const int2 qi = clamp(int2(src * float2(out_size) + away * (side ? -k : k) * max(1.0, float(out_size.y) / 1080.0)),
                                          int2(0, 0), last);
                    const float4 lq = ow_layer_t.Load(int3(qi, 0));
                    if (!found && ow_cover(lq) <= 0 && !((flags & 2) && ow_held(int3(qi, 0)))) {
                        past = ow_color_t.Load(int3(qi, 0)).rgb - lq.rgb;
                        found = true;
                    }
                }
            scene = lerp(scene, past, under);
        }
        c.rgb = lerp(scene + here.rgb, ow_color_t.Load(int3(id.xy, 0)).rgb, ow_cover(here));
    }
    if ((flags & 1) && !ow_low() && !((flags & 1073741824) && held_here)) c.rgb = ow_over(c.rgb, ow_ui_at(int3(id.xy, 0)));
    if ((flags & 8388608) && valid && !((flags & 2) && ow_held(int3(id.xy, 0)))) c.rgb = ow_faint(c.rgb, int2(id.xy), src);
    // (the path / 16: the presenter's output is 8 or 10 bits per channel - whole numbers clamped to 1 there)
    if (flags & 32768) c = float4(float((flags & 2) && ow_held(int3(id.xy, 0)) ? 14 : ow_path) / 16.0, float(ow_why) / 16.0, 0, 1);
    ow_store(id.xy, c.rgb);
}
// One thread per output pixel (search warp, a pure turn).
[numthreads(8, 8, 1)] void cs_own_warp(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(out_size);
    float2 src;
    ow_hidden = false;
    ow_path = 0;
    ow_why = 0;
    const bool valid = ow_find(uv, src);
    ow_finish(id.xy, uv, src, valid);
}
// Forward splat, in two passes. The warp as one shader needs so many registers - for its rare cases: holes, the ring,
// memory, soft edges, reticles - that the GPU runs few threads at a time and waits on every read (1.0 ms at 4K, where the
// same reads and writes in a small shader take 0.1). cs_own_warp_lean: every output pixel whose full warp is plain - the
// nearest claim around lands on it (ow_claimed's first try), on a spot inside the frame and not held, no reticle under
// it - gets exactly what the full warp gives it; held pixels the game frame's own. The rest of each 2x2 block goes on
// the list (u1) for cs_own_warp_rest, the full warp, packed: whole groups of threads on the rare cases only.
RWByteAddressBuffer ow_list_u : register(u1);  // [0] how many, [16..] per block: x | y << 12 | its pixels left << 24
RWByteAddressBuffer ow_args_u : register(u0);  // cs_own_warp_args: the full warp's dispatch (groups x, y, z)
[numthreads(1, 1, 1)] void cs_own_warp_reset(uint3 id : SV_DispatchThreadID) { ow_list_u.Store(0, 0); }
// The nearest claim around uv, if its surface reaches uv (ow_claimed's first try: the same claim, the same steps).
bool ow_lean_claim(float2 uv, out float2 src) {
    src = uv;
    const int2 c0 = int2(ow_claims_uv(uv) * float2(rect.zw));
    uint best = 0;
    int bi = 0;
    [unroll] for (int k = 0; k < 9; ++k) {
        const uint key = ow_claims_t.Load(int3(clamp(c0 + int2(k % 3 - 1, k / 3 - 1), int2(0, 0), int2(rect.zw) - 1), 0));
        if (key > best) { best = key; bi = k; }
    }
    if (best == 0) return false;
    const int2 pb = ow_claimant(clamp(c0 + int2(bi % 3 - 1, bi / 3 - 1), int2(0, 0), int2(rect.zw) - 1), best);
    return ow_refine(uv, pb, float(best >> 22), src);
}
// (the Feature test "no stretch, gaps dithered" - see ow_scene_from: src one the field dragged, more than a rendered px off its own
// motion - left for the full warp, which shows it unstretched or dithered. The rest stays in the fast passes, as unticked)
bool ow_tether_dragged(float2 src) {
    if (!ow_tether() || !((uint(floor((wh2.y + 0.5) / 8.0)) >> 12) & 1u)) return false;
    if (ow_tether_quiet(src)) return false;
    const float mk = ow_mask_t.Load(int3(min(uint2(saturate(src) * float2(out_size)), out_size - 1), 0)).x;
    if (mk >= 0.65 && mk < 0.9) return false;
    const float3 f = ow_forward(src);
    if (f.z <= 1e-6) return false;
    if (!any(abs(ow_tether_t.SampleLevel(ow_linear, src, 0) - (ow_lands_raw(src, f) - src) * float2(rect.zw)) > 1.0)) return false;
    return !ow_tether_outline(src);  // (an outline: the full warp would keep it too)
}
// Output pixel p the plain way: true if written (what ow_scene + ow_finish give it), false: left for the full warp.
bool ow_lean(uint2 p) {
    const int3 pi = int3(p, 0);
    float4 c;
    // (the weapon between game frames - see ow_gun_shift and ow_finish: where it is now, the frame's weapon pixel it came from,
    // here as there; where it has moved off, the scenery - the full path. All of it went the full path, whose search ow_finish
    // then throws away for the weapon's colour: Metro 2033 Redux's gun, a tenth of the 4K screen swaying on nearly every
    // refresh, cost 4-4.5 ms a refresh there and the refreshes fell to 100-110 a second at 120 Hz)
    // (the continuous warp holds the HUD alone, so ow_weapon_held is never true there and the weapon's pixel changes nothing here:
    // not looked for. ow_finish still looks - there whether it moved decides more)
    bool gun_moved = false;
    const int3 gun_from = ow_tether() ? pi : ow_gun_from(p, gun_moved);
    bool held_here = (flags & 2) && ow_held(pi);
    bool gun_here = false;
    if (gun_moved && !(held_here && ow_mask_t.Load(pi).x > 0.97)) {
        gun_here = ow_weapon_held(gun_from);
        if (!gun_here && ow_weapon_held(pi)) return false;
    }
    if (gun_here) {
        c = ow_held_colour(gun_from);
        held_here = true;
    } else if (held_here) {
        c = ow_held_colour(pi);
    } else {
        const float2 uv = (float2(p) + 0.5) / float2(out_size);
        float2 src;
        if (!ow_lean_claim(uv, src)) return false;
        const float2 half_px = 0.5 / float2(out_size);
        if (any(src < half_px) || any(src > 1.0 - half_px)) return false;
        if ((flags & 2) && ow_held(int3(clamp(int2(src * float2(out_size)), int2(0, 0), int2(out_size) - 1), 0))) return false;
        if ((flags & 16777216) && any(min(src, 1.0 - src) * float2(out_size) < 0.03 * float(out_size.y))) return false;  // (dithered edges' band: the full path)
        if (ow_tether_dragged(src)) return false;
        c = ow_pick(src);
        c = ow_two_frames(c, uv, src);
        if (flags & 2048) {
            const float4 here = ow_layer_t.Load(pi), there = ow_layer_t.SampleLevel(ow_linear, src, 0);
            if (ow_cover(there) > 0) return false;
            c.rgb = lerp(c.rgb - there.rgb + here.rgb, ow_color_t.Load(pi).rgb, ow_cover(here));
        }
        if (flags & 8388608) c.rgb = ow_faint(c.rgb, pi.xy, src);
    }
    if ((flags & 1) && !ow_low() && !((flags & 1073741824) && held_here)) c.rgb = ow_over(c.rgb, ow_ui_at(pi));
    ow_store(p, c.rgb);
    return true;
}
// (a thread per output pixel, the 2x2 block's bits gathered in the group: a thread walking its block's four pixels in turn
// waited on each one's chain of reads - the claims, the depth, the field's steps, the colour - four times over)
groupshared uint ol_rest[8 * 8];
[numthreads(16, 16, 1)] void cs_own_warp_lean(uint3 id : SV_DispatchThreadID, uint3 gt : SV_GroupThreadID) {
    const uint bi = (gt.y >> 1) * 8 + (gt.x >> 1), k = (gt.x & 1) | ((gt.y & 1) << 1);
    if (k == 0) ol_rest[bi] = 0;
    GroupMemoryBarrierWithGroupSync();
    const uint2 p = id.xy;
    // (at the game's resolution, ow_low: the block's first pixel alone)
    if (all(p < out_size) && (k == 0 || !ow_low()) && !ow_lean(p)) InterlockedOr(ol_rest[bi], 1u << k);
    GroupMemoryBarrierWithGroupSync();
    if (k == 0 && all(p < out_size) && ol_rest[bi]) {
        uint i;
        ow_list_u.InterlockedAdd(0, 1, i);
        ow_list_u.Store(16 + 4 * i, (p.x >> 1) | ((p.y >> 1) << 12) | (ol_rest[bi] << 24));
    }
}
// (ow_search for this pass - the continuous warp only, where a step lands by the field and uses of ow_forward nothing but
// whether the spot is behind the shown camera: with ow_dev 262144 - own_warp found that no spot within a frame's size around
// the frame can be, at any depth - the step takes no depth there. A text of its own: ow_search is shared with the full pass)
bool ow_seek_search(float2 uv, out float2 src) {
    src = uv;
    if ((flags & 65536) && wproj.w < 0) src -= ow_between_guess(uv);
    const bool safe = (ow_dev() & 262144u) != 0;
    // (mv_scale - unused by the warp otherwise: x the miss it stops at, output px - 0: 0.25; y at most so many steps - 0: all)
    const int steps = min((flags & 128) ? 12 : 6, mv_scale.y > 0.5 ? int(mv_scale.y + 0.5) : 99);
    const float tol = mv_scale.x > 0.0 ? mv_scale.x : 0.25;
    [loop] for (int it = 0; it < steps; ++it) {
        if (!(safe && all(src >= -1.0) && all(src <= 2.0))) { const float3 f = ow_forward(src); if (f.z <= 1e-6) return false; }
        const float2 miss = uv - (src + ow_tether_t.SampleLevel(ow_linear, src, 0) / float2(rect.zw));
        src += miss;
        if (all(abs(miss * float2(out_size)) < tol)) break;
    }
    return true;
}
// (flag 256 - set_seek_rim, the "Progressive work" box: the continuous warp's rim rule - see ow_rim for the claims. Landed between
// rendered pixels across a depth step - 6 nearness steps - where the field jumps (half a rendered px or more), on a nearer
// pixel's side that is not shown here - that pixel's own warped spot a rendered px or more away - and where the move opens a
// gap there - the near pixel moving away from the far one by half a rendered px or more: the spot lies in the stretch the move
// uncovered, and its colour mixed the near thing's edge in - a dark dithered line beside a pillar when strafing. The farther
// surface's pixel nearest it instead. Synthetic, splat off: strafe uncovered error -11..-12%, orbit -1.2..-1.5%; the aim
// scene's gun false edges +3..5% of a small figure (a few outline pixels). Half a px for the first test: the gun's and hand's
// own edge snapped away, +4..8%; without the gap test the sight frame's inner edge, where the near frame covers, +11%)
float2 ow_seek_rim(float2 uv, float2 src) {
    const float2 rs = float2(rect.zw);
    const float2 p = clamp(src * rs - 0.5, 0, rs - 1.001);
    const int2 i = int2(floor(p));
    float n[4];
    float2 d[4];
    float nmin = 1e9, nmax = -1e9;
    float2 dlo = 1e9, dhi = -1e9;
    [unroll] for (int k = 0; k < 4; ++k) {
        const int2 q = i + int2(k & 1, k >> 1);
        n[k] = ow_near_at(q);
        d[k] = ow_tether_t.Load(int3(q, 0));
        nmin = min(nmin, n[k]); nmax = max(nmax, n[k]);
        dlo = min(dlo, d[k]); dhi = max(dhi, d[k]);
    }
    if (nmax - nmin <= 6.0 || all(dhi - dlo < 0.5)) return src;
    // (the rendered pixel nearest src: a far one, or a near one whose own warped spot is here - shown as it is)
    const int2 r = int2(round(p));
    const int kr = (r.x - i.x) | ((r.y - i.y) << 1);
    const float2 at = uv * rs;
    if (n[kr] <= nmin + 6.0) return src;
    if (all(abs(float2(r) + 0.5 + d[kr] - at) < 1.0)) return src;
    float best = 1e9;
    float2 o = src;
    int kf = kr;
    [unroll] for (int k = 0; k < 4; ++k) {
        if (n[k] > nmin + 6.0) continue;
        const float2 c = float2(i + int2(k & 1, k >> 1)) + 0.5;
        const float e = dot(c - (p + 0.5), c - (p + 0.5));
        if (e < best) { best = e; o = c / rs; kf = k; }
    }
    // (only where the move opens a gap there; where they close in the near thing covers the scenery and its edge is seen)
    const float2 dir = float2(int2(kr & 1, kr >> 1) - int2(kf & 1, kf >> 1));
    if (dot(d[kr] - d[kf], dir) / max(length(dir), 1e-6) < 0.5) return src;
    return o;
}
// The same two passes with the forward splat off and the continuous warp (ow_tether), with or without a sight-reticle layer
// (flag 2048 - see below), no warp paths (flag 32768): output pixel p the plain way - true if written, with what ow_find + ow_finish give it; false: left
// for cs_own_warp_rest. Plain: held (the HUD alone under the continuous warp - ow_weapon_held is never true, so whether the
// weapon moved changes nothing: not looked for), or the search lands inside the frame on a spot not held, outside the
// dithered edges' band (where ow_dither_warped could pick the frame as it is). The HUD layer, then the faint panels' ratio,
// in ow_finish's order. (The full shader searched under the HUD too, and looked up the weapon's shift at every pixel)
bool ow_seek(uint2 p) {
    const int3 pi = int3(p, 0);
    float4 c;
    float2 src = 0;
    const bool held_here = (flags & 2) && ow_held(pi);
    if (held_here) {
        c = ow_held_colour(pi);
    } else {
        const float2 uv = (float2(p) + 0.5) / float2(out_size);
        if (!ow_seek_search(uv, src)) return false;
        if (!(all(src >= 0) && all(src <= 1))) return false;  // (ow_find's test: outside, the memory's way)
        const float2 half_px = 0.5 / float2(out_size);
        if (!all(clamp(src, half_px, 1.0 - half_px) == src)) return false;  // (ow_scene_from's: the frame's edge)
        if ((flags & 2) && ow_held(int3(clamp(int2(src * float2(out_size)), int2(0, 0), int2(out_size) - 1), 0))) return false;
        // (the rule's depth reads only where the field jumps: its first test - the four field values around src half a rendered
        // px apart or more - in two gathers; at every pixel its eight reads cost 0.1-0.2 ms a refresh at 4K in game. The same result)
        if (flags & 256) {
            uint tw, th;
            ow_tether_t.GetDimensions(tw, th);
            const float2 gp = clamp(src * float2(rect.zw) - 0.5, 0, float2(rect.zw) - 1.001);
            const float2 gc = (floor(gp) + 1.0) / float2(tw, th);
            const float4 gx = ow_tether_t.GatherRed(ow_linear, gc), gy = ow_tether_t.GatherGreen(ow_linear, gc);
            const float sx = max(max(gx.x, gx.y), max(gx.z, gx.w)) - min(min(gx.x, gx.y), min(gx.z, gx.w));
            const float sy = max(max(gy.x, gy.y), max(gy.z, gy.w)) - min(min(gy.x, gy.y), min(gy.z, gy.w));
            [branch] if (sx >= 0.5 || sy >= 0.5) src = ow_seek_rim(uv, src);
        }
        if (ow_tether_dragged(src)) return false;
        c = ow_pick(src);
        c = ow_two_frames(c, uv, src);
        if ((flags & 16777216) && !ow_dither_warped(p, uv, src)) c = ow_color_t.Load(pi);  // (dithered edges: see ow_scene_from)
        // (a sight-reticle layer, flag 2048: laid as ow_finish lays it where the search did not land under the reticle - the
        // same arithmetic, as cs_own_warp_lean does; under it, the full warp's look past the reticle - the rest pass. With the
        // layer the whole picture went to the full warp, ~3x this pass: 179 of 235 refreshes of the synthetic aim scene)
        if (flags & 2048) {
            const float4 here = ow_layer_t.Load(pi), there = ow_layer_t.SampleLevel(ow_linear, src, 0);
            if (ow_cover(there) > 0) return false;
            c.rgb = lerp(c.rgb - there.rgb + here.rgb, ow_color_t.Load(pi).rgb, ow_cover(here));
        }
    }
    if ((flags & 1) && !ow_low() && !((flags & 1073741824) && held_here)) c.rgb = ow_over(c.rgb, ow_ui_at(pi));
    if ((flags & 8388608) && !held_here) c.rgb = ow_faint(c.rgb, pi.xy, src);
    ow_store(p, c.rgb);
    return true;
}
groupshared uint os_rest[8 * 8];
[numthreads(16, 16, 1)] void cs_own_warp_seek(uint3 id : SV_DispatchThreadID, uint3 gt : SV_GroupThreadID) {
    const uint bi = (gt.y >> 1) * 8 + (gt.x >> 1), k = (gt.x & 1) | ((gt.y & 1) << 1);
    if (k == 0) os_rest[bi] = 0;
    GroupMemoryBarrierWithGroupSync();
    const uint2 p = id.xy;
    if (all(p < out_size) && !ow_seek(p)) InterlockedOr(os_rest[bi], 1u << k);
    GroupMemoryBarrierWithGroupSync();
    if (k == 0 && all(p < out_size) && os_rest[bi]) {
        uint i;
        ow_list_u.InterlockedAdd(0, 1, i);
        ow_list_u.Store(16 + 4 * i, (p.x >> 1) | ((p.y >> 1) << 12) | (os_rest[bi] << 24));
    }
}
[numthreads(1, 1, 1)] void cs_own_warp_args(uint3 id : SV_DispatchThreadID) {
    // (a thread per pixel of each block - at the game's resolution, ow_low, one: the block's first pixel alone)
    // (rows of 1024 groups: one row of all of them passed D3D12's 65535 a dimension at 4K once half the blocks were listed)
    const uint groups = (ow_list_u.Load(0) * (ow_low() ? 1 : 4) + 63) / 64;
    ow_args_u.Store3(0, uint3(min(groups, 1024u), (groups + 1023) / 1024, 1));
}
[numthreads(64, 1, 1)] void cs_own_warp_rest(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID) {
    // (a thread per pixel of each listed block: its four in parallel, those not left idle)
    const uint per = ow_low() ? 1u : 4u;
    const uint t = (gid.y * 1024 + gid.x) * 64 + gt.x;
    if (t / per >= ow_list_u.Load(0)) return;
    const uint e = ow_list_u.Load(16 + 4 * (t / per)), k = t % per;
    if (!((e >> (24 + k)) & 1u)) return;
    const uint2 p = uint2(e & 4095u, (e >> 12) & 4095u) * 2 + uint2(k & 1, k >> 1);
    const float2 uv = (float2(p) + 0.5) / float2(out_size);
    float2 src;
    ow_hidden = false;
    const bool valid = ow_find(uv, src);
    ow_finish(p, uv, src, valid);
}
// (ow_dev 32: the refresh warped at the game's resolution - kPLowScene at t8 - scaled up to every output pixel, bilinear;
// held pixels and the UI layer at full resolution, as the warp lays them)
[numthreads(8, 8, 1)] void cs_own_warp_up(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const int3 pi = int3(id.xy, 0);
    const bool held_here = (flags & 2) && ow_held(pi);
    float4 c;
    if (held_here) c = ow_held_colour(pi);
    else {
        uint lw, lh;
        ow_prev_t.GetDimensions(lw, lh);
        c = ow_prev_t.SampleLevel(ow_linear, (float2(id.xy) * 0.5 + 0.5) / float2(lw, lh), 0);
    }
    if ((flags & 1) && !((flags & 1073741824) && held_here)) c.rgb = ow_over(c.rgb, ow_ui_at(pi));
    ow_out_u[id.xy] = float4(c.rgb, 1);
}

// Background memory (option): the scenery around the view as last seen - behind held pixels (weapon,
// character, HUD) and up to kMemMargin beyond the frame's edges - at the picture's resolution. Once per game
// frame: what is visible and not held now is written in; everything else is carried over from the
// previous memory, moved with the camera at its remembered depth (a short fixed-point search, as the
// warp does), older by as much as it was carried; after kMemForget frames of it it is forgotten. rgb: colour, a: game frames since
// seen (255: nothing); a second texture holds the depth. flags: 1 previous memory valid, 16 depth inverted;
// grid: memory size; rect: the depth region; clip_to_prev: this frame's clip -> the previous frame's.
// What is visible does not replace remembered scenery clearly farther away (a person walking past, a pole the camera
// moves by): the memory keeps what is behind it, as last seen, for the warp to show where moving the view uncovers it
// (see ow_find); with age it is forgotten, and what is in front written in.
// Age counts only the frames that carried a pixel to another memory cell (mem_aged): with the camera still - or swaying
// by a fraction of a pixel - nothing ages - what is remembered behind the gun or the HUD stays until the picture
// shows that spot again (the user, 2026-10-20: forget it only when newer data replaces it). Before: a frame each, gone
// after 60 game frames however still the camera stood.
Texture2D<float4> mem_frame_t : register(t0);
Texture2D<float> mem_mask_t : register(t1);
Texture2D<float> mem_depth_t : register(t2);
Texture2D<float4> mem_prev_t : register(t3);
Texture2D<float2> mem_prevz_t : register(t4);
// (flag 4: this frame's motion analysis - w over 0.5: attached to the camera or moving on its own, not scenery)
Texture2D<float4> mem_object_t : register(t5);
// (flag 64: t5 is the game's HUD layer instead - its coverage in x with flag 128, else in w: nothing it covers at all goes in,
// faint panels and the soft edges of text and frames too. Since faint panels are seen through (cs_layer_hud's flag 1) the
// no-warp mask holds only what the layer covers by half or more, and the memory took in the rest as scenery - the panels'
// tint and the frames' and glyphs' edges - and gave it back beside the HUD: a pale copy of the minimap's frame, ghost
// letters by the quest text, synthetic estimated motion. Only scenery, never the HUD)
bool mem_under_hud(float2 s) {
    const float4 v = mem_object_t.SampleLevel(ow_linear, saturate(s), 0);
    return ((flags & 128) ? v.x : v.w) > 0.02;
}
RWTexture2D<float4> mem_u : register(u0);
RWTexture2D<float2> memz_u : register(u1);  // (depth; where the content lies - see mem_off)
// Nearness of a stored depth (larger = nearer), whichever way round depth is stored: ~32 steps per doubling.
float mem_near(float d) {
    const float x = (flags & 16) ? d : 1.0 - d;
    return log2(max(x, 1e-12)) * 32.0;
}
// (flag 2, default: not beside what is held either - within two rendered pixels, in any of 8 directions: its anti-aliased
// edge blends it with the scenery, and remembered as scenery - with uncovered areas filled from the memory first - it came
// back as a dotted bright line where the hand's edge had been, Cyberpunk. In rendered pixels: as wide as the upscaler's
// edge, at any resolution)
// (flag 16384 - set_mem_static, development, cs_mem_vis only: t3 is this frame's motion analysis there. Held as carried - the
// mask's 0.65 to 0.9, not the HUD, a sight or an outline - and still in the world by the analysis: none of its own motion past
// the limit - kind 0 - or attached but explained by the camera's motion, 2.25 (cs_analyze's flag 4096). Under an orbit the
// beacon beside the orbited character was held with her and never remembered: the strips a turn opened beside them were
// filled with what the memory had seen there long before - Enshrouded seq_1, capture 27. Held, it is still what the memory
// keeps)
float mem_kind(float2 s) { return mem_prev_t.Load(int3(rect.xy + min(uint2(s * float2(rect.zw)), rect.zw - 1), 0)).w; }
bool mem_static_held(float2 s) {
    if (!(flags & 16384) || !(flags & 16)) return false;
    // (not within 64x the near plane - reversed depth over 1/64, the analysis' near-camera range: a first-person gun is still on
    // screen whenever the camera is, "explained" by it then - remembered, copies of it came back behind itself, the synthetic
    // aim +76%)
    if (mem_depth_t.Load(int3(rect.xy + min(uint2(s * float2(rect.zw)), rect.zw - 1), 0)) > 1.0 / 64.0) return false;
    const float m = mem_mask_t.Load(int3(min(uint2(s * float2(out_size)), out_size - 1), 0));
    const float k = mem_kind(s);
    return m >= 0.65 && m < 0.9 && (k < 0.5 || (k > 2.1 && k < 2.4));
}
bool mem_beside_held(float2 s) {
    const float2 step = 1.0 / float2(rect.zw);
    [unroll] for (int k = 0; k < 16; ++k) {
        const int2 d = kRetDirs[k & 7] * ((k >> 3) + 1);
        const float2 q = s + float2(d) * step;
        if (all(q >= 0) && all(q <= 1) && mem_mask_t.Load(int3(min(uint2(q * float2(out_size)), out_size - 1), 0)) > 0.5 &&
            !mem_static_held(q)) return true;
    }
    return false;
}
// (flag 32: not beside something clearly nearer either - within two rendered pixels, 6 nearness steps (~14%) nearer than
// the depth here - held or not: an outline's pixels mix the near thing's colour with what is behind while their depth is
// what is behind, and remembered as scenery they came back as a dark line along it in the band its move uncovered - RE
// Requiem's Leon lagging a turn's start, his parts not held for a moment: his own edge along his head and fist, seq_1
// frame 290. The scenery right beside a near thing is remembered once that has moved off it)
bool mem_beside_nearer(float2 s, float vz) {
    const float2 step = 1.0 / float2(rect.zw);
    const float here = mem_near(vz);
    [unroll] for (int k = 0; k < 16; ++k) {
        const int2 d = kRetDirs[k & 7] * ((k >> 3) + 1);
        const float2 q = s + float2(d) * step;
        if (any(q < 0) || any(q > 1)) continue;
        if (mem_near(mem_depth_t.Load(int3(rect.xy + min(uint2(q * float2(rect.zw)), rect.zw - 1), 0))) > here + 6.0) return true;
    }
    return false;
}
// (older by a frame only when carried from another memory cell - read from where it was more than half a cell away, each
// way: resampled, it can drift. Less than that it is read from its own cell, copied as it is: a camera's idle sway - a
// fraction of a pixel to and fro, Cyberpunk standing still - aged it by the fraction until the edge it had seen was
// forgotten in under two seconds, the soft fill back where the memory had it; counted by cells, it keeps)
float mem_aged(float age, uint2 cell, float2 from_uv) {
    if (flags & 8) return age + 1.0;  // (dev, set_mem_age_old: a frame each, as before 2026-10-20)
    const bool resampled = any(abs(from_uv * float2(grid) - (float2(cell) + 0.5)) >= 0.5);
    return max(age + (resampled ? 1.0 : 0.0), 1.0);  // (1 at least: not seen this frame - 0 is only what is visible)
}
// What may go into the memory as scenery, once per rendered pixel (the memory is at the output's resolution, finer than
// the render grid: its checks of the pixels around - 32 reads - were made for each memory pixel 4 times over and more):
// the depth there, or -1 where it is not scenery - beside what is held, an object by the analysis, under the HUD, beside
// something clearly nearer (see cs_memory). grid: the render rect's size.
RWTexture2D<float> mv_u : register(u0);
// (mem_beside_nearer for cs_mem_vis: the nearness of the group's 8 x 8 rendered pixels and 2 more on every side, read and worked out
// once into the group's memory - each pixel read its 16 neighbours' depth and took their logarithm, up to 17 times per texel.
// Outside the frame -1e30, never nearer: skipped there as before)
groupshared float mv_near[12 * 12];
bool mv_beside_nearer(int2 r, int2 base, float here) {
    [unroll] for (int k = 0; k < 16; ++k) {
        const int2 l = r + kRetDirs[k & 7] * ((k >> 3) + 1) - base;
        if (mv_near[l.y * 12 + l.x] > here + 6.0) return true;
    }
    return false;
}
[numthreads(8, 8, 1)] void cs_mem_vis(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    const int2 base = int2(gid.xy) * 8 - 2;
    if (flags & 32) {
        for (uint t = gi; t < 144; t += 64) {
            const int2 q = base + int2(t % 12, t / 12);
            mv_near[t] = all(q >= 0) && all(q < int2(rect.zw)) ? mem_near(mem_depth_t.Load(int3(int2(rect.xy) + q, 0))) : -1e30;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= rect.zw)) return;
    const float2 s = (float2(id.xy) + 0.5) / float2(rect.zw);
    const float vz = mem_depth_t.Load(int3(rect.xy + id.xy, 0));
    const bool scenery = !((flags & 2) && mem_beside_held(s)) && !((flags & 4) && mem_object_t.Load(int3(rect.xy + id.xy, 0)).w > 0.5) &&
                         !((flags & 64) && mem_under_hud(s)) && !((flags & 32) && mv_beside_nearer(int2(id.xy), base, mem_near(vz)));
    // (flag 16384: held but still in the world - its depth + 2, which cs_memory takes in despite the mask. What moves on its
    // own or is carried in a way the camera does not explain - kind 1, or 2 - gives -2 - its depth: cs_memory forgets what it
    // remembered there at about that depth - a copy of it from when it stood still - and keeps what lies behind)
    if (flags & 16384) {
        const float k = mem_kind(s);
        if (scenery && mem_static_held(s)) { mv_u[id.xy] = vz + 2.0; return; }
        if ((k > 0.5 && k < 1.5) || (k > 1.5 && k < 2.1)) { mv_u[id.xy] = -2.0 - vz; return; }
    }
    mv_u[id.xy] = scenery ? vz : -1.0;
}
// What was remembered for this memory pixel, carried with the camera at its own depth (a short fixed-point search, as the
// warp does): its colour and age, its depth, where it lies now (off: see mem_off), and the previous memory's uv it came
// from. Flag 1024 (default): its colour sampled where it was, between pixels - no drift; a little softer with each game
// frame it is carried while hidden (the synthetic benchmark: lower error and fewer false edges than the old half-resolution
// memory everywhere but strafing at the frame's edge). Flag 512 (dev): the content whose own position is nearest - mem_off -
// with its offset carried on, never resampled (sharper, lowest error, but false edges when the camera moves sideways:
// content colliding at the memory's depth steps). Neither: the nearest pixel's, on its centre (drifts).
bool mem_carry(float2 s, float far, out float4 prev, out float d, out float2 off, out float2 from) {
    prev = 0; d = far; off = 0; from = 0;
    bool ok = true;
    uint2 pi = uint2(0, 0);
    [loop] for (int it = 0; it < 3 && ok; ++it) {
        const float4 p = mul(float4(s.x * 2 - 1, 1 - s.y * 2, d, 1), clip_to_prev);
        ok = p.w > 0;
        const float2 pu = (float2(p.x / p.w * 0.5 + 0.5, 0.5 - p.y / p.w * 0.5) + kMemMargin) / (1.0 + 2.0 * kMemMargin);
        ok = ok && all(pu >= 0) && all(pu < 1);
        pi = min(uint2(saturate(pu) * float2(grid)), grid - 1);
        from = pu;
        if (ok) d = mem_prevz_t.Load(int3(pi, 0)).x;
    }
    if (!ok) return false;
    if (flags & 512) {
        // (the content at pixel j lies at j + 0.5 + its offset: the one lying nearest where this pixel was, from, is the
        // one meant for here - and it lies as far off this pixel's centre now)
        const float2 at = from * float2(grid);
        const float2 o = mem_off(mem_prevz_t.Load(int3(pi, 0)).y);
        pi = uint2(clamp(int2(floor(at - o)), int2(0, 0), int2(grid) - 1));
        const float2 z = mem_prevz_t.Load(int3(pi, 0));
        d = z.x;
        off = clamp(float2(pi) + 0.5 + mem_off(z.y) - at, -1.0, 1.0);
    }
    prev = mem_prev_t.Load(int3(pi, 0));
    if (flags & 1024) {
        // (only from pixels that hold scenery, their weights renormalised: never-seen ones are black - sampled in with the
        // rest, the frontier of what is remembered darkened with each game frame it was carried, while its age was the
        // nearest pixel's: a black line along the frame's edges walking backwards, Cyberpunk capture 18)
        const float2 t = from * float2(grid) - 0.5;
        const int2 b = int2(floor(t));
        const float2 fr = t - float2(b);
        float3 sum = 0;
        float wsum = 0;
        [unroll] for (int k = 0; k < 4; ++k) {
            const float4 v = mem_prev_t.Load(int3(clamp(b + int2(k & 1, k >> 1), int2(0, 0), int2(grid) - 1), 0));
            const float w = ((k & 1) ? fr.x : 1.0 - fr.x) * ((k >> 1) ? fr.y : 1.0 - fr.y);
            if (v.a < kMemForget) { sum += v.rgb * w; wsum += w; }
        }
        if (wsum > 1e-4) prev.rgb = sum / wsum;
    }
    return true;
}
[numthreads(8, 8, 1)] void cs_memory(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    const float2 s = (float2(id.xy) + 0.5) / float2(grid) * (1.0 + 2.0 * kMemMargin) - kMemMargin;
    // (flag 4: and scenery by this frame's analysis - what is attached to the camera or moves on its own is not: a gun
    // kicked up by recoil, out of the mask for a few frames, went in at its own depth where nothing farther was remembered -
    // behind where the gun rests again, which the picture does not show, so nothing replaced it while the camera stood
    // still and the fill beside the gun showed pieces of it, RE Requiem; Leon's sleeve over the shoulder likewise)
    // (flag 256: those checks made once per rendered pixel by cs_mem_vis - t2 holds its result, the depth or -1)
    bool visible = all(s >= 0) && all(s <= 1) && mem_mask_t.Load(int3(min(uint2(s * float2(out_size)), out_size - 1), 0)) <= 0.5;
    float vz_here = 0.0;
    float mover_z = -1.0;  // (flag 16384: the depth of what moves here - see cs_mem_vis)
    if (flags & 256) {
        float pre = visible ? mem_depth_t.Load(int3(min(uint2(s * float2(rect.zw)), rect.zw - 1), 0)) : -1.0;
        if ((flags & 16384) && all(s >= 0) && all(s <= 1)) {
            const float v = mem_depth_t.Load(int3(min(uint2(s * float2(rect.zw)), rect.zw - 1), 0));
            if (v >= 2.0) pre = v - 2.0;  // (held but still in the world: in, despite the mask)
            if (v <= -2.0) { mover_z = -2.0 - v; pre = -1.0; }
        }
        visible = pre >= 0.0;
        vz_here = max(pre, 0.0);
    } else {
        visible = visible && !((flags & 2) && mem_beside_held(s)) &&
                  !((flags & 4) && mem_object_t.Load(int3(rect.xy + min(uint2(s * float2(rect.zw)), rect.zw - 1), 0)).w > 0.5) &&
                  !((flags & 64) && mem_under_hud(s));
        vz_here = visible ? mem_depth_t.Load(int3(rect.xy + min(uint2(s * float2(rect.zw)), rect.zw - 1), 0)) : 0.0;
        if (visible && (flags & 32) && mem_beside_nearer(s, vz_here)) visible = false;
    }
    const float far = (flags & 16) ? 0.0 : 1.0;
    if (visible) {
        const float vz = vz_here;
        // (what was remembered here, carried with the camera at its own depth: kept if clearly farther than what is
        // visible now - more than ~25% - and not too old)
        bool keep = false;
        float4 kept = 0;
        float kz = far;
        float2 koff = 0;
        if (flags & 1) {
            float4 prev;
            float d;
            float2 off, from;
            if (mem_carry(s, far, prev, d, off, from)) {
                const float age = mem_aged(prev.a, id.xy, from);
                // (flag 8192 - set_mem_front, development: never - what is visible always goes in. Kept, the memory held a
                // surface the camera had since moved behind something nearer: grass seen beside the beacon stayed under the
                // beacon once the camera circled on, and came back in the strip a turn uncovered beside the character -
                // where the beacon went on, Enshrouded capture 27)
                keep = !(flags & 8192) && age < kMemForget && mem_near(d) + 10.0 < mem_near(vz);
                kept = float4(prev.rgb, age); kz = d; koff = off;
            }
        }
        // (flag 2048: the scenery taken out from under a colour layer, kept unclamped for laying the layer back exactly - see
        // cs_layer_unblend: into the memory within range. Its 8-bit layer's rounding, grown under faint panels, carried and
        // shown again behind the gun: behind false edges +11% at 30 fps, the synthetic colour scenes)
        float3 seen_now = mem_frame_t.SampleLevel(ow_linear, s, 0).rgb;
        if (flags & 2048) seen_now = (flags & 32768) ? max(seen_now, 0.0) : saturate(seen_now);
        mem_u[id.xy] = keep ? kept : float4(seen_now, 0);
        memz_u[id.xy] = float2(keep ? kz : vz, mem_pack(keep ? koff : float2(0, 0)));
        return;
    }
    float4 v = float4(0, 0, 0, 255);
    float z = far;
    float2 voff = 0;
    if (flags & 1) {
        float4 prev;
        float d;
        float2 off, from;
        if (mem_carry(s, far, prev, d, off, from)) {
            const float age = mem_aged(prev.a, id.xy, from);
            // (flag 16384: not where it is a copy of what moves here now - remembered at about its depth, ~25%)
            const bool mover_copy = mover_z >= 0.0 && abs(mem_near(d) - mem_near(mover_z)) <= 10.0;
            // (flag 65536 - the layer of the frame before, set_mem_last: only what that frame saw itself)
            if (age < kMemForget && !mover_copy && (!(flags & 65536) || prev.a < 0.5)) { v = float4(prev.rgb, age); z = d; voff = off; }
        }
    }
    mem_u[id.xy] = v;
    memz_u[id.xy] = float2(z, mem_pack(voff));
}
// The light's change since the previous game frame, on what is seen in both: per cell of kMemRelightCell memory pixels a
// side, log(now / then) of the means per channel and the pixels it is from (u0, rgb, a). A light that moves with the
// camera - a flashlight - relights the scenery each frame; the memory kept what it hid lit as it was when last seen and
// gave it back in the strips the character and the gun uncovered: bright streaks along their wake on the dark wall,
// lasting long after - RE Requiem seq_2 (the user, 2026-10-30). Only where the same surface was seen then and is now -
// about the same depth (~25%, as cs_memory keeps) and seen the frame before (age 0).
// Same bindings as cs_memory; grid: the memory's size.
static const uint kMemRelightCell = 8;
RWTexture2D<float4> mr_u : register(u0);
bool mem_seen_now(float2 s, out float vz) {
    vz = 0;
    if (any(s < 0) || any(s > 1) || mem_mask_t.Load(int3(min(uint2(s * float2(out_size)), out_size - 1), 0)) > 0.5) return false;
    const float v = mem_depth_t.Load(int3((flags & 256) ? int2(0, 0) : int2(rect.xy), 0) + int3(min(uint2(s * float2(rect.zw)), rect.zw - 1), 0));
    if ((flags & 256) && v < 0.0) return false;  // (not scenery - see cs_mem_vis)
    vz = (flags & 256) && v >= 2.0 ? v - 2.0 : v;
    return true;
}
[numthreads(8, 8, 1)] void cs_mem_ratio(uint3 id : SV_DispatchThreadID) {
    const uint2 cells = (grid + kMemRelightCell - 1) / kMemRelightCell;
    if (any(id.xy >= cells)) return;
    const float far = (flags & 16) ? 0.0 : 1.0;
    float3 sum_now = 0, sum_then = 0;
    float n = 0;
    // (every other memory pixel each way: enough for a mean)
    [loop] for (uint j = 0; j < kMemRelightCell; j += 2)
        [loop] for (uint i = 0; i < kMemRelightCell; i += 2) {
            const uint2 cell = id.xy * kMemRelightCell + uint2(i, j);
            if (any(cell >= grid)) continue;
            const float2 s = (float2(cell) + 0.5) / float2(grid) * (1.0 + 2.0 * kMemMargin) - kMemMargin;
            float vz;
            if (!mem_seen_now(s, vz)) continue;
            float4 prev;
            float d;
            float2 off, from;
            if (!mem_carry(s, far, prev, d, off, from) || prev.a > 0.5 || abs(mem_near(d) - mem_near(vz)) > 10.0) continue;
            sum_now += max(mem_frame_t.SampleLevel(ow_linear, s, 0).rgb, 0.0);
            sum_then += max(prev.rgb, 0.0);
            n += 1.0;
        }
    // (the ratio of the means, not the mean of the ratios: per pixel, a textured surface carried a fraction of a pixel and
    // resampled read as a change of light - the memory behind objects relit at random, synthetic turn behind +10%, strafe
    // +10-60%. An offset of a thousandth of white: the ratio of near-black noise is no light's change)
    mr_u[id.xy] = float4(n > 0 ? log2((sum_now + 1e-3 * n) / (sum_then + 1e-3 * n)) : float3(0, 0, 0), n);
}
// What the memory holds out of sight, relit by the change cs_mem_ratio measured around it (t0; within two cells each way,
// nearer cells weighing more, by how much they saw): u0, the memory just written, in place. Where nothing around was seen
// in both frames, as it was.
Texture2D<float4> mr_t : register(t0);
RWTexture2D<float4> mrl_u : register(u0);
[numthreads(8, 8, 1)] void cs_mem_relight(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    float4 v = mrl_u[id.xy];
    if (v.a < 0.5 || v.a >= kMemForget) return;  // (seen now - or nothing)
    const uint2 cells = (grid + kMemRelightCell - 1) / kMemRelightCell;
    const float2 c = (float2(id.xy) + 0.5) / float(kMemRelightCell) - 0.5;
    float3 sum = 0;
    float wsum = 0;
    [unroll] for (int j = -2; j <= 3; ++j)
        [unroll] for (int i = -2; i <= 3; ++i) {
            const int2 q = int2(floor(c)) + int2(i, j);
            if (any(q < 0) || any(q >= int2(cells))) continue;
            const float4 r = mr_t.Load(int3(q, 0));
            if (r.a <= 0) continue;
            const float2 dq = float2(q) - c;
            const float w = exp(-dot(dq, dq) * 0.5) * r.a;
            sum += r.rgb * (w / r.a);
            wsum += w;
        }
    if (wsum <= 0) return;
    v.rgb *= exp2(sum / wsum);
    mrl_u[id.xy] = v;
}

// XPAR's own motion estimation, for games that give depth but no motion vectors (no DLSS or FSR: depth
// from ReShade). From the picture of this game frame and of the one before: for every pixel of a grid
// half the render grid's size, where that pixel was in the previous frame.
//  - Both pictures as brightness, in a pyramid of 5 levels (each half the one before; all in one texture,
//    level 0 at the origin and the others stacked to its right).
//  - Coarse to fine. At the coarsest level every pixel first tries whole-pixel displacements of its 5x5
//    window (fast turns: up to 12 px there, 384 px of the render grid). Then, level by level, the
//    displacement is refined (Lucas-Kanade, inverse-compositional: the brightness gradients of this frame,
//    one bilinear sample of the previous frame per window pixel, the window sharing one displacement),
//    with a 3x3 median after every level.
//  - A pixel's displacement counts as known (confident) where its window has detail in both directions
//    and the two frames agree there once matched; rain, water, flat sky and moving things do not.
// Motion vectors in uv to the previous frame (as a game's) go to the motion texture; the camera is
// estimated from the confident ones.
// grid: level 0 size; rect.x: level; rect.y: 1 = take the displacement from the coarser level (x2).
static const uint kFlowLevels = 5;
static const int kFlowWindow = 2;        // 5x5
static const float kFlowNoise = 1e-5;    // brightness gradient energy below which a window has no detail
static const float kFlowRatio = 0.8;     // left-over difference allowed per unit of detail
uint2 fl_size(uint k) { return max(grid >> k, uint2(1, 1)); }
uint2 fl_origin(uint k) {
    if (k == 0) return uint2(0, 0);
    uint y = 0;
    for (uint j = 1; j < k; ++j) y += fl_size(j).y;
    return uint2(grid.x, y);
}
float2 fl_atlas() { return float2(grid.x + fl_size(1).x, grid.y); }
// (flags bit 0: the picture is linear HDR - compressed so that dark and bright detail weigh alike)
float fl_tone(float3 c) {
    const float l = dot(max(c, 0), float3(0.299, 0.587, 0.114));
    return (flags & 1) ? sqrt(l / (1.0 + l)) : l;
}
Texture2D<float4> fl_color_t : register(t0);
RWTexture2D<float> fl_luma_u : register(u0);
// Level 0 from the picture (the part of it each pixel stands for, averaged: bilinear taps two source pixels apart), the
// coarser levels each from the 2x2 pixels of the level below, in the group's shared memory: one 16x16 group of level 0
// makes one pixel of level 4. (Each level from the picture itself read the whole picture once per level - up to 1024
// taps per pixel at the coarsest, a few threads holding up the pass: 0.7 ms at 4K. Where a level's span is a whole
// number of taps - the render grid half the output, as usual - the averages are the same.)
groupshared float fl_gs[256];
[numthreads(16, 16, 1)] void cs_flow_luma(uint3 id : SV_DispatchThreadID, uint3 gt : SV_GroupThreadID) {
    float v = 0;
    if (all(id.xy < grid)) {
        const float2 span = float2(out_size) / float2(grid);
        const int n = clamp(int(ceil(max(span.x, span.y) * 0.5)), 1, 32);
        [loop] for (int j = 0; j < n; ++j)
            [loop] for (int i = 0; i < n; ++i)
                v += fl_tone(fl_color_t.SampleLevel(ow_linear, (float2(id.xy) + (float2(i, j) + 0.5) / float(n)) * span / float2(out_size), 0).rgb);
        v /= float(n * n);
        fl_luma_u[id.xy] = v;
    }
    const uint g = gt.y * 16 + gt.x;
    fl_gs[g] = v;
    [unroll] for (uint k = 1; k < kFlowLevels; ++k) {
        GroupMemoryBarrierWithGroupSync();
        const uint h = 1u << (k - 1);
        const bool lead = all((gt.xy & ((h << 1) - 1)) == 0);
        float r = 0;
        if (lead) r = 0.25 * (fl_gs[g] + fl_gs[g + h] + fl_gs[g + h * 16] + fl_gs[g + h * 16 + h]);
        GroupMemoryBarrierWithGroupSync();
        if (lead) {
            fl_gs[g] = r;
            const uint2 q = id.xy >> k;
            if (all(q < fl_size(k))) fl_luma_u[fl_origin(k) + q] = r;
        }
    }
}
// Brightness and its gradients (x: brightness, y/z: central differences, 0 on a level's border).
Texture2D<float> fl_luma_t : register(t0);
RWTexture2D<float4> fl_feat_u : register(u0);
[numthreads(8, 8, 1)] void cs_flow_feat(uint3 id : SV_DispatchThreadID) {
    uint k = 0;
    int2 p = int2(id.xy);
    if (id.x >= grid.x) {
        bool found = false;
        for (uint j = 1; j < kFlowLevels && !found; ++j) {
            const uint2 o = fl_origin(j), s = fl_size(j);
            if (all(id.xy >= o) && all(id.xy < o + s)) { k = j; p = int2(id.xy - o); found = true; }
        }
        if (!found) return;
    } else if (id.y >= grid.y) return;
    const int2 o = int2(fl_origin(k)), last = int2(fl_size(k)) - 1;
    const float gx = (p.x > 0 && p.x < last.x) ? 0.5 * (fl_luma_t.Load(int3(o + p + int2(1, 0), 0)) - fl_luma_t.Load(int3(o + p - int2(1, 0), 0))) : 0.0;
    const float gy = (p.y > 0 && p.y < last.y) ? 0.5 * (fl_luma_t.Load(int3(o + p + int2(0, 1), 0)) - fl_luma_t.Load(int3(o + p - int2(0, 1), 0))) : 0.0;
    fl_feat_u[id.xy] = float4(fl_luma_t.Load(int3(o + p, 0)), gx, gy, 0);
}
Texture2D<float4> fl_feat_t : register(t0);   // this frame: brightness and gradients
Texture2D<float> fl_prev_t : register(t1);    // the previous frame's brightness
Texture2D<float4> fl_flow_t : register(t2);   // displacement so far (px of its level), z: confident
Texture2D<float4> fl_ui_t : register(t3);     // (flag 4: the game's HUD layer - its coverage in x with flag 8, else in w)
RWTexture2D<float4> fl_flow_u : register(u0);
// (flag 4, the confidence pass: not where the game's HUD layer covers the window - anything over 2%, faint panels too.
// Still on the screen while the scenery moves under it, the HUD made the windows over it match standing still: the scenery
// under a faint panel seemed to stop and the masks and the camera estimate took it at its word - so faint panels were
// held in games without motion vectors (synthetic, estimated motion: +21% with them seen through). Unknown, those pixels
// take their motion from the scenery around them, as flat walls and sky do - see cs_flow_fill)
bool fl_under_hud(int2 p, int2 size) {
    [unroll] for (int j = 0; j < 9; ++j) {
        const float2 q = (float2(p) + 0.5 + float2(j % 3 - 1, j / 3 - 1) * float(kFlowWindow)) / float2(size);
        const float4 v = fl_ui_t.SampleLevel(ow_linear, saturate(q), 0);
        if (((flags & 8) ? v.x : v.w) > 0.02) return true;
    }
    return false;
}
// The previous frame's brightness at a position of level k (pixel centres at +0.5), clamped to the level.
float fl_prev(uint k, float2 pos) {
    const float2 s = float2(fl_size(k));
    return fl_prev_t.SampleLevel(ow_linear, (float2(fl_origin(k)) + clamp(pos, 0.5, s - 0.5)) / fl_atlas(), 0);
}
[numthreads(8, 8, 1)] void cs_flow_search(uint3 id : SV_DispatchThreadID) {
    const uint k = rect.x;
    const int2 size = int2(fl_size(k)), o = int2(fl_origin(k));
    if (any(int2(id.xy) >= size)) return;
    float c[25];
    [unroll] for (int j = 0; j < 25; ++j)
        c[j] = fl_feat_t.Load(int3(o + clamp(int2(id.xy) + int2(j % 5 - 2, j / 5 - 2), int2(0, 0), size - 1), 0)).x;
    const int reach = int(rect.z);
    float best = 1e9;
    int2 shift = int2(0, 0);
    [loop] for (int sy = -reach; sy <= reach; ++sy)
        [loop] for (int sx = -reach; sx <= reach; ++sx) {
            float e = 1e-4 * float(abs(sx) + abs(sy)) * 25.0;  // (equal matches: the smaller displacement)
            [unroll] for (int j = 0; j < 25; ++j) {
                const int2 q = clamp(clamp(int2(id.xy) + int2(j % 5 - 2, j / 5 - 2), int2(0, 0), size - 1) + int2(sx, sy), int2(0, 0), size - 1);
                e += abs(c[j] - fl_prev_t.Load(int3(o + q, 0)));
            }
            if (e < best) { best = e; shift = int2(sx, sy); }
        }
    fl_flow_u[id.xy] = float4(shift, 0, 0);
}
// ...the same search, a group per pixel (the coarsest level, reach 12: 625 shifts). One thread a pixel left most of the GPU
// idle - ~500 pixels at a 960x540 render, 8 groups - each thread through all 625 shifts in turn: 0.77 ms a game frame,
// the costliest pass of XPAR's own motion estimate. Here the 64 threads take every 64th shift each, and the group keeps the
// smallest error, the earlier shift on a tie: each shift's error summed as above, in the same order - the same result.
groupshared float fs_err[64];
groupshared int fs_at[64];
[numthreads(64, 1, 1)] void cs_flow_search_par(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    const uint k = rect.x;
    const int2 size = int2(fl_size(k)), o = int2(fl_origin(k));
    const int2 p = int2(gid.xy);  // (one group per pixel of the level: always inside it)
    float c[25];
    [unroll] for (int j = 0; j < 25; ++j)
        c[j] = fl_feat_t.Load(int3(o + clamp(p + int2(j % 5 - 2, j / 5 - 2), int2(0, 0), size - 1), 0)).x;
    const int reach = int(rect.z), side = 2 * reach + 1;
    float best = 1e9;
    int at = 0x7fffffff;
    [loop] for (int i = int(gi); i < side * side; i += 64) {
        const int sx = i % side - reach, sy = i / side - reach;
        float e = 1e-4 * float(abs(sx) + abs(sy)) * 25.0;  // (equal matches: the smaller displacement)
        [unroll] for (int j2 = 0; j2 < 25; ++j2) {
            const int2 q = clamp(clamp(p + int2(j2 % 5 - 2, j2 / 5 - 2), int2(0, 0), size - 1) + int2(sx, sy), int2(0, 0), size - 1);
            e += abs(c[j2] - fl_prev_t.Load(int3(o + q, 0)));
        }
        if (e < best) { best = e; at = i; }
    }
    fs_err[gi] = best; fs_at[gi] = at;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32; s > 0; s >>= 1) {
        if (gi < s) {
            const float e2 = fs_err[gi + s];
            const int a2 = fs_at[gi + s];
            if (e2 < fs_err[gi] || (e2 == fs_err[gi] && a2 < fs_at[gi])) { fs_err[gi] = e2; fs_at[gi] = a2; }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) {
        const int a = fs_at[0];
        fl_flow_u[p] = float4(a == 0x7fffffff ? int2(0, 0) : int2(a % side - reach, a / side - reach), 0, 0);
    }
}
// One refinement of a pixel's displacement; z of the result: confident (written by the last pass, flags bit 1).
[numthreads(8, 8, 1)] void cs_flow_lk(uint3 id : SV_DispatchThreadID) {
    const uint k = rect.x;
    const int2 size = int2(fl_size(k)), o = int2(fl_origin(k));
    if (any(int2(id.xy) >= size)) return;
    float2 u;
    if (rect.y) {
        uint tw, th;
        fl_flow_t.GetDimensions(tw, th);
        const float2 coarse = float2(fl_size(k + 1));
        u = 2.0 * fl_flow_t.SampleLevel(ow_linear, clamp((float2(id.xy) + 0.5) / float2(size) * coarse, 0.5, coarse - 0.5) / float2(tw, th), 0).xy;
    } else {
        u = fl_flow_t.Load(int3(id.xy, 0)).xy;
    }
    // (flag 32, development - set_flow_stop: a level below the last one refined takes the coarser level's displacements as they are)
    if (flags & 32) { fl_flow_u[id.xy] = float4(u, 0, 0); return; }
    float sxx = 0, sxy = 0, syy = 0, bx = 0, by = 0, rr = 0;
    [loop] for (int dy = -kFlowWindow; dy <= kFlowWindow; ++dy)
        [loop] for (int dx = -kFlowWindow; dx <= kFlowWindow; ++dx) {
            const int2 q = clamp(int2(id.xy) + int2(dx, dy), int2(0, 0), size - 1);
            const float3 f = fl_feat_t.Load(int3(o + q, 0)).xyz;
            const float d = f.x - fl_prev(k, float2(q) + 0.5 + u);
            sxx += f.y * f.y; sxy += f.y * f.z; syy += f.z * f.z;
            bx += f.y * d; by += f.z * d; rr += d * d;
        }
    const float n = float((2 * kFlowWindow + 1) * (2 * kFlowWindow + 1));
    sxx /= n; sxy /= n; syy /= n; bx /= n; by /= n; rr /= n;
    if (flags & 2) {
        // Confident: detail in both directions (the smaller eigenvalue of the window's gradient matrix) and
        // little left between the two frames once matched.
        const float tr = sxx + syy;
        const float lmin = 0.5 * (tr - sqrt(max(tr * tr - 4.0 * (sxx * syy - sxy * sxy), 0.0)));
        const bool known = lmin > kFlowNoise && rr < kFlowRatio * lmin + kFlowNoise && !((flags & 4) && fl_under_hud(int2(id.xy), size));
        fl_flow_u[id.xy] = float4(u, known ? 1.0 : 0.0, 0);
        return;
    }
    const float lam = 1e-7;
    const float det = (sxx + lam) * (syy + lam) - sxy * sxy;
    float2 du = float2((syy + lam) * bx - sxy * by, (sxx + lam) * by - sxy * bx) / det;
    du *= min(1.0, threshold / max(length(du), 1e-9));  // (at most `threshold` px per refinement)
    fl_flow_u[id.xy] = float4(u + du, 0, 0);
}
[numthreads(8, 8, 1)] void cs_flow_median(uint3 id : SV_DispatchThreadID) {
    const int2 size = int2(fl_size(rect.x));
    if (any(int2(id.xy) >= size)) return;
    float2 v[9];
    [unroll] for (int j = 0; j < 9; ++j) v[j] = fl_flow_t.Load(int3(clamp(int2(id.xy) + int2(j % 3 - 1, j / 3 - 1), int2(0, 0), size - 1), 0)).xy;
    // (a sorting network for the median of 9, per component)
#define FL_SORT(a, b) { const float2 lo = min(v[a], v[b]); v[b] = max(v[a], v[b]); v[a] = lo; }
    FL_SORT(1, 2) FL_SORT(4, 5) FL_SORT(7, 8) FL_SORT(0, 1) FL_SORT(3, 4) FL_SORT(6, 7) FL_SORT(1, 2) FL_SORT(4, 5) FL_SORT(7, 8)
    FL_SORT(0, 3) FL_SORT(5, 8) FL_SORT(4, 7) FL_SORT(3, 6) FL_SORT(1, 4) FL_SORT(2, 5) FL_SORT(4, 7) FL_SORT(4, 2) FL_SORT(6, 4) FL_SORT(4, 2)
#undef FL_SORT
    fl_flow_u[id.xy] = float4(v[4], 0, 0);
}
// Where nothing is known (flat sand, sky, a plain wall) the displacement found is a guess, and the masks
// would take it at its word: ground that seems to stand still while the camera turns counts as attached
// to the camera. Those pixels take the displacement of the known ones around them instead: the known
// displacements are averaged down a pyramid (levels laid out like the brightness pyramid, in the
// displacement textures; z: how much of a pixel is known), and on the way back up every pixel that knows
// nothing takes the coarser level's. Displacements stay in level-0 px at every level.
// During a turn the side of the picture that has just come into view has no previous position at all,
// yet something there always matches something: once the pyramid's top says how the picture moved as a
// whole, a pixel that would have come from outside the previous picture is not known after all (mode 3),
// and the pyramid is built again without those.
// rect.x: the level written; rect.y: 0 average the level above it, 1 copy, 2 own where known, else from
// the coarser level, 3 level 0 without what came from outside (rect.z: the top level).
[numthreads(8, 8, 1)] void cs_flow_fill(uint3 id : SV_DispatchThreadID) {
    const uint k = rect.x;
    const int2 size = int2(fl_size(k)), o = int2(fl_origin(k));
    if (any(int2(id.xy) >= size)) return;
    float4 r = 0;
    if (rect.y == 0) {
        const int2 fs = int2(fl_size(k - 1)), fo = int2(fl_origin(k - 1));
        float3 sum = 0;
        [unroll] for (int j = 0; j < 4; ++j) {
            const float4 v = fl_flow_t.Load(int3(fo + min(int2(id.xy) * 2 + int2(j & 1, j >> 1), fs - 1), 0));
            sum += float3(v.xy * v.z, v.z);
        }
        if (sum.z > 0) r = float4(sum.xy / sum.z, sum.z * 0.25, 0);
    } else if (rect.y == 1) {
        r = fl_flow_t.Load(int3(o + int2(id.xy), 0));
    } else if (rect.y == 3) {
        r = fl_flow_t.Load(int3(id.xy, 0));
        const int2 ts = int2(fl_size(rect.z)), to = int2(fl_origin(rect.z));
        float3 whole = 0;
        [loop] for (int y = 0; y < ts.y; ++y)
            [loop] for (int x = 0; x < ts.x; ++x) {
                const float4 v = fl_flow_t.Load(int3(to + int2(x, y), 0));
                whole += float3(v.xy * v.z, v.z);
            }
        if (whole.z > 0) {
            const float2 from = float2(id.xy) + 0.5 + whole.xy / whole.z;
            if (any(from < 0.0) || any(from > float2(size))) r.z = 0;
        }
    } else {
        r = fl_flow_t.Load(int3(o + int2(id.xy), 0));
        if (r.z <= 0) {
            uint tw, th;
            fl_flow_t.GetDimensions(tw, th);
            const float2 cs = float2(fl_size(k + 1));
            const float2 at = float2(fl_origin(k + 1)) + clamp((float2(id.xy) + 0.5) / float2(size) * cs, 0.5, cs - 0.5);
            r = float4(fl_flow_t.SampleLevel(ow_linear, at / float2(tw, th), 0).xy, 0, 0);
        }
    }
    fl_flow_u[o + int2(id.xy)] = r;
}
// The motion texture (mv_size: its size, the render grid): uv to the previous frame. flags bit 2: no
// previous frame yet - no motion.
// flags bit 16: the game's vectors drawn only on what moves on its own (t3, its channels x and y as they come; clip_to_prev[0].xy:
// the value where nothing is drawn, mv_scale: its units in px of this grid). Where it drew, its own; elsewhere this, in its units. And
// what it drew counts as known (u1: level 0 of the confident displacements, z) - where XPAR's own is not trusted, a character's
// motion would not be seen as its own (cs_analyze), nor sampled for the camera.
RWTexture2D<float2> fl_motion_u : register(u0);
Texture2D<float2> fl_game_t : register(t3);
RWTexture2D<float4> fl_known_u : register(u1);
bool fl_drawn(uint2 p) {
    const float2 v = fl_game_t.Load(int3(p, 0)), clear = f16tof32(f32tof16(clip_to_prev[0].xy));  // (as the half floats hold it)
    return any(v != clear);
}
[numthreads(8, 8, 1)] void cs_flow_motion(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size)) return;
    float2 m = 0;
    if (!(flags & 4)) {
        uint tw, th;
        fl_flow_t.GetDimensions(tw, th);
        const float2 g = float2(grid);
        m = fl_flow_t.SampleLevel(ow_linear, clamp((float2(id.xy) + 0.5) / float2(mv_size) * g, 0.5, g - 0.5) / float2(tw, th), 0).xy / g;
    }
    if (flags & 16) {
        const bool drawn = fl_drawn(id.xy);
        fl_motion_u[id.xy] = drawn ? fl_game_t.Load(int3(id.xy, 0)) : m * float2(mv_size) / mv_scale;
        // (each pixel of level 0 once: by the thread at its first full pixel - known if any of its four was drawn)
        if (all((id.xy & 1) == 0)) {
            const uint2 q = id.xy / 2;
            if (all(q < grid)) {
                bool any_drawn = drawn;
                [unroll] for (uint k = 1; k < 4; ++k) {
                    const uint2 p = id.xy + uint2(k & 1, k >> 1);
                    any_drawn = any_drawn || (all(p < mv_size) && fl_drawn(p));
                }
                if (any_drawn) { float4 f = fl_known_u[q]; f.z = 1; fl_known_u[q] = f; }
            }
        }
        return;
    }
    fl_motion_u[id.xy] = m;
}
// The scenery's motion where the game drew none (its clear value: alpha, threshold), from depth and the camera found - as cs_analyze takes the camera's:
// what does not move on its own moves by that alone. mv_scale: raw -> uv, the analysis'. (Behind the camera a frame ago: left as estimated)
Texture2D<float> cf_depth_t : register(t0);
Texture2D<float2> cf_game_t : register(t1);
Texture2D<float4> cf_known_t : register(t2);  // (flag 2: XPAR's own estimate's displacements, level 0 - z: confident)
RWTexture2D<float2> cf_motion_u : register(u0);
[numthreads(8, 8, 1)] void cs_camera_fill(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= mv_size) || any(id.xy < rect.xy) || any(id.xy >= rect.xy + rect.zw)) return;
    if (!(flags & 1) && any(cf_game_t.Load(int3(id.xy, 0)) != f16tof32(f32tof16(float2(alpha, threshold))))) return;
    const float2 uv = (float2(id.xy - rect.xy) + 0.5) / float2(rect.zw);
    const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, cf_depth_t.Load(int3(id.xy, 0)), 1), clip_to_prev);
    if (prev.w <= 0) return;
    const float2 cam = (float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv) / mv_scale;
    // (flag 1, development - set_camera_scenery: no game vectors, the motion here is XPAR's own estimate, filled. It stays where it
    // differs from the camera's by more than its own resolution - one pixel of its grid, two of the render grid: that pixel
    // moves on its own. Elsewhere the camera's, exact at the render grid)
    if (flags & 1) {
        const float2 d = (cf_motion_u[id.xy] - cam) * mv_scale * float2(rect.zw);
        // (flag 2: only where the estimate is confident - a guess filled in from around it, flat insides included, takes the camera's)
        const bool sure = !(flags & 2) || cf_known_t.Load(int3(min(id.xy / 2, out_size - 1), 0)).z > 0;
        if (sure && dot(d, d) > threshold) return;  // (threshold: the gate in render px, squared - 4 = 2 px)
    }
    cf_motion_u[id.xy] = cam;
}

// The character from the game's stencil (StencilMask=1, development - Renderer::stencil_character). The stencil comes as R8 (value / 255);
// the values taken as characters' are bits in wmat (16 a number, as its value: bits as a float's could be flushed as denormals), wproj the
// projection's depth terms; wh0.y 1: last frame's mask (kPStenMask) is this one's predecessor.
// Games mark what is drawn in their stencil - Requiem: 1 clothes and gear, 3 skin, every character alike (its enemies too). The marks give
// the characters' outlines; which of them is the player's comes from the analysis (attached to the camera, while it turns) or, still,
// from the frame before (its mask moved along the motion vectors).
Texture2D<float> sc_stencil_t : register(t0);
Texture2D<float4> sc_b_t : register(t1);       // (hist: the analysis' pixels; cells, apply: depth, .x)
Texture2D<float4> sc_c_t : register(t2);       // (cells: the analysis' pixels; apply, count: the cells; flood: unused)
Texture2D<float2> sc_motion_t : register(t3);  // (cells: the motion vectors)
Texture2D<float> sc_prev_t : register(t4);     // (cells: last frame's mask)
Texture2D<float4> sc_flood_t : register(t5);   // (flood, grow: the cells / half grid before this step; grow init: the analysis' pixels; apply: the half grid)
RWStructuredBuffer<uint> sc_hist_u : register(u0);
RWTexture2D<float4> sc_out_u : register(u0);
RWTexture2D<float> sc_mask_u : register(u1);
RWStructuredBuffer<uint> sc_sums_u : register(u1);  // (cells: the histogram's sums - [513] attached, [514] all)
uint sc_value(int2 p) { return uint(round(sc_stencil_t.Load(int3(p, 0)) * 255.0)); }
static const float kStenCarried = 1048576.0;  // (a start's label: carried over from last frame's mask only - see cs_sten_prune)
bool sc_marked(uint v) { const uint word = v >> 4; return ((uint(wmat[word >> 2][word & 3]) >> (v & 15)) & 1u) != 0; }
groupshared uint sc_gs_n[256], sc_gs_a[256], sc_gs_r, sc_gs_att, sc_gs_scen, sc_gs_inf, sc_gs_prev, sc_gs_near, sc_gs_far;
[numthreads(64, 1, 1)] void cs_sten_clear(uint3 id : SV_DispatchThreadID) {
    if (id.x < 520) sc_hist_u[id.x] = 0;
}
// Each value's pixels, and those of them the analysis found attached to the camera (w 2): [0, 256) all, [256, 512) attached.
[numthreads(16, 16, 1)] void cs_sten_hist(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    sc_gs_n[gi] = 0; sc_gs_a[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy >= rect.xy) && all(id.xy < rect.xy + rect.zw)) {
        const uint v = sc_value(int2(id.xy));
        InterlockedAdd(sc_gs_n[v], 1);
        if (sc_b_t.Load(int3(id.xy, 0)).w > 1.5) InterlockedAdd(sc_gs_a[v], 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (sc_gs_n[gi]) { InterlockedAdd(sc_hist_u[gi], sc_gs_n[gi]); InterlockedAdd(sc_hist_u[514], sc_gs_n[gi]); }
    if (sc_gs_a[gi]) { InterlockedAdd(sc_hist_u[256 + gi], sc_gs_a[gi]); InterlockedAdd(sc_hist_u[513], sc_gs_a[gi]); }
}
// Per 8x8 cell (x): -1 no marked pixel, 0 marked, 1 the player's to start from - three quarters of its marked pixels attached by the
// analysis, or (wh0.y) where last frame's mask was (along the motion vectors) - unless the camera turns and the analysis finds at most a
// quarter of them attached: it follows the scenery, not the camera. (y, z: the nearest and farthest marked pixels' view distances; w: the
// start's label - the cell's index + 1, kStenCarried more where it starts only from last frame's mask: see cs_sten_prune)
[numthreads(8, 8, 1)] void cs_sten_cells(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 gid : SV_GroupID) {
    if (gi == 0) { sc_gs_r = 0; sc_gs_att = 0; sc_gs_scen = 0; sc_gs_inf = 0; sc_gs_prev = 0; sc_gs_near = 0x7f7fffff; sc_gs_far = 0; }
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy >= rect.xy) && all(id.xy < rect.xy + rect.zw) && sc_marked(sc_value(int2(id.xy)))) {
        InterlockedAdd(sc_gs_r, 1);
        if (sc_c_t.Load(int3(id.xy, 0)).w > 1.5) InterlockedAdd(sc_gs_att, 1);
        // (the game's motion vector against the camera's alone - where the pixel would be from its distance and the camera's move - and
        // against staying in place on the screen, carried with the camera: nearer the first, it follows the scenery. Only where the
        // camera's move shifts it a pixel or more: under that the vectors can not tell the two apart - a stopgap)
        if (flags & 1) {
            const float2 uv0 = (float2(id.xy - rect.xy) + 0.5) / float2(rect.zw);
            const float4 pv = mul(float4(uv0.x * 2 - 1, 1 - uv0.y * 2, sc_b_t.Load(int3(id.xy, 0)).x, 1), clip_to_prev);
            if (pv.w > 0) {
                const float2 px = float2(rect.zw);
                const float2 cam = float2(pv.x / pv.w * 0.5 + 0.5, 0.5 - pv.y / pv.w * 0.5);
                const float2 game = uv0 + sc_motion_t.Load(int3(min(id.xy, mv_size - 1), 0)) * mv_scale;
                if (length((cam - uv0) * px) >= 1.0) {
                    InterlockedAdd(sc_gs_inf, 1);
                    if (length((game - cam) * px) < length((game - uv0) * px)) InterlockedAdd(sc_gs_scen, 1);
                }
            }
        }
        const float w = view_w(sc_b_t.Load(int3(id.xy, 0)).x);
        if (w > 0) { InterlockedMin(sc_gs_near, asuint(w)); InterlockedMax(sc_gs_far, asuint(w)); }
        if (wh0.y > 0.5) {
            float2 uv = (float2(id.xy - rect.xy) + 0.5) / float2(rect.zw);
            if (flags & 1) uv += sc_motion_t.Load(int3(min(id.xy, mv_size - 1), 0)) * mv_scale;
            const int2 q = int2(rect.xy) + int2(floor(uv * float2(rect.zw)));
            if (all(q >= int2(rect.xy)) && all(q < int2(rect.xy + rect.zw)) && sc_prev_t.Load(int3(q, 0)) > 0.5) InterlockedAdd(sc_gs_prev, 1);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi != 0 || any(gid.xy >= out_size)) return;
    const uint r = sc_gs_r;
    float state = -1;
    if (r > 0 && sc_gs_near != 0x7f7fffff) {
        // (the camera turns: the analysis finds 0.2% of the picture attached this frame - a stopgap. Not the frames before it: read back
        // late, a turn just stopped vetoed every cell, and the player was lost on each stop)
        const bool turning = float(sc_sums_u[513]) >= 0.002 * float(max(sc_sums_u[514], 1u));
        const bool attached = 4 * sc_gs_att >= 3 * r, before = 4 * sc_gs_prev >= 3 * r, scenery = turning && 4 * sc_gs_att <= r;
        state = attached || (before && !scenery) ? 1 : 0;
        // (nor spread into where the camera's move tells - half of its marked pixels or more - and three quarters of those follow the
        // scenery: the dead enemies on the floor beside the player, at its distance and touching it on the screen, were joined to it
        // frame after frame - and a body in a tank behind its head through them. The analysis' own verdict - not attached, not moving on
        // its own - took the player himself for scenery in small turns and dropped him)
        if (state < 0.5 && 2 * sc_gs_inf >= r && 4 * sc_gs_scen >= 3 * sc_gs_inf) state = -1;
    }
    const float label = state > 0.5 ? float(gid.y * out_size.x + gid.x + 1) + (sc_gs_att * 4 >= 3 * r ? 0.0 : kStenCarried) : 0.0;
    sc_out_u[gid.xy] = state > -0.5 ? float4(state, asfloat(sc_gs_near), asfloat(sc_gs_far), label) : float4(-1, 0, 0, 0);
}
// One step of the player's cells spreading over the marked ones next to them at their distance: where their distances meet (within 15%: a
// gap in depth - an enemy in front of or behind the player - stops it). Ranges, not the nearest points: a back seen at a slant close to
// the camera changed more than 15% from cell to cell, and the spread stopped in a straight line across it.
static const int2 kStenDirs[8] = {int2(-1, -1), int2(0, -1), int2(1, -1), int2(-1, 0), int2(1, 0), int2(-1, 1), int2(0, 1), int2(1, 1)};
bool sc_joined(float4 a, float4 b) { return b.x > 0.5 && b.y <= 1.15 * a.z && a.y <= 1.15 * b.z; }
// (each group spreads within its 16x16 cells until nothing changes - 32 rounds at most; across groups one cell a pass: a character
// crossing the picture in a few passes - one cell a pass, 46 of them did not reach a back's far side)
groupshared float4 sc_gs_cell[18 * 18];
groupshared uint sc_gs_changed;
[numthreads(16, 16, 1)] void cs_sten_flood(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    for (uint k = gi; k < 18 * 18; k += 256) {
        const int2 q = int2(gid.xy) * 16 + int2(k % 18, k / 18) - 1;
        sc_gs_cell[k] = all(q >= 0) && all(q < int2(out_size)) ? sc_flood_t.Load(int3(q, 0)) : float4(-1, 0, 0, 0);
    }
    const uint at = (gt.y + 1) * 18 + gt.x + 1;
    [loop] for (int round = 0; round < 32; ++round) {
        if (gi == 0) sc_gs_changed = 0;
        GroupMemoryBarrierWithGroupSync();
        float4 v = sc_gs_cell[at];
        // (the smallest label of the player's cells it joins: one label for each piece - see cs_sten_prune)
        float best = v.x > 0.5 ? v.w : 0;
        if (v.x > -0.5)
            [unroll] for (int d = 0; d < 8; ++d) {
                const float4 n = sc_gs_cell[at + kStenDirs[d].y * 18 + kStenDirs[d].x];
                if (sc_joined(v, n) && n.w > 0 && (best <= 0 || n.w < best)) best = n.w;
            }
        const bool now = best > 0 && (v.x < 0.5 || best < v.w);
        GroupMemoryBarrierWithGroupSync();
        if (now) { v.x = 1; v.w = best; sc_gs_cell[at] = v; sc_gs_changed = 1; }
        GroupMemoryBarrierWithGroupSync();
        const bool more = sc_gs_changed != 0;
        GroupMemoryBarrierWithGroupSync();
        if (!more) break;
    }
    const int2 p = int2(gid.xy) * 16 + int2(gt.xy);
    if (all(p < int2(out_size))) sc_out_u[p] = sc_gs_cell[at];
}
// The player's pieces (cells joined by the spread, one label each): what last frame's mask alone starts is kept only joined to a start the
// analysis finds attached this frame - or, where there is none (the camera still: nothing found attached anywhere), the biggest piece. A
// piece carried over by itself is something that was joined to the player and no longer is: an enemy's arm that touched the player in a
// grab stayed where the player had been, carried from mask to mask, while the player walked on. sc_comp_u: [0] the biggest carried
// piece's cells, [1] a piece started this frame, [2 + i] the cells of the piece labelled i + 1.
RWStructuredBuffer<uint> sc_comp_u : register(u1);
uint sc_piece(float label) { return uint(label >= kStenCarried ? label - kStenCarried : label) - 1; }
[numthreads(64, 1, 1)] void cs_sten_comp_clear(uint3 id : SV_DispatchThreadID) {
    if (id.x < out_size.x * out_size.y + 2) sc_comp_u[id.x] = 0;
}
[numthreads(8, 8, 1)] void cs_sten_comp_count(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float4 v = sc_c_t.Load(int3(id.xy, 0));
    if (v.x < 0.5 || v.w <= 0) return;
    uint ignored;
    InterlockedAdd(sc_comp_u[2 + sc_piece(v.w)], 1, ignored);
    if (v.w < kStenCarried) InterlockedOr(sc_comp_u[1], 1, ignored);
}
[numthreads(8, 8, 1)] void cs_sten_comp_max(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float4 v = sc_c_t.Load(int3(id.xy, 0));
    if (v.x < 0.5 || v.w < kStenCarried) return;
    uint ignored;
    InterlockedMax(sc_comp_u[0], sc_comp_u[2 + sc_piece(v.w)], ignored);
}
[numthreads(8, 8, 1)] void cs_sten_prune(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    float4 v = sc_out_u[id.xy];
    if (v.x < 0.5 || v.w < kStenCarried) return;
    if (sc_comp_u[1] == 0 && sc_comp_u[2 + sc_piece(v.w)] >= sc_comp_u[0]) return;
    v.x = 0; v.w = 0;
    sc_out_u[id.xy] = v;
}
// The fringe the game draws over the picture without depth, stencil or motion of its own - Requiem's hair: thin strands blended over
// what is behind, 5-20 px around the head, in every buffer the scenery behind them. Held, the head stood while they slid off with the
// scenery. Only the picture tells them apart: grown from the player's pixels (cs_sten_fringe) over those whose colour stayed in place on
// the screen (now against the frame before at the same spot) clearly better - half the difference or less - than it followed the
// scenery's motion there (against the frame before where the motion vector says it was). Where the scenery's motion is under a pixel the
// two can not be told apart: last frame's verdict stands (wh1.y 1: there is one). Stopgaps: the half; within 3 cells of the player's.
Texture2D<float4> sf_colour_t : register(t6);       // (cs_sten_luma: the game's picture)
Texture2D<float> sf_luma_now_t : register(t7);      // (cs_sten_elig: the picture's brightness at the render grid, this frame...)
Texture2D<float> sf_luma_prev_t : register(t8);     // (...and the frame before)
Texture2D<float> sf_fringe_prev_t : register(t9);   // (cs_sten_elig: last frame's fringe)
Texture2D<float> sf_elig_t : register(t10);         // (cs_sten_fringe: which pixels the fringe may take)
Texture2D<float> sf_fringe_t : register(t11);       // (cs_sten_fringe_apply: this frame's fringe)
RWTexture2D<float> sf_out_u : register(u0);
[numthreads(8, 8, 1)] void cs_sten_luma(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    uint cw_, ch_;
    sf_colour_t.GetDimensions(cw_, ch_);
    const float2 uv = (float2(id.xy) + 0.5) / float2(grid);
    const int2 q = min(int2(uv * float2(cw_, ch_)), int2(cw_, ch_) - 1);
    sf_out_u[id.xy] = dot(max(sf_colour_t.Load(int3(q, 0)).rgb, 0), float3(0.299, 0.587, 0.114));
}
groupshared uint sf_gs_near;
[numthreads(8, 8, 1)] void cs_sten_elig(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 gid : SV_GroupID) {
    if (gi == 0) {
        uint cw_, ch_;
        sc_c_t.GetDimensions(cw_, ch_);
        uint near = 0;
        for (int y = -3; y <= 3 && !near; ++y)
            for (int x = -3; x <= 3 && !near; ++x) {
                const int2 q = int2(gid.xy) + int2(x, y);
                if (all(q >= 0) && all(q < int2(cw_, ch_)) && sc_c_t.Load(int3(q, 0)).x > 0.5) near = 1;
            }
        sf_gs_near = near;
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(id.xy >= grid)) return;
    float e = 0;
    if (sf_gs_near && sc_prev_t.Load(int3(id.xy, 0)) < 0.5) {
        const float2 shift = (flags & 1) ? sc_motion_t.Load(int3(min(id.xy, mv_size - 1), 0)) * mv_scale * float2(grid) : float2(0, 0);
        if (length(shift) >= 1.0) {
            float stay = 0, scenery = 0;
            [unroll] for (int y = -1; y <= 1; ++y)
                [unroll] for (int x = -1; x <= 1; ++x) {
                    const int2 a = clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(grid) - 1);
                    const int2 b = clamp(int2(round(float2(a) + shift)), int2(0, 0), int2(grid) - 1);
                    const float n = sf_luma_now_t.Load(int3(a, 0));
                    stay += abs(n - sf_luma_prev_t.Load(int3(a, 0)));
                    scenery += abs(n - sf_luma_prev_t.Load(int3(b, 0)));
                }
            e = stay <= 0.5 * scenery && scenery > 0 ? 1 : 0;
        } else {
            e = wh1.y > 0.5 && sf_fringe_prev_t.Load(int3(id.xy, 0)) > 0.5 ? 1 : 0;
        }
    }
    sf_out_u[id.xy] = e;
}
// (each group of 16x16 grows over a window 16 px wider each way: a fringe pixel up to about that far from the player's pixels outside it)
groupshared uint sf_gs[48 * 48];
groupshared uint sf_gs_changed, sf_gs_any;
[numthreads(16, 16, 1)] void cs_sten_fringe(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0) sf_gs_any = 0;
    GroupMemoryBarrierWithGroupSync();
    for (uint k = gi; k < 48 * 48; k += 256) {
        const int2 q = int2(gid.xy) * 16 + int2(k % 48, k / 48) - 16;
        uint s = 0;
        if (all(q >= 0) && all(q < int2(grid))) {
            if (sc_prev_t.Load(int3(q, 0)) > 0.5) s = 2;
            else if (sf_elig_t.Load(int3(q, 0)) > 0.5) s = 1;
        }
        sf_gs[k] = s;
        if (s == 1) sf_gs_any = 1;
    }
    GroupMemoryBarrierWithGroupSync();
    const int2 p = int2(gid.xy) * 16 + int2(gt.xy);
    if (sf_gs_any) {
        [loop] for (int round = 0; round < 96; ++round) {
            if (gi == 0) sf_gs_changed = 0;
            GroupMemoryBarrierWithGroupSync();
            for (uint k = gi; k < 48 * 48; k += 256) {
                if (sf_gs[k] != 1) continue;
                const int x = int(k % 48), y = int(k / 48);
                bool reached = false;
                [unroll] for (int d = 0; d < 8; ++d) {
                    const int2 n = int2(x, y) + kStenDirs[d];
                    if (all(n >= 0) && all(n < 48) && sf_gs[n.y * 48 + n.x] == 2) reached = true;
                }
                if (reached) { sf_gs[k] = 2; sf_gs_changed = 1; }
            }
            GroupMemoryBarrierWithGroupSync();
            const bool more = sf_gs_changed != 0;
            GroupMemoryBarrierWithGroupSync();
            if (!more) break;
        }
    }
    if (any(p >= int2(grid))) return;
    sf_out_u[p] = sf_gs_any && sf_gs[(gt.y + 16) * 48 + gt.x + 16] == 2 && sc_prev_t.Load(int3(p, 0)) < 0.5 ? 1 : 0;
}
[numthreads(8, 8, 1)] void cs_sten_fringe_apply(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid) || sf_fringe_t.Load(int3(id.xy, 0)) < 0.5) return;
    float4 o = sc_out_u[id.xy];
    if (o.w < 0.5 || o.w > 1.5) { o.w = 2; sc_out_u[id.xy] = o; }
}
// The player's cells counted, for Renderer::character_source ([512]).
[numthreads(8, 8, 1)] void cs_sten_count(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    if (sc_c_t.Load(int3(id.xy, 0)).x > 0.5) InterlockedAdd(sc_hist_u[512], 1);
}
// How long (game frames in a row) each cell has held pixels the analysis finds attached away from the player (2 cells or more from its
// cells): something carried with the camera stays where it is on the screen; what the analysis holds for a moment as the player moves
// through the scenery does not. (wh1.x 1: from nothing - the ages are new.) sc_c_t: the cells; sc_flood_t: the analysis' pixels.
RWTexture2D<float> sc_age_u : register(u0);
Texture2D<float> sc_age_t : register(t3);
groupshared uint sc_gs_held;
[numthreads(8, 8, 1)] void cs_sten_age(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 gid : SV_GroupID) {
    if (gi == 0) sc_gs_held = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy >= rect.xy) && all(id.xy < rect.xy + rect.zw) && sc_flood_t.Load(int3(id.xy, 0)).w > 1.5) InterlockedAdd(sc_gs_held, 1);
    GroupMemoryBarrierWithGroupSync();
    if (gi != 0 || any(gid.xy >= out_size)) return;
    bool near = false;
    for (int y = -2; y <= 2 && !near; ++y)
        for (int x = -2; x <= 2 && !near; ++x) {
            const int2 q = int2(gid.xy) + int2(x, y);
            if (all(q >= 0) && all(q < int2(out_size))) near = sc_c_t.Load(int3(q, 0)).x > 0.5;
        }
    const float before = wh1.x > 0.5 ? 0 : sc_age_u[gid.xy];
    sc_age_u[gid.xy] = sc_gs_held > 0 && !near ? min(before + 1, 1000.0) : 0;
}
// Gaps in the player (sc_prev_t: its pixels, as cs_sten_apply left them): an unmarked pixel with most of its 8 neighbours the player's
// is - hair drawn dithered (Requiem: a pixel of hair, a pixel of the wall behind) came out speckled; the scenery around the player is
// never surrounded by it. One moving on its own stays so.
[numthreads(8, 8, 1)] void cs_sten_close(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid) || any(id.xy < rect.xy) || any(id.xy >= rect.xy + rect.zw)) return;
    if (sc_prev_t.Load(int3(id.xy, 0)) > 0.5 || sc_marked(sc_value(int2(id.xy)))) return;
    uint n = 0;
    [unroll] for (int d = 0; d < 8; ++d) {
        const int2 q = clamp(int2(id.xy) + kStenDirs[d], int2(rect.xy), int2(rect.xy + rect.zw) - 1);
        if (sc_prev_t.Load(int3(q, 0)) > 0.5) ++n;
    }
    if (n < 5) return;
    float4 o = sc_out_u[id.xy];
    if (o.w < 0.5 || o.w > 1.5) { o.w = 2; sc_out_u[id.xy] = o; }
}
// A pixel of the player: marked, in the player's cells.
bool sc_player(int2 p) {
    return sc_c_t.Load(int3(p / 8, 0)).x > 0.5 && view_w(sc_b_t.Load(int3(p, 0)).x) > 0 && sc_marked(sc_value(p));
}
// The floor under a character (as floor_at, on this pass' depth): closer down the screen, evenly, by at least 60% of its depth value per
// screen height - growing over it from the feet is refused.
bool sc_floor(int2 p) {
    const int k = max(1, int(round(float(rect.w) / 190.0)));
    const int2 lo = int2(rect.xy), hi = int2(rect.xy + rect.zw) - 1;
    const float a = sc_b_t.Load(int3(clamp(p - int2(0, k), lo, hi), 0)).x;
    const float c = sc_b_t.Load(int3(clamp(p, lo, hi), 0)).x;
    const float b = sc_b_t.Load(int3(clamp(p + int2(0, k), lo, hi), 0)).x;
    const float slope = (b - a) / float(2 * k) * float(rect.w);
    return (flags & 16) && slope > 0 && slope > 0.6 * max(c, 1e-6) && abs(b - 2 * c + a) < 0.25 * abs(b - a);
}
// What the game leaves unmarked on its characters (Requiem: hair) grows from the player's pixels, on a half grid (x: 1 the player's, 0 may
// join, -1 not; y its view distance): a pixel may join when it is not marked (another character's are not grown into), not floor, and
// the analysis finds it attached or it was the player's last frame (along the motion vectors) - the wall the player leans on does
// neither. sc_prev_t: last frame's mask; sc_motion_t, sc_c_t: the cells.
[numthreads(8, 8, 1)] void cs_sten_grow_init(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const int2 p = int2(id.xy) * 2;
    float state = -1, w = 0;
    if (all(p >= int2(rect.xy)) && all(p < int2(rect.xy + rect.zw))) {
        w = view_w(sc_b_t.Load(int3(p, 0)).x);
        if (w > 0) {
            if (sc_player(p)) state = 1;
            else if (!sc_marked(sc_value(p)) && !sc_floor(p)) {
                bool joins = sc_flood_t.Load(int3(p, 0)).w > 1.5;
                if (!joins && wh0.y > 0.5) {
                    float2 uv = (float2(p - int2(rect.xy)) + 0.5) / float2(rect.zw);
                    if (flags & 1) uv += sc_motion_t.Load(int3(min(uint2(p), mv_size - 1), 0)) * mv_scale;
                    const int2 q = int2(rect.xy) + int2(floor(uv * float2(rect.zw)));
                    joins = all(q >= int2(rect.xy)) && all(q < int2(rect.xy + rect.zw)) && sc_prev_t.Load(int3(q, 0)) > 0.5;
                }
                if (joins) state = 0;
            }
        }
    }
    sc_out_u[id.xy] = float4(state, w, 0, 0);
}
// (as cs_sten_flood: 16x16 a group until nothing changes, one across groups a pass; joined at the same distance, within 5% from one half
// grid pixel to the next - the edge of a head against the wall behind it is a jump of several times; a stopgap)
[numthreads(16, 16, 1)] void cs_sten_grow(uint3 gid : SV_GroupID, uint3 gt : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    for (uint k = gi; k < 18 * 18; k += 256) {
        const int2 q = int2(gid.xy) * 16 + int2(k % 18, k / 18) - 1;
        sc_gs_cell[k] = all(q >= 0) && all(q < int2(out_size)) ? sc_flood_t.Load(int3(q, 0)) : float4(-1, 0, 0, 0);
    }
    const uint at = (gt.y + 1) * 18 + gt.x + 1;
    [loop] for (int round = 0; round < 32; ++round) {
        if (gi == 0) sc_gs_changed = 0;
        GroupMemoryBarrierWithGroupSync();
        float4 v = sc_gs_cell[at];
        bool now = false;
        if (abs(v.x) < 0.5)
            [unroll] for (int d = 0; d < 8; ++d) {
                const float4 n = sc_gs_cell[at + kStenDirs[d].y * 18 + kStenDirs[d].x];
                now = now || (n.x > 0.5 && abs(n.y - v.y) <= 0.05 * v.y);
            }
        GroupMemoryBarrierWithGroupSync();
        if (now) { v.x = 1; sc_gs_cell[at] = v; sc_gs_changed = 1; }
        GroupMemoryBarrierWithGroupSync();
        const bool more = sc_gs_changed != 0;
        GroupMemoryBarrierWithGroupSync();
        if (!more) break;
    }
    const int2 p = int2(gid.xy) * 16 + int2(gt.xy);
    if (all(p < int2(out_size))) sc_out_u[p] = sc_gs_cell[at];
}
// The analysis' pixels (sc_out_u, kPObject) changed: the player's - marked in its cells, or grown into (sc_flood_t: the half grid; at the
// distance of the half grid pixel it grew from, within 5%) - are attached (one moving on its own stays so); an attached one beside them
// (within 2 cells) that is not is the scenery seen around the player - not. Away from the player, while it is found (wh0.z), what the
// analysis holds only where it has held for fewer than wh0.w game frames in a row (sc_age_t, the cells) is not held either; otherwise the
// analysis stands. sc_mask_u: the player's pixels, for the next frame.
[numthreads(8, 8, 1)] void cs_sten_apply(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    bool player = false;
    if (all(id.xy >= rect.xy) && all(id.xy < rect.xy + rect.zw)) {
        const int2 cell = int2(id.xy) / 8;
        player = sc_player(int2(id.xy));
        if (!player && !sc_marked(sc_value(int2(id.xy)))) {
            uint gw, gh; sc_flood_t.GetDimensions(gw, gh);
            const float4 g = sc_flood_t.Load(int3(min(uint2(id.xy) / 2, uint2(gw, gh) - 1), 0));
            const float w = view_w(sc_b_t.Load(int3(id.xy, 0)).x);
            player = g.x > 0.5 && w > 0 && abs(w - g.y) <= 0.05 * g.y;
        }
        float4 o = sc_out_u[id.xy];
        if (player) {
            if (o.w < 0.5 || o.w > 1.5) { o.w = 2; sc_out_u[id.xy] = o; }
        } else if (o.w > 1.5) {
            bool near = false;
            for (int y = -2; y <= 2 && !near; ++y)
                for (int x = -2; x <= 2 && !near; ++x) {
                    const int2 q = cell + int2(x, y);
                    if (all(q >= 0) && all(q < int2(out_size))) near = sc_c_t.Load(int3(q, 0)).x > 0.5;
                }
            if (near || (wh0.z > 0.5 && sc_age_t.Load(int3(cell, 0)) < wh0.w)) { o.w = 0; sc_out_u[id.xy] = o; }
        }
    }
    sc_mask_u[id.xy] = player ? 1 : 0;
}

// Debug view on the warped output: masked pixels magenta, HUD score still below the threshold green
// (learned HUD only, flag 1: with the upscaler's output there is nothing being learned).
Texture2D<unorm float> tint_mask_t : register(t0);
Texture2D<float> tint_score_t : register(t1);
RWTexture2D<float4> tint_u : register(u0);
[numthreads(8, 8, 1)] void cs_tint(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= out_size)) return;
    const float m = tint_mask_t.Load(int3(id.xy, 0)), s = tint_score_t.Load(int3(id.xy, 0));
    const float4 c = tint_u[id.xy];
    // (flag 2, the continuous warp - set_tether: only what it holds, the HUD)
    if ((flags & 2) ? m > 0.97 : m > 0.72) tint_u[id.xy] = float4(lerp(c.rgb, float3(1, 0, 1), 0.5), c.a);  // (held: not 0.7, see cs_mask)
    else if ((flags & 1) && s > 0.05) tint_u[id.xy] = float4(lerp(c.rgb, float3(0, 1, 0), 0.5 * saturate(s / 0.6)), c.a);
}
// Sequence recording (development, Renderer::record_frame): the game's picture shrunk by a whole factor (groups_x) to about
// 1080 lines - a box average, grid its size, out_size the picture's - and with flag 1 the HUD layer likewise: its coverage,
// or with its colour (RGBA - a layer that has one: see cs_layer_unblend) all four.
Texture2D<float4> rec_colour_t : register(t0);
Texture2D<float4> rec_ui_t : register(t1);
RWTexture2D<float4> rec_colour_u : register(u0);
RWTexture2D<float4> rec_ui_u : register(u1);
[numthreads(8, 8, 1)] void cs_rec_down(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= grid)) return;
    const uint f = max(groups_x, 1u);
    float3 c = 0;
    float4 u = 0;
    // (flag 8: a window at full size - rect.xy its corner in the picture, f 1: record_crop)
    const uint2 origin = (flags & 8) ? rect.xy : uint2(0, 0);
    for (uint y = 0; y < f; ++y)
        for (uint x = 0; x < f; ++x) {
            const int3 q = int3(min(origin + id.xy * f + uint2(x, y), out_size - 1), 0);
            c += rec_colour_t.Load(q).rgb;
            if (flags & 1) u += rec_ui_t.Load(q);
        }
    rec_colour_u[id.xy] = float4(c / float(f * f), 1);
    u /= float(f * f);
    // (a one-channel texture keeps x: the coverage there)
    // (flag 4: the warp's output alone - record_output; u1 is the colour's own texture then)
    if (!(flags & 4)) rec_ui_u[id.xy] = (flags & 1) ? ((flags & 2) ? u : u.aaaa) : 0.0;
}
)";

constexpr std::uint32_t kNoMotion = 0xFFFFu;  // (motion_channels_: no motion this frame)
// Descriptor layout in the shader-visible heap.
constexpr UINT kSrcSrv = 0;         // + slot * kTexCount + kind: shared textures
constexpr UINT kPrivMax = 144;      // private textures at most
constexpr UINT kPrivUav = 48;       // + private id
constexpr UINT kPrivSrv = kPrivUav + kPrivMax;  // + private id
// Compute pass tables (6 SRVs t0-t5, 2 UAVs u0-u1 each).
constexpr UINT kXSrvCount = 6;
constexpr UINT kX = kPrivSrv + kPrivMax;  // first table
constexpr UINT kXAnalyzeSrv = kX + 0, kXAnalyzeUav = kX + 6, kXReduceUav = kX + 8;
constexpr UINT kXKindUav = kX + 10, kXHudAfterSrv = kX + 12;
constexpr UINT kXRetCellsSrv = kX + 18, kXRetCellsUav = kX + 24, kXRetPickUav = kX + 26, kXRetShiftUav = kX + 28, kXRetArgsUav = kX + 30;
constexpr UINT kXHudSrv = kX + 32, kXHudUav = kX + 38, kXMaskSrv = kX + 40, kXMaskUav = kX + 46, kXSampleSrv = kX + 48, kXSampleUav = kX + 54;
constexpr UINT kXTintSrv = kX + 56, kXTintUav = kX + 62, kXSceneSrv = kX + 64, kXSceneUav = kX + 70;
constexpr UINT kXHudlessSrv = kX + 72, kXHudlessUav = kX + 78;
constexpr UINT kXAttSrv = kX + 80, kXAttUav = kX + 86, kXWorldUav = kX + 88, kXFillSrv = kX + 90, kXFillUav = kX + 96;
constexpr UINT kXMemSrv = kX + 98, kXMemUav = kX + 104, kXRowsSrv = kX + 106, kXRowsUav = kX + 112;
constexpr UINT kXRampSrv = kX + 114, kXRampUav = kX + 120;
constexpr UINT kXRetEnclSrv = kX + 122, kXRetEnclUav = kX + 128, kXRetSrv = kX + 130, kXRetUav = kX + 136;
constexpr UINT kXRetAlignSrv = kX + 138, kXRetAlignUav = kX + 144;
constexpr UINT kRetTrackN = 17 * 17;  // shifts tried by cs_ret_align (+-8 px)
// Own motion estimation: one table of 6 SRVs + 2 UAVs per pass and direction (see estimate_motion).
constexpr UINT kXFlow = kX + 146;
enum FlowTable : UINT { kFlowLuma, kFlowFeat, kFlowSearch, kFlowMedianAB, kFlowMedianBA, kFlowLkAB, kFlowLkBA, kFlowMotion, kFlowFillAB, kFlowFillBA, kFlowTables };
// Passes on the second root signature (the XPAR warp and the moving objects): 12 SRVs t0-t11 and 2 UAVs
// per table.
constexpr UINT kHudTileHalf = 81920;  // (the sparse HUD detection's tile marks, bytes a half - see cs_hud_count)
constexpr UINT kWSrvCount = 27, kWTableSize = kWSrvCount + 2;  // (t24-26: the no-stretch test's steady fill and push-pull - see ow_steady)  // (t16-17: the memory's front layer - set_mem_two; t18 the weapon's motion; t19-20 the continuous warp's field - set_tether; t21-23 the frame before - ow_two_frames)
// Combined HUD detection: the learned score kept alongside (cs_hud: u0 the score, u1 the counts) and its tiles (6 + 2).
constexpr UINT kXLearnedUav = kXFlow + kFlowTables * 8, kXTilesSrv = kXLearnedUav + 2, kXTilesUav = kXTilesSrv + 6;
// HUD learning (score_hud_probe): the probe into tiles, the sums cleared, the score (6 + 2 each).
constexpr UINT kXProbeTilesSrv = kXTilesUav + 2, kXProbeTilesUav = kXProbeTilesSrv + 6, kXProbeScoreSrv = kXProbeTilesUav + 2,
               kXProbeScoreUav = kXProbeScoreSrv + 6;
// The HUD layer's coverage where it can not be checked (cs_layer_check on the layer alone, see build_no_warp_mask; 6 + 2).
constexpr UINT kXCoverSrv = kXProbeScoreUav + 2, kXCoverUav = kXCoverSrv + 6;
// Sequence recording (record_frame): a table per slot in flight (6 + 2 each).
constexpr UINT kXRec = kXCoverUav + 2;
// The background memory's per-rendered-pixel checks (cs_mem_vis; 6 + 2).
constexpr UINT kXMemVisSrv = kXRec + Renderer::kRecSlots * 8, kXMemVisUav = kXMemVisSrv + 6;
// The HUD layer from the HUD-less picture (cs_hudless_count, _ui, _keep at ingestion; 6 + 2 each).
constexpr UINT kXHudUiSrv = kXMemVisUav + 2, kXHudUiUav = kXHudUiSrv + 6, kXHudKeepSrv = kXHudUiUav + 2, kXHudKeepUav = kXHudKeepSrv + 6;
// The scenery under a colour HUD layer (cs_layer_unblend; 6 + 2).
constexpr UINT kXUnblendSrv = kXHudKeepUav + 2, kXUnblendUav = kXUnblendSrv + 6;
// The HUD layer's tiles with anything in them (cs_ui_tiles at ingestion; 6 + 2).
constexpr UINT kXUiTilesSrv = kXUnblendUav + 2, kXUiTilesUav = kXUiTilesSrv + 6;
// The mask's boundaries smoothed (cs_mask_smooth; 6 + 2).
constexpr UINT kXSmoothSrv = kXUiTilesUav + 2, kXSmoothUav = kXSmoothSrv + 6;
// The background memory's front layer (set_mem_two; 6 + 2): its own slots - the back layer's pass reads its descriptors when
// it runs, after the front's are written.
constexpr UINT kXMemFSrv = kXSmoothUav + 2, kXMemFUav = kXMemFSrv + 6;
// What is attached to the camera: its motion (cs_gun_motion; 6 + 2).
constexpr UINT kXGunSrv = kXMemFUav + 2, kXGunUav = kXGunSrv + 6;
// The background memory relit (cs_mem_ratio, cs_mem_relight; 6 + 2 each).
constexpr UINT kXMemRatioSrv = kXGunUav + 2, kXMemRatioUav = kXMemRatioSrv + 6, kXMemRelightSrv = kXMemRatioUav + 2, kXMemRelightUav = kXMemRelightSrv + 6;
// The scenery's motion from the camera found (cs_camera_fill; 6 + 2).
constexpr UINT kXCamFillSrv = kXMemRelightUav + 2, kXCamFillUav = kXCamFillSrv + 6;
// The depth the vectors explain (cs_depth_vec; 5 passes of 6 + 2).
constexpr UINT kXDepthVec = kXCamFillUav + 2;
// The memory's mask (cs_mem_mask; 6 + 2).
constexpr UINT kXMemMaskSrv = kXDepthVec + 5 * 8, kXMemMaskUav = kXMemMaskSrv + 6;
// The shares smoothed (cs_ref_raw, cs_share_weights, cs_share_rows/cols x2; 6 tables of 6 + 2).
constexpr UINT kXShareSm = kXMemMaskUav + 2;
// The camera check (cs_hud_apply: 6 + 2; cs_hud_gate: its args at u0, 2).
constexpr UINT kXHudApplySrv = kXShareSm + 6 * 8, kXHudApplyUav = kXHudApplySrv + 6, kXHudGateUav = kXHudApplyUav + 2;
// The gun's vectors checked against the frame before (cs_gun_check; 6 + 2).
constexpr UINT kXGunCheckSrv = kXHudGateUav + 2, kXGunCheckUav = kXGunCheckSrv + 6;
constexpr UINT kW = kXGunCheckUav + 2;
enum WTable : UINT { kWWarp, kWShown, kWJoinInit, kWJoinAB, kWJoinBA, kWJoinFinal,
                     kWGenDepth0, kWGenDepth1, kWGenDepth2, kWGenUi0, kWGenUi1, kWGenUi2, kWClaim,
                     kWStill, kWHoldInit, kWHoldAB, kWHoldBA, kWHoldFinal, kWHoldFill, kWHoldFillFinal, kWGrowInit, kWGrowAB, kWGrowBA,
                     kWGrowFinal, kWWarpArgs, kWShareMeasure, kWShareH, kWShareV, kWShareBins, kWShareUp, kWShareResid, kWResidBlurH, kWResidBlurV, kWOwnUp, kWOwnHaloH, kWOwnHaloV, kWToPrev, kWSeamH, kWSeamV, kWAttHist, kWBeside, kWHeld, kWWarpUp,
                     kWStenHist, kWStenCells, kWStenFloodAB, kWStenFloodBA, kWStenApply, kWStenCount,
                     kWStenGrowInit, kWStenGrowAB, kWStenGrowBA, kWStenAge, kWStenClose, kWStenComp, kWStenPrune, kWStenLuma, kWStenElig, kWStenFringe, kWStenFringeApply, kWTetherInit, kWTetherAB, kWTetherBA, kWTetherFinal, kWTetherPick, kWTetherReach0, kWTetherReachAB, kWTetherReachBA, kWFitSums, kWFitTotal, kWTetherNeed, kWTetherSpan, kWPush, kWTables };
constexpr UINT kWSrv(UINT table) { return kW + table * kWTableSize; }
constexpr UINT kWUav(UINT table) { return kW + table * kWTableSize + kWSrvCount; }
constexpr UINT kHeapSize = kW + kWTables * kWTableSize;
// (every descriptor is written into a heap the shaders do not see, and each dispatch binds its own copy of its table, made as it
// is recorded, in the bank of its command allocator: a warp still running on the GPU kept reading the table the next one rewrote,
// and swap_shown rewrote the per-texture ones - D3D12 wants a bound descriptor unchanged until the GPU is past it. A bank is used
// again once its allocator's frame is complete - see begin)
constexpr UINT kBanks = 6, kBankSize = 16384;
constexpr float kMemMargin = 0.125f;  // as in the shaders
// Scene HUD fit buffer (see cs_scene_*): curve accumulators and curves, wash-out accumulators and
// values, 2 tile sets, HUD pixel count (same layout as the shader's constants).
constexpr UINT kSceneBins = 64, kSceneTile = 128, kSceneMaxTiles = 4096;
constexpr UINT kSceneHudCount = 3 * kSceneBins * 3 * 2 * 4 + 3 * kSceneBins * 3 * 4 + 2 * kSceneBins * 4 * 4 + 2 * kSceneBins * 2 * 4 +
                                2 * kSceneMaxTiles * 3 * 2 * 4;
constexpr UINT kSceneFitBytes = kSceneHudCount + 16;
constexpr UINT kSceneStamps = 19;  // before the first pass and after each of the 18

DXGI_FORMAT srv_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
        default: return f;
    }
}

DXGI_FORMAT swapchain_format(DXGI_FORMAT game) {
    switch (srv_format(game)) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
        default: return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

// Shader compilation at startup. Every shader of the presenter is compiled before the pipelines are made (precompile): in
// parallel, on half the CPU's threads at a low priority (the game keeps the rest), and kept on disk - one file per shader,
// <entry>.<target>.fwsc, holding a key and the compiled code. The key: the shader source, the entry point, the target and
// the compile flags - not the compiler or the build: the compiled code (DXBC) is the same on every machine, so the presenter
// carries its shaders built in (the FW_SHADERS resource, made by shader_bake when the presenter is built - see
// Renderer::bake_shaders) and a game's first start compiles nothing. A changed shader - a development build without the
// pack - is compiled again and its file rewritten. One after another, with no files, this took ~21 s at every start
// (90 shaders, each parsing the whole source); minutes with the CPU busy.
constexpr UINT kCompileFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
std::wstring g_shader_cache_dir;
bool g_no_pack = false;  // (bake_shaders: everything compiled, nothing taken from the pack)
std::mutex g_compiled_mutex;
std::map<std::pair<const char*, std::string>, ComPtr<ID3DBlob>> g_compiled;  // (source, entry: its target is the entry's own)

std::uint64_t fnv64(const void* data, std::size_t n, std::uint64_t h = 1469598103934665603ull) {
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}
std::uint64_t compiler_identity() {
    return fnv64(&kCompileFlags, sizeof(kCompileFlags), fnv64("fwsc 2", 6));
}
// The shaders built into the presenter (FW_SHADERS, RCDATA): one after another, each a key (8 bytes), its size (4) and its
// code. Missing - the replay tools, the tests - nothing built in.
ComPtr<ID3DBlob> load_packed(std::uint64_t key) {
    static const auto pack = [] {
        std::pair<const unsigned char*, std::size_t> p{nullptr, 0};
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&compiler_identity), &self)) return p;
        if (HRSRC r = FindResourceW(self, L"FW_SHADERS", MAKEINTRESOURCEW(10)))  // (RT_RCDATA)
            if (HGLOBAL g = LoadResource(self, r)) p = {static_cast<const unsigned char*>(LockResource(g)), SizeofResource(self, r)};
        return p;
    }();
    for (std::size_t at = 0; pack.first && at + 12 <= pack.second;) {
        std::uint64_t k; std::uint32_t n;
        std::memcpy(&k, pack.first + at, 8); std::memcpy(&n, pack.first + at + 8, 4);
        if (at + 12 + n > pack.second) break;
        if (k == key) {
            ComPtr<ID3DBlob> code;
            if (SUCCEEDED(D3DCreateBlob(n, &code))) std::memcpy(code->GetBufferPointer(), pack.first + at + 12, n);
            return code;
        }
        at += 12 + n;
    }
    return nullptr;
}
std::wstring cache_file(const std::string& entry, const char* target) {
    return g_shader_cache_dir + L"\\" + std::wstring(entry.begin(), entry.end()) + L"." +
           std::wstring(target, target + std::strlen(target)) + L".fwsc";
}
constexpr std::uint32_t kCacheMagic = 0x43535746;  // 'FWSC'
ComPtr<ID3DBlob> load_cached(const std::string& entry, const char* target, std::uint64_t key) {
    if (g_shader_cache_dir.empty()) return nullptr;
    FILE* f = nullptr;
    if (_wfopen_s(&f, cache_file(entry, target).c_str(), L"rb") || !f) return nullptr;
    std::uint32_t magic = 0, size = 0;
    std::uint64_t stored = 0;
    ComPtr<ID3DBlob> code;
    if (std::fread(&magic, 4, 1, f) == 1 && std::fread(&stored, 8, 1, f) == 1 && std::fread(&size, 4, 1, f) == 1 &&
        magic == kCacheMagic && stored == key && size > 0 && size < (64u << 20) && SUCCEEDED(D3DCreateBlob(size, &code)) &&
        std::fread(code->GetBufferPointer(), 1, size, f) != size)
        code.Reset();
    if (magic != kCacheMagic || stored != key) code.Reset();
    std::fclose(f);
    return code;
}
void store_cached(const std::string& entry, const char* target, std::uint64_t key, ID3DBlob* code) {
    if (g_shader_cache_dir.empty() || !code) return;
    // (written beside it, then put in its place: a presenter that stops halfway leaves the old file or none, never half of one)
    const std::wstring file = cache_file(entry, target), temp = file + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, temp.c_str(), L"wb") || !f) return;
    const std::uint32_t size = static_cast<std::uint32_t>(code->GetBufferSize());
    const bool ok = std::fwrite(&kCacheMagic, 4, 1, f) == 1 && std::fwrite(&key, 8, 1, f) == 1 && std::fwrite(&size, 4, 1, f) == 1 &&
                    std::fwrite(code->GetBufferPointer(), 1, size, f) == size;
    std::fclose(f);
    if (!ok || !MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(temp.c_str());
}
// The compute shaders of a source: every [numthreads(...)] entry point in it.
std::vector<std::string> kernels_of(const char* source) {
    std::vector<std::string> out;
    const std::string s(source);
    for (std::size_t at = s.find("[numthreads("); at != std::string::npos; at = s.find("[numthreads(", at + 1)) {
        const std::size_t v = s.find("void ", at);
        if (v == std::string::npos) break;
        std::size_t e = v + 5;
        while (e < s.size() && (std::isalnum(static_cast<unsigned char>(s[e])) || s[e] == '_')) ++e;
        if (e > v + 5) out.push_back(s.substr(v + 5, e - v - 5));
    }
    return out;
}
struct ShaderJob { const char* source; std::string entry; const char* target; ComPtr<ID3DBlob> code; bool cached = false, packed = false; double seconds = 0; std::uint64_t key = 0; };
// Compiles (or loads) every job, in parallel; the results wait in g_compiled for compile(). Returns the log line.
std::string precompile(std::vector<ShaderJob>& jobs) {
    const auto start = std::chrono::steady_clock::now();
    if (!g_shader_cache_dir.empty()) CreateDirectoryW(g_shader_cache_dir.c_str(), nullptr);
    const std::uint64_t base = compiler_identity();
    std::map<const char*, std::uint64_t> source_keys;
    for (const auto& j : jobs)
        if (!source_keys.count(j.source)) source_keys[j.source] = fnv64(j.source, std::strlen(j.source), base);
    std::atomic<std::size_t> next{0};
    auto work = [&](bool helper) {
        if (helper) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        for (std::size_t i; (i = next.fetch_add(1)) < jobs.size();) {
            ShaderJob& j = jobs[i];
            std::uint64_t key = fnv64(j.entry.data(), j.entry.size(), source_keys[j.source]);
            key = fnv64(j.target, std::strlen(j.target), key);
            j.key = key;
            if (!g_no_pack && (j.code = load_packed(key))) { j.cached = j.packed = true; continue; }
            if ((j.code = load_cached(j.entry, j.target, key))) { j.cached = true; continue; }
            ComPtr<ID3DBlob> messages;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = SUCCEEDED(D3DCompile(j.source, std::strlen(j.source), "framewarp.hlsl", nullptr, nullptr, j.entry.c_str(), j.target,
                                     kCompileFlags, 0, &j.code, &messages));
            j.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (ok)
                store_cached(j.entry, j.target, key, j.code.Get());
            else
                j.code.Reset();  // (compile() compiles it again for the error message)
        }
    };
    const unsigned threads = std::max(1u, std::thread::hardware_concurrency() / 2);
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < threads; ++t) pool.emplace_back(work, true);
    work(false);
    for (auto& t : pool) t.join();
    std::size_t packed = 0, cached = 0, compiled = 0;
    {
        std::lock_guard lock(g_compiled_mutex);
        for (auto& j : jobs) {
            if (!j.code) continue;
            ++(j.packed ? packed : j.cached ? cached : compiled);
            g_compiled[{j.source, j.entry}] = j.code;
        }
    }
    char text[192];
    std::snprintf(text, sizeof(text), "shaders: %zu built in, %zu from the cache, %zu compiled (%u threads) in %.1f s%s", packed, cached, compiled, threads,
                  std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                  g_shader_cache_dir.empty() ? " - no cache folder" : "");
    // (the slowest compiles named - a start that waits minutes is one shader grown too big)
    std::vector<const ShaderJob*> slow;
    for (const auto& j : jobs) if (!j.cached && j.seconds > 0) slow.push_back(&j);
    std::sort(slow.begin(), slow.end(), [](const ShaderJob* a, const ShaderJob* b) { return a->seconds > b->seconds; });
    std::string out = text;
    for (std::size_t k = 0; k < std::min<std::size_t>(slow.size(), 4); ++k) {
        char one[96];
        std::snprintf(one, sizeof(one), "%s %s %.1f s", k ? "," : "; slowest:", slow[k]->entry.c_str(), slow[k]->seconds);
        out += one;
    }
    return out;
}

ComPtr<ID3DBlob> compile(const char* entry, const char* target, std::string& error, const char* source = kShaders) {
    {
        std::lock_guard lock(g_compiled_mutex);
        if (const auto it = g_compiled.find({source, entry}); it != g_compiled.end()) return it->second;
    }
    ComPtr<ID3DBlob> code, messages;
    if (FAILED(D3DCompile(source, std::strlen(source), "framewarp.hlsl", nullptr, nullptr, entry, target,
                          kCompileFlags, 0, &code, &messages))) {
        error = std::string("shader ") + entry + ": " + (messages ? static_cast<const char*>(messages->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

D3D12_RESOURCE_BARRIER transition_barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

// (development, FW_PROFILE: every dispatch's GPU time, by shader - a timestamp after each, the list waited for when it is
// submitted; printed at exit. Changes the timing - each list waits - for finding where the time goes, not for totals)
struct DispatchProfile {
    bool on = std::getenv("FW_PROFILE") != nullptr;
    static constexpr UINT kMax = 4096;
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t fence_value = 0;
    HANDLE event = nullptr;
    UINT n = 0;
    ID3D12PipelineState* psos[kMax] = {};
    std::vector<std::pair<ID3D12PipelineState*, std::string>> names;
    struct Acc { double ms = 0; std::uint64_t calls = 0; };
    std::vector<std::pair<std::string, Acc>> acc;
    bool ready(ID3D12Device* d) {
        if (!on || !d) return false;
        if (heap) return true;
        device = d;
        D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kMax + 1, 0};
        D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (kMax + 1) * 8; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(d->CreateQueryHeap(&q, IID_PPV_ARGS(&heap))) ||
            FAILED(d->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) ||
            FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) { on = false; return false; }
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return true;
    }
    void name(ID3D12PipelineState* p, const char* entry) {
        if (on) names.emplace_back(p, entry);
        // (development, FW_SKIP="cs_a,cs_b": those shaders' dispatches left out - the picture goes wrong, the time they take
        // is what a bench without them saves)
        static const std::string skip = std::getenv("FW_SKIP") ? "," + std::string(std::getenv("FW_SKIP")) + "," : "";
        if (!skip.empty() && skip.find("," + std::string(entry) + ",") != std::string::npos) skipped.push_back(p);
    }
    std::vector<ID3D12PipelineState*> skipped;
    bool skips(ID3D12PipelineState* p) const { return !skipped.empty() && std::find(skipped.begin(), skipped.end(), p) != skipped.end(); }
    void before(ID3D12Device* d, ID3D12GraphicsCommandList* list) {
        if (!ready(d) || n) return;
        list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    }
    void after(ID3D12GraphicsCommandList* list, ID3D12PipelineState* p) {
        if (!on || !heap || n >= kMax) return;
        psos[n++] = p;
        list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, n);
    }
    void resolve(ID3D12GraphicsCommandList* list) {
        if (on && heap && n) list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, n + 1, readback.Get(), 0);
    }
    void collect(ID3D12CommandQueue* q) {
        if (!on || !heap || !n) return;
        q->Signal(fence.Get(), ++fence_value);
        if (fence->GetCompletedValue() < fence_value) { fence->SetEventOnCompletion(fence_value, event); WaitForSingleObject(event, INFINITE); }
        UINT64 freq = 1;
        q->GetTimestampFrequency(&freq);
        std::uint64_t* t = nullptr;
        D3D12_RANGE r{0, SIZE_T(n + 1) * 8};
        if (SUCCEEDED(readback->Map(0, &r, reinterpret_cast<void**>(&t)))) {
            for (UINT k = 0; k < n; ++k) {
                if (t[k + 1] < t[k]) continue;
                std::string nm = "?";
                for (const auto& e : names) if (e.first == psos[k]) { nm = e.second; break; }
                auto it = std::find_if(acc.begin(), acc.end(), [&](const auto& a) { return a.first == nm; });
                if (it == acc.end()) { acc.emplace_back(nm, Acc{}); it = acc.end() - 1; }
                it->second.ms += double(t[k + 1] - t[k]) * 1000.0 / double(freq);
                ++it->second.calls;
            }
            D3D12_RANGE none{0, 0};
            readback->Unmap(0, &none);
        }
        n = 0;
    }
    ~DispatchProfile() {
        if (!on || acc.empty()) return;
        auto sorted = acc;
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
        double total = 0;
        for (const auto& a : sorted) total += a.second.ms;
        std::printf("dispatch profile (FW_PROFILE): %.1f ms in all\n", total);
        for (const auto& a : sorted)
            std::printf("  %-24s %9.2f ms %6.1f%% %8llu calls %8.4f ms each\n", a.first.c_str(), a.second.ms, 100.0 * a.second.ms / total,
                        (unsigned long long)a.second.calls, a.second.ms / double(a.second.calls));
        std::fflush(stdout);
    }
};
DispatchProfile g_profile;

}  // namespace

Renderer::~Renderer() {
    if (queue_ && fences_[0]) wait_idle();
    if (fx_) fx_->detach();
    if (fence_event_) CloseHandle(fence_event_);
    if (waitable_) CloseHandle(waitable_);
}

D3D12_CPU_DESCRIPTOR_HANDLE Renderer::cpu(UINT index) const {
    // (the staging heap - see table)
    auto h = staging_->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(index) * descriptor_size_; return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE Renderer::table(UINT index, UINT count) {
    if (seam_audit_ && split_ && context_ == 0) audit_table(index, count);
    const UINT b = frame_index_ % kBanks;
    UINT& used = bank_used_[b];
    if (used + count > kBankSize) { used = 0; ++bank_overflows_; }
    const UINT at = b * kBankSize + used;
    used += count;
    bank_peak_ = std::max(bank_peak_, used);
    auto dst = heap_->GetCPUDescriptorHandleForHeapStart(); dst.ptr += SIZE_T(at) * descriptor_size_;
    device_->CopyDescriptorsSimple(count, dst, cpu(index), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return gpu(at);
}
D3D12_GPU_DESCRIPTOR_HANDLE Renderer::gpu(UINT index) const {
    auto h = heap_->GetGPUDescriptorHandleForHeapStart(); h.ptr += UINT64(index) * descriptor_size_; return h;
}

void Renderer::set_shader_cache(const std::wstring& dir) { g_shader_cache_dir = dir; }

// Every shader the presenter compiles at start.
std::vector<ShaderJob> shader_jobs() {
    std::vector<ShaderJob> jobs = {{kShaders, "cs_color", "cs_5_0"}, {kShaders, "cs_depth", "cs_5_0"}, {kShaders, "vs", "vs_5_0"},
                                   {kShaders, "ps", "ps_5_0"}};
    for (const auto& k : kernels_of(kShadersX)) jobs.push_back({kShadersX, k, "cs_5_0"});
    return jobs;
}
bool Renderer::bake_shaders(const std::wstring& file, std::string& report) {
    g_no_pack = true;
    std::vector<ShaderJob> jobs = shader_jobs();
    report = precompile(jobs);  // (with set_shader_cache: unchanged shaders from there - only the changed ones compiled)
    g_no_pack = false;
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"wb") || !f) return false;
    bool ok = true;
    for (const auto& j : jobs) {
        if (!j.code) { ok = false; continue; }
        const std::uint32_t n = static_cast<std::uint32_t>(j.code->GetBufferSize());
        ok = ok && std::fwrite(&j.key, 8, 1, f) == 1 && std::fwrite(&n, 4, 1, f) == 1 && std::fwrite(j.code->GetBufferPointer(), 1, n, f) == n;
    }
    std::fclose(f);
    return ok;
}

bool Renderer::init(const LUID& adapter_luid, HWND window, std::uint32_t width, std::uint32_t height, DXGI_FORMAT game_format,
                    std::uint32_t color_space, std::string& error) {
    // Development: FW_D3D_DEBUG=1 enables the D3D12 debug layer (errors printed by print_debug_messages).
    if (std::getenv("FW_D3D_DEBUG")) {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    }
    // (inside the game - use_device - from Windows' own dxgi.dll: the game's folder may hold ReShade as dxgi.dll, which
    // would take our swapchain for a second one of the game's)
    HRESULT factory_hr = E_FAIL;
    if (external_device_) {
        wchar_t system[MAX_PATH]{};
        GetSystemDirectoryW(system, MAX_PATH);
        using CreateFn = HRESULT(WINAPI*)(UINT, REFIID, void**);
        HMODULE dxgi = LoadLibraryW((std::wstring(system) + L"\\dxgi.dll").c_str());
        if (auto create = dxgi ? reinterpret_cast<CreateFn>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr)
            factory_hr = create(0, IID_PPV_ARGS(&factory_));
    } else factory_hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_));
    if (FAILED(factory_hr)) { error = "DXGI factory"; return false; }
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory_->EnumAdapterByLuid(adapter_luid, IID_PPV_ARGS(&adapter)))) { error = "game adapter not found"; return false; }
    if (external_device_) device_ = external_device_;  // (in the game: its device - see use_device)
    else if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device_)))) { error = "D3D12 device"; return false; }

    // Highest queue priority we are allowed: realtime needs SeIncreaseBasePriorityPrivilege (admin).
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME; priority_name_ = "realtime";
    if (FAILED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)))) {
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH; priority_name_ = "high";
        if (FAILED(device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)))) { error = "command queue"; return false; }
    }
    // The intake queue (split queues): compute, normal priority - the realtime queue's warp goes first.
    // Without it (creation failed) everything stays on the realtime queue.
    D3D12_COMMAND_QUEUE_DESC iqd{};
    iqd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    iqd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    // (in the game's process normal is the game's own level - out of process the presenter's raised process priority
    // put it ahead - and the intake fell to half the game's frames (AC6, 2026-10-27): above the game there. A compute
    // queue there runs alongside the game's own work, on a share of the GPU (~30 ms a frame, against ~5 out of
    // process): a graphics queue, taking turns with it)
    if (external_device_) { iqd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH; iqd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT; }
    else if (intake_direct_) iqd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;  // (development - set_intake_direct)
    if (FAILED(device_->CreateCommandQueue(&iqd, IID_PPV_ARGS(&iqueue_)))) iqueue_.Reset();
    for (int i = 0; i < kRing; ++i) {
        const auto type = i < 3 ? D3D12_COMMAND_LIST_TYPE_DIRECT : iqd.Type;
        if (i >= 3 && !iqueue_) break;
        if (FAILED(device_->CreateCommandAllocator(type, IID_PPV_ARGS(&allocators_[i])))) { error = "allocator"; return false; }
    }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr, IID_PPV_ARGS(&lists_[0])))) { error = "command list"; return false; }
    lists_[0]->Close();
    if (iqueue_ && FAILED(device_->CreateCommandList(0, iqd.Type, allocators_[3].Get(), nullptr, IID_PPV_ARGS(&lists_[1])))) iqueue_.Reset();
    if (lists_[1]) lists_[1]->Close();
    list_ = lists_[0];
    for (auto& f : fences_)
        if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) { error = "fence"; return false; }
    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&warp_fence_)))) warp_fence_.Reset();  // (none: the intake runs as before)
    warps_signaled_ = gate_requested_ = 0;
    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    static_assert(kSrcSrv + kSlots * kTexCount <= kPrivUav && kPrivUav + kPCount <= kPrivSrv && kPrivSrv + kPCount <= kX,
                  "descriptor ranges overlap");
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kBanks * kBankSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) { error = "descriptor heap"; return false; }
    D3D12_DESCRIPTOR_HEAP_DESC staging_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kHeapSize, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&staging_desc, IID_PPV_ARGS(&staging_)))) { error = "descriptor staging heap"; return false; }
    D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtv_heap_)))) { error = "rtv heap"; return false; }
    descriptor_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtv_size_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    {  // (t19 of every warp table: a null view until set - the continuous warp's field, read only with set_tether, see ow_tether)
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Format = DXGI_FORMAT_R32G32_FLOAT; d.Texture2D.MipLevels = 1;
        for (UINT tb = 0; tb < kWTables; ++tb) {
            device_->CreateShaderResourceView(nullptr, &d, cpu(note_desc(kWSrv(tb) + 19, nullptr)));
            device_->CreateShaderResourceView(nullptr, &d, cpu(note_desc(kWSrv(tb) + 20, nullptr)));
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            device_->CreateShaderResourceView(nullptr, &d, cpu(note_desc(kWSrv(tb) + 24, nullptr)));
            device_->CreateShaderResourceView(nullptr, &d, cpu(note_desc(kWSrv(tb) + 26, nullptr)));
            d.Format = DXGI_FORMAT_R32G32_FLOAT;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC b{};
        b.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; b.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; b.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;  // (typed null view: read only once set - see own_warp)
        b.Buffer.NumElements = 5;
        for (UINT tb = 0; tb < kWTables; ++tb) device_->CreateShaderResourceView(nullptr, &b, cpu(note_desc(kWSrv(tb) + 25, nullptr)));
    }
    swap_format_ = swapchain_format(game_format);
    if (!create_pipelines(error)) return false;

    D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * kRing, 0};
    device_->CreateQueryHeap(&qh, IID_PPV_ARGS(&timestamps_));
    D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 2 * kRing * 8; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    device_->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback_));
    queue_->GetTimestampFrequency(&timestamp_frequency_);
    timestamp_frequencies_[0] = timestamp_frequency_;
    if (!iqueue_ || FAILED(iqueue_->GetTimestampFrequency(&timestamp_frequencies_[1]))) timestamp_frequencies_[1] = timestamp_frequency_;
    queue_->GetClockCalibration(&calib_gpu_, &calib_cpu_);
    D3D12_QUERY_HEAP_DESC stq{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 3 * kRing, 0};
    device_->CreateQueryHeap(&stq, IID_PPV_ARGS(&stage_stamps_));
    D3D12_QUERY_HEAP_DESC ptq{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kPassStamps * kRing, 0};
    device_->CreateQueryHeap(&ptq, IID_PPV_ARGS(&pass_stamps_));
    {
        D3D12_RESOURCE_DESC pd = bd; pd.Width = kPassStamps * kRing * 8;
        device_->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&pass_readback_));
    }
    bd.Width = 3 * kRing * 8;
    device_->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&stage_readback_));
    // GPU time of each scene-HUD pass (one set per frame in flight), for the log.
    D3D12_QUERY_HEAP_DESC sq{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kRing * kSceneStamps, 0};
    device_->CreateQueryHeap(&sq, IID_PPV_ARGS(&scene_stamps_));
    bd.Width = kRing * kSceneStamps * 8;
    device_->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&scene_stamps_readback_));

    // Composition swapchain: DWM composites it over the game without taking focus or input.
    width_ = width; height_ = height;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = width; sd.Height = height; sd.Format = swap_format_; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE; sd.Scaling = DXGI_SCALING_STRETCH;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(factory_->CreateSwapChainForComposition(queue_.Get(), &sd, nullptr, &sc1)) || FAILED(sc1.As(&swapchain_))) {
        error = "composition swapchain"; return false;
    }
    swapchain_->SetMaximumFrameLatency(1);
    waitable_ = swapchain_->GetFrameLatencyWaitableObject();
    apply_color_space(color_space);
    if (FAILED(DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&dcomp_))) ||
        FAILED(dcomp_->CreateTargetForHwnd(window, TRUE, &target_)) || FAILED(dcomp_->CreateVisual(&visual_)) ||
        FAILED(visual_->SetContent(swapchain_.Get())) || FAILED(target_->SetRoot(visual_.Get())) || FAILED(dcomp_->Commit())) {
        error = "DirectComposition setup"; return false;
    }
    create_swapchain_views();
    return true;
}

// The game's colour space on our swap chain (HDR10 PQ, scRGB, sRGB), if the swap chain takes it - noted for the log
// either way: a refused HDR colour space shows the game's HDR pixels as SDR (grey, washed out).
void Renderer::apply_color_space(std::uint32_t color_space) {
    UINT support = 0;
    const auto cs = static_cast<DXGI_COLOR_SPACE_TYPE>(color_space);
    const bool can = SUCCEEDED(swapchain_->CheckColorSpaceSupport(cs, &support)) && (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT);
    const bool set = can && SUCCEEDED(swapchain_->SetColorSpace1(cs));
    color_space_ = color_space;
    char note[200];
    std::snprintf(note, sizeof(note), "output: format %u, colour space %u (%s) - %s", unsigned(swap_format_), unsigned(color_space),
                  color_space == 12 ? "HDR10 PQ" : color_space == 1 ? "scRGB" : color_space == 0 ? "sRGB" : "other",
                  set ? "set on the swap chain" : can ? "SetColorSpace1 FAILED" : "NOT SUPPORTED by the swap chain (shown as sRGB)");
    notes_.push_back(note);
}

// The game changed its picture format or colour space (HDR switched on or off, often after the swap chain was set
// up): the swap chain's buffers, the final pass and the colour space follow.
bool Renderer::set_output(DXGI_FORMAT game_format, std::uint32_t color_space) {
    const DXGI_FORMAT format = swapchain_format(game_format);
    if (format == swap_format_ && color_space == color_space_) return true;
    wait_idle();
    // (ReShade's effect runtime holds the back buffers and knows the colour space: made again after - see set_output_effects)
    const bool fx_attached = fx_ && fx_->attached();
    if (fx_attached) fx_->detach();
    struct Reattach {
        Renderer* r; bool on;
        ~Reattach() { if (on) r->fx_->attach(r->device_.Get(), r->queue_.Get(), r->swapchain_.Get(), r->color_space_); }
    } reattach{this, fx_attached};
    if (format != swap_format_) {
        if (FAILED(swapchain_->ResizeBuffers(3, width_, height_, format, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))) {
            notes_.push_back("output: could not switch the swap chain to format " + std::to_string(unsigned(format)));
            return false;
        }
        swap_format_ = format;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
        gd.pRootSignature = root_.Get();
        gd.VS = {blit_vs_->GetBufferPointer(), blit_vs_->GetBufferSize()};
        gd.PS = {blit_ps_->GetBufferPointer(), blit_ps_->GetBufferSize()};
        gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gd.SampleMask = UINT_MAX;
        gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gd.NumRenderTargets = 1; gd.RTVFormats[0] = swap_format_;
        gd.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> blit;
        if (SUCCEEDED(device_->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&blit)))) blit_ = blit;
        create_swapchain_views();
    }
    apply_color_space(color_space);
    return true;
}

void Renderer::create_swapchain_views() {
    for (UINT i = 0; i < 3; ++i) {
        ComPtr<ID3D12Resource> buffer;
        swapchain_->GetBuffer(i, IID_PPV_ARGS(&buffer));
        auto h = rtv_heap_->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * rtv_size_;
        device_->CreateRenderTargetView(buffer.Get(), nullptr, h);
    }
}

bool Renderer::resize(std::uint32_t width, std::uint32_t height) {
    if (width == width_ && height == height_) return true;
    wait_idle();
    const bool fx_attached = fx_ && fx_->attached();
    if (fx_attached) fx_->detach();  // (it holds the back buffers: made again at the new size)
    const bool resized = SUCCEEDED(swapchain_->ResizeBuffers(3, width, height, swap_format_, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT));
    if (resized) { width_ = width; height_ = height; create_swapchain_views(); }
    if (fx_attached) fx_->attach(device_.Get(), queue_.Get(), swapchain_.Get(), color_space_);
    return resized;
}

bool Renderer::set_output_effects(OutputEffects* fx) {
    if (fx_ == fx) return !fx || fx->attached();
    if (fx_) { wait_idle(); fx_->detach(); }
    fx_ = fx;
    return !fx_ || fx_->attach(device_.Get(), queue_.Get(), swapchain_.Get(), color_space_);
}

bool Renderer::create_pipelines(std::string& error) {
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 6};  // (the fifth and sixth: the frame counter's - kShaders, extra and extra2)
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &srv};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &uav};
    D3D12_ROOT_SIGNATURE_DESC rs{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, err;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_)))) {
        error = "root signature"; return false;
    }
    {
        // (every shader at once - see precompile; then each pipeline takes its own)
        std::vector<ShaderJob> jobs = shader_jobs();
        shader_report_ = precompile(jobs);
    }
    auto color = compile("cs_color", "cs_5_0", error), depth = compile("cs_depth", "cs_5_0", error);
    auto vs = compile("vs", "vs_5_0", error), ps = compile("ps", "ps_5_0", error);
    if (!color || !depth || !vs || !ps) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = root_.Get();
    cd.CS = {color->GetBufferPointer(), color->GetBufferSize()};
    if (FAILED(device_->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cs_color_)))) { error = "cs_color pso"; return false; }
    cd.CS = {depth->GetBufferPointer(), depth->GetBufferSize()};
    if (FAILED(device_->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cs_depth_)))) { error = "cs_depth pso"; return false; }
    g_profile.name(cs_color_.Get(), "cs_color"); g_profile.name(cs_depth_.Get(), "cs_depth");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
    gd.pRootSignature = root_.Get();
    gd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    gd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gd.SampleMask = UINT_MAX;
    gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = 1; gd.RTVFormats[0] = swap_format_;
    gd.SampleDesc.Count = 1;
    if (FAILED(device_->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&blit_)))) { error = "blit pso"; return false; }
    blit_vs_ = vs; blit_ps_ = ps;

    // Extrapolation passes: 32 constants, 4 SRVs, 2 UAVs.
    D3D12_DESCRIPTOR_RANGE xsrv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kXSrvCount, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE xuav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER xp[3]{};
    xp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; xp[0].Constants = {0, 0, 32};
    xp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; xp[1].DescriptorTable = {1, &xsrv};
    xp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; xp[2].DescriptorTable = {1, &xuav};
    D3D12_STATIC_SAMPLER_DESC linear{};
    linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linear.MaxLOD = D3D12_FLOAT32_MAX;
    linear.ShaderRegister = 0;
    linear.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC xrs{3, xp, 1, &linear, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    blob.Reset(); err.Reset();
    if (FAILED(D3D12SerializeRootSignature(&xrs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_x_)))) {
        error = "extrapolation root signature"; return false;
    }
    struct { const char* entry; ComPtr<ID3D12PipelineState>* pso; } xs[] = {
        {"cs_analyze", &cs_analyze_}, {"cs_reduce", &cs_reduce_},
        {"cs_hud", &cs_hud_}, {"cs_hud_world", &cs_hud_world_}, {"cs_mask", &cs_mask_}, {"cs_mask_smooth", &cs_mask_smooth_}, {"cs_clear_score", &cs_clear_score_}, {"cs_hudless_clear", &cs_hudless_clear_}, {"cs_hudless_count", &cs_hudless_count_},
        {"cs_hudless_score", &cs_hudless_score_}, {"cs_hudless_fill", &cs_hudless_fill_}, {"cs_layer_hud", &cs_layer_hud_}, {"cs_layer_check_clear", &cs_layer_check_clear_}, {"cs_layer_check", &cs_layer_check_}, {"cs_layer_keep", &cs_layer_keep_},
        {"cs_hud_count", &cs_hud_count_}, {"cs_clear_counts", &cs_clear_counts_}, {"cs_hud_apply", &cs_hud_apply_}, {"cs_hud_gate", &cs_hud_gate_}, {"cs_sample", &cs_sample_}, {"cs_camera_fill", &cs_camera_fill_}, {"cs_tint", &cs_tint_}, {"cs_rec_down", &cs_rec_down_}, {"cs_hud_tiles", &cs_hud_tiles_}, {"cs_hud_spread", &cs_hud_spread_},
        {"cs_scene_clear", &cs_scene_clear_}, {"cs_scene_accum", &cs_scene_accum_}, {"cs_scene_finish", &cs_scene_finish_},
        {"cs_scene_tiles", &cs_scene_tiles_}, {"cs_scene_hud", &cs_scene_hud_}, {"cs_scene_fill", &cs_scene_fill_}, {"cs_scene_grey", &cs_scene_grey_},
        {"cs_scene_grey_finish", &cs_scene_grey_finish_}, {"cs_scene_wash", &cs_scene_wash_}, {"cs_scene_wash_finish", &cs_scene_wash_finish_},
        {"cs_attached", &cs_attached_}, {"cs_probe_tiles", &cs_probe_tiles_}, {"cs_probe_clear", &cs_probe_clear_}, {"cs_probe_score", &cs_probe_score_}, {"cs_memory", &cs_memory_}, {"cs_mem_ratio", &cs_mem_ratio_}, {"cs_mem_relight", &cs_mem_relight_}, {"cs_gun_motion", &cs_gun_motion_}, {"cs_gun_check", &cs_gun_check_}, {"cs_ref_pick", &cs_ref_pick_}, {"cs_ref_frac", &cs_ref_frac_}, {"cs_depth_vec", &cs_depth_vec_}, {"cs_mem_mask", &cs_mem_mask_}, {"cs_share_weights", &cs_share_weights_}, {"cs_ref_raw", &cs_ref_raw_}, {"cs_share_rows", &cs_share_rows_}, {"cs_share_cols", &cs_share_cols_}, {"cs_hudless_ui", &cs_hudless_ui_}, {"cs_hudless_keep", &cs_hudless_keep_}, {"cs_ui_tiles", &cs_ui_tiles_}, {"cs_layer_unblend", &cs_layer_unblend_}, {"cs_layer_seam_clear", &cs_layer_seam_clear_}, {"cs_mem_vis", &cs_mem_vis_}, {"cs_ramp_rows", &cs_ramp_rows_}, {"cs_ramp", &cs_ramp_},
        {"cs_flow_luma", &cs_flow_luma_}, {"cs_flow_feat", &cs_flow_feat_}, {"cs_flow_search", &cs_flow_search_}, {"cs_flow_search_par", &cs_flow_search_par_},{"cs_flow_lk", &cs_flow_lk_},
        {"cs_flow_median", &cs_flow_median_}, {"cs_flow_motion", &cs_flow_motion_}, {"cs_flow_fill", &cs_flow_fill_},
        {"cs_ret_cells", &cs_ret_cells_}, {"cs_ret_cells_flat", &cs_ret_cells_flat_}, {"cs_ret_enclose", &cs_ret_enclose_}, {"cs_ret_layer", &cs_ret_layer_},
        {"cs_ret_align", &cs_ret_align_}, {"cs_ret_pick", &cs_ret_pick_}, {"cs_ret_args", &cs_ret_args_}, {"cs_ret_shift", &cs_ret_shift_}};
    for (auto& x : xs) {
        auto code = compile(x.entry, "cs_5_0", error, kShadersX);
        if (!code) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC xd{};
        xd.pRootSignature = root_x_.Get();
        xd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(device_->CreateComputePipelineState(&xd, IID_PPV_ARGS(x.pso->ReleaseAndGetAddressOf())))) { error = std::string(x.entry) + " pso"; return false; }
        g_profile.name(x.pso->Get(), x.entry);
    }
    // The XPAR warp and the moving objects: the same 32 constants (b0), 20 more (b1), 14 SRVs, 2 UAVs.
    D3D12_DESCRIPTOR_RANGE wsrv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kWSrvCount, 0, 0, 0};
    D3D12_ROOT_PARAMETER wp[4]{};
    wp[0] = xp[0];
    wp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; wp[1].Constants = {1, 0, kWConstants};
    wp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; wp[2].DescriptorTable = {1, &wsrv};
    wp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; wp[3].DescriptorTable = {1, &xuav};
    D3D12_ROOT_SIGNATURE_DESC wrs{4, wp, 1, &linear, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    blob.Reset(); err.Reset();
    if (FAILED(D3D12SerializeRootSignature(&wrs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
        FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_w_)))) {
        error = "warp root signature"; return false;
    }
    struct { const char* entry; ComPtr<ID3D12PipelineState>* pso; } ws[] = {
        {"cs_own_warp", &cs_own_warp_}, {"cs_own_warp_reset", &cs_own_warp_reset_}, {"cs_own_warp_lean", &cs_own_warp_lean_}, {"cs_own_warp_seek", &cs_own_warp_seek_}, {"cs_own_warp_args", &cs_own_warp_args_}, {"cs_own_warp_rest", &cs_own_warp_rest_}, {"cs_warp_claims_clear", &cs_warp_claims_clear_}, {"cs_warp_claim", &cs_warp_claim_}, {"cs_warp_beside", &cs_warp_beside_}, {"cs_warp_held", &cs_warp_held_}, {"cs_own_warp_up", &cs_own_warp_up_}, {"cs_gen_depth", &cs_gen_depth_}, {"cs_gen_unui", &cs_gen_unui_}, {"cs_obj_join_init", &cs_obj_join_init_}, {"cs_obj_join", &cs_obj_join_}, {"cs_obj_join_final", &cs_obj_join_final_}, {"cs_still", &cs_still_}, {"cs_hold_fill", &cs_hold_fill_}, {"cs_grow_init", &cs_grow_init_}, {"cs_grow_clear", &cs_grow_clear_}, {"cs_grow", &cs_grow_}, {"cs_grow_final", &cs_grow_final_}, {"cs_share_measure", &cs_share_measure_}, {"cs_share_blur", &cs_share_blur_}, {"cs_share_bins", &cs_share_bins_}, {"cs_share_final", &cs_share_final_}, {"cs_share_up", &cs_share_up_}, {"cs_share_seam", &cs_share_seam_}, {"cs_att_hist", &cs_att_hist_}, {"cs_share_resid", &cs_share_resid_}, {"cs_resid_blur", &cs_resid_blur_}, {"cs_own_up", &cs_own_up_}, {"cs_own_halo_h", &cs_own_halo_h_}, {"cs_own_halo_v", &cs_own_halo_v_}, {"cs_to_prev", &cs_to_prev_}, {"cs_fit_sums", &cs_fit_sums_}, {"cs_fit_total", &cs_fit_total_}, {"cs_tether_init", &cs_tether_init_}, {"cs_tether_step", &cs_tether_step_}, {"cs_tether_fine", &cs_tether_fine_}, {"cs_tether_final", &cs_tether_final_}, {"cs_tether_pick", &cs_tether_pick_}, {"cs_tether_reach0", &cs_tether_reach0_}, {"cs_tether_reach", &cs_tether_reach_}, {"cs_tether_need", &cs_tether_need_}, {"cs_tether_span", &cs_tether_span_}, {"cs_pp_init", &cs_pp_init_}, {"cs_pp_down", &cs_pp_down_}, {"cs_pp_up", &cs_pp_up_},
        {"cs_copy4", &cs_copy4_},
        {"cs_sten_clear", &cs_sten_clear_}, {"cs_sten_hist", &cs_sten_hist_}, {"cs_sten_cells", &cs_sten_cells_}, {"cs_sten_flood", &cs_sten_flood_},
        {"cs_sten_apply", &cs_sten_apply_}, {"cs_sten_count", &cs_sten_count_}, {"cs_sten_grow_init", &cs_sten_grow_init_}, {"cs_sten_grow", &cs_sten_grow_}, {"cs_sten_age", &cs_sten_age_}, {"cs_sten_close", &cs_sten_close_}, {"cs_sten_comp_clear", &cs_sten_comp_clear_}, {"cs_sten_comp_count", &cs_sten_comp_count_}, {"cs_sten_comp_max", &cs_sten_comp_max_}, {"cs_sten_prune", &cs_sten_prune_}, {"cs_sten_luma", &cs_sten_luma_}, {"cs_sten_elig", &cs_sten_elig_}, {"cs_sten_fringe", &cs_sten_fringe_}, {"cs_sten_fringe_apply", &cs_sten_fringe_apply_}};
    for (auto& x : ws) {
        auto code = compile(x.entry, "cs_5_0", error, kShadersX);
        if (!code) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC xd{};
        xd.pRootSignature = root_w_.Get();
        xd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(device_->CreateComputePipelineState(&xd, IID_PPV_ARGS(x.pso->ReleaseAndGetAddressOf())))) { error = std::string(x.entry) + " pso"; return false; }
        g_profile.name(x.pso->Get(), x.entry);
    }
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 2 * 16; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sums_)))) {
        error = "motion fit buffer"; return false;
    }
    bd.Width = 16 + 3 * kHudTileHalf;  // (the counts, the sparse detection's tile marks and levels - see cs_hud_count)
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&hud_counts_)))) {
        error = "HUD counter buffer"; return false;
    }
    bd.Width = 16;  // the held area's size (cs_grow_init)
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&grow_counts_)))) {
        error = "held area buffer"; return false;
    }
    bd.Width = 32;  // the blend space's seam sums, the layer's colour against the frame (cs_layer_unblend)
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&seam_counts_)))) {
        error = "HUD layer seam buffer"; return false;
    }
    bd.Width = 16;  // the HUD layer's check (cs_layer_check)
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&layer_counts_)))) {
        error = "HUD layer check buffer"; return false;
    }
    bd.Width = (kRetTrackN + 8) * 4;  // sight reticles: a sum per shift tried, the weight, the shift chosen (cs_ret_align), the window cells (cs_ret_args)
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&ret_buf_)))) {
        error = "reticle tracking buffer"; return false;
    }
    bd.Width = 300 * 4;  // the follow share's depth bands (cs_share_bins), and its diagnostics
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&share_bins_)))) {
        error = "follow share bands buffer"; return false;
    }
    bd.Width = 32;  // ...and the dispatches of its passes over the whole screen (cs_ret_args)
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&ret_args_)))) {
        error = "reticle dispatch buffer"; return false;
    }
    if (!dispatch_sig_) {
        D3D12_INDIRECT_ARGUMENT_DESC arg{}; arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sd{}; sd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS); sd.NumArgumentDescs = 1; sd.pArgumentDescs = &arg;
        if (FAILED(device_->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&dispatch_sig_)))) { error = "dispatch signature"; return false; }
    }
    bd.Width = kSceneFitBytes;
    if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&scene_fit_)))) {
        error = "scene HUD buffer"; return false;
    }
    D3D12_HEAP_PROPERTIES rbh{}; rbh.Type = D3D12_HEAP_TYPE_READBACK;
    bd.Width = kRing * 2 * 16; bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&fit_readback_)))) {
        error = "motion fit readback"; return false;
    }
    bd.Width = kRing * 4;
    if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&grow_readback_)))) {
        error = "held area readback"; return false;
    }
    bd.Width = kRing * 64;
    if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&probe_readback_)))) {
        error = "HUD learning readback"; return false;
    }
    {
        D3D12_RESOURCE_DESC pb = bd;
        pb.Width = 64; pb.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pb, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&probe_sums_)))) {
            error = "HUD learning buffer"; return false;
        }
    }
    bd.Width = kRing * 16;
    if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&layer_readback_)))) {
        error = "HUD layer check readback"; return false;
    }
    bd.Width = kRing * 32;
    if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&seam_readback_)))) {
        error = "HUD layer seam readback"; return false;
    }
    bd.Width = kRing * 16;
    if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&hud_readback_)))) {
        error = "HUD counter readback"; return false;
    }
    bd.Width = kRing * 32;
    if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&ret_args_readback_)))) {
        error = "reticle dispatch readback"; return false;
    }
    bd.Width = kRing * kShareDiagBytes;
    if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&share_readback_)))) {
        error = "follow share diagnostics readback"; return false;
    }
    return true;
}

void Renderer::set_x_srv(UINT index, PrivateId id, bool from_shown) {
    // (what the warp's table holds, for cs_own_warp_up's - see set_lowres_between)
    if (index >= kWSrv(kWWarp) && index < kWSrv(kWWarp) + kWSrvCount) warp_srv_[index - kWSrv(kWWarp)] = {id, from_shown};
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    const auto& p = from_shown ? shown(id) : private_[id];
    seam_read(id, &p != &private_[id]);
    if (warp_only_ && !p.texture && !made_here_[id]) ++handoff_missing_[id];
    d.Format = p.texture ? p.format : DXGI_FORMAT_R8G8B8A8_UNORM;
    // (the UI layer kept as its coverage, one channel: read as (0, 0, 0, a), as a UI layer)
    if (id == kPUi && p.format == DXGI_FORMAT_R8_UNORM)
        d.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0);
    device_->CreateShaderResourceView(p.texture.Get(), &d, cpu(note_desc(index, p.texture.Get())));
}

void Renderer::set_x_srv_back(UINT index, PrivateId id) {
    const Private& p = back_[id];
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    d.Format = p.texture ? p.format : DXGI_FORMAT_R8G8B8A8_UNORM;
    device_->CreateShaderResourceView(p.texture.Get(), &d, cpu(note_desc(index, p.texture.Get())));
}

void Renderer::set_x_uav(UINT index, PrivateId id) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    const auto& p = private_[id];
    seam_write(id);
    d.Format = p.texture ? p.format : DXGI_FORMAT_R8G8B8A8_UNORM;
    device_->CreateUnorderedAccessView(p.texture.Get(), nullptr, &d, cpu(note_desc(index, p.texture.Get())));
}

void Renderer::w_dispatch(ID3D12PipelineState* pso, const void* constants, const float w[kWConstants], UINT table, UINT groups_x, UINT groups_y) {
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    list_->SetComputeRootSignature(root_w_.Get());
    list_->SetPipelineState(pso);
    list_->SetComputeRoot32BitConstants(0, 32, constants, 0);
    list_->SetComputeRoot32BitConstants(1, kWConstants, w, 0);
    list_->SetComputeRootDescriptorTable(2, this->table(kWSrv(table), kWSrvCount));
    list_->SetComputeRootDescriptorTable(3, this->table(kWUav(table), 2));
    if (g_profile.skips(pso)) return;  // (development, FW_SKIP)
    g_profile.before(device_.Get(), list_.Get());
    list_->Dispatch(groups_x, groups_y, 1);
    g_profile.after(list_.Get(), pso);
}

void Renderer::w_dispatch_indirect(ID3D12PipelineState* pso, const void* constants, const float w[kWConstants], UINT table, ID3D12Resource* args) {
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    list_->SetComputeRootSignature(root_w_.Get());
    list_->SetPipelineState(pso);
    list_->SetComputeRoot32BitConstants(0, 32, constants, 0);
    list_->SetComputeRoot32BitConstants(1, kWConstants, w, 0);
    list_->SetComputeRootDescriptorTable(2, this->table(kWSrv(table), kWSrvCount));
    list_->SetComputeRootDescriptorTable(3, this->table(kWUav(table), 2));
    g_profile.before(device_.Get(), list_.Get());
    list_->ExecuteIndirect(dispatch_sig_.Get(), 1, args, 0, nullptr, 0);
    g_profile.after(list_.Get(), pso);
}

// The camera check's gate (cs_hud_gate): two dispatches' args.
bool Renderer::ensure_hud_gate() {
    if (hud_gate_args_ && dispatch_sig_) return true;
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 24; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (!hud_gate_args_ && FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                  IID_PPV_ARGS(&hud_gate_args_)))) return false;
    if (!dispatch_sig_) {
        D3D12_INDIRECT_ARGUMENT_DESC arg{}; arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sd{}; sd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS); sd.NumArgumentDescs = 1; sd.pArgumentDescs = &arg;
        if (FAILED(device_->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&dispatch_sig_)))) return false;
    }
    return true;
}

// The full warp's list (cs_own_warp_lean: a count, then one entry per 2x2 block of the output) and its dispatch.
bool Renderer::ensure_warp_list(UINT ow, UINT oh) {
    const UINT64 bytes = 16 + 4ull * ((ow + 1) / 2) * ((oh + 1) / 2);
    if (warp_list_ && warp_list_->GetDesc().Width >= bytes && warp_args_ && dispatch_sig_) return true;
    D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (!warp_list_ || warp_list_->GetDesc().Width < bytes) {
        warp_list_old_ = warp_list_;  // (a refresh in flight may still use it)
        warp_list_.Reset();
        if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&warp_list_)))) return false;
    }
    if (!warp_args_) {
        bd.Width = 16;
        if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&warp_args_)))) return false;
    }
    if (!dispatch_sig_) {
        D3D12_INDIRECT_ARGUMENT_DESC arg{}; arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sd{}; sd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS); sd.NumArgumentDescs = 1; sd.pArgumentDescs = &arg;
        if (FAILED(device_->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&dispatch_sig_)))) return false;
    }
    return true;
}

void Renderer::x_dispatch(ID3D12PipelineState* pso, const void* constants, UINT srv_table, UINT uav_table, UINT groups_x, UINT groups_y,
                          ID3D12Resource* args, UINT64 args_offset) {
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    list_->SetComputeRootSignature(root_x_.Get());
    list_->SetPipelineState(pso);
    // (flags, the last constant, bit 32768: the game's picture is linear scRGB - see seen() in the shaders)
    std::uint32_t c[32];
    std::memcpy(c, constants, sizeof(c));
    if (color_space_ == 1) c[31] |= 32768u;
    list_->SetComputeRoot32BitConstants(0, 32, c, 0);
    list_->SetComputeRootDescriptorTable(1, table(srv_table, kXSrvCount));
    list_->SetComputeRootDescriptorTable(2, table(uav_table, 2));
    g_profile.before(device_.Get(), list_.Get());
    if (args) list_->ExecuteIndirect(dispatch_sig_.Get(), 1, args, args_offset, nullptr, 0);
    else list_->Dispatch(groups_x, groups_y, 1);
    g_profile.after(list_.Get(), pso);
}

// Root constants of the compute passes (the renderer's header names the type).
struct XConstants {
    float clip_to_prev[16];
    std::uint32_t rect[4], grid[2], mv_size[2], out_size[2];
    float mv_scale[2], alpha, threshold;
    std::uint32_t groups_x, flags;
};
static_assert(sizeof(XConstants) == 32 * 4, "root constants");

void Renderer::fill_from_camera(const float clip_to_prev_clip[16], float scale_x, float scale_y) {
    const bool own = camera_scenery_ && own_motion_ && !partial_motion_;  // (development: see set_camera_scenery)
    if ((!partial_motion_ && !own) || (!own && !private_[kPMotionGame].texture) || !private_[kPMotion].texture || !private_[kPDepth].texture || scale_x == 0 || scale_y == 0) return;
    const UINT w = private_[kPMotion].width, h = private_[kPMotion].height;
    XConstants c{};
    c.flags = own ? 1u : 0u;
    if (own) c.threshold = camera_scenery_gate_ * camera_scenery_gate_;  // (the gate - see cs_camera_fill flag 1)
    if (own && camera_scenery_conf_ && private_[kPFlowB].texture) { c.flags |= 2u; c.out_size[0] = std::max(1u, w / 2); c.out_size[1] = std::max(1u, h / 2); }
    std::memcpy(c.clip_to_prev, clip_to_prev_clip, sizeof(c.clip_to_prev));
    const Rect2 r = last_depth_rect_.w ? last_depth_rect_ : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    c.grid[0] = w; c.grid[1] = h;
    c.mv_size[0] = w; c.mv_size[1] = h;
    c.mv_scale[0] = scale_x; c.mv_scale[1] = scale_y;
    if (!own) { c.alpha = partial_clear_[0]; c.threshold = partial_clear_[1]; }
    for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXCamFillSrv + i, kPDepth);
    if (!own) set_x_srv(kXCamFillSrv + 1, kPMotionGame);
    if (own && camera_scenery_conf_ && private_[kPFlowB].texture) set_x_srv(kXCamFillSrv + 2, kPFlowB);
    set_x_uav(kXCamFillUav + 0, kPMotion);
    set_x_uav(kXCamFillUav + 1, kPMotion);
    transition(private_[kPMotion], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    x_dispatch(cs_camera_fill_.Get(), &c, kXCamFillSrv, kXCamFillUav, (w + 7) / 8, (h + 7) / 8);
    transition(private_[kPMotion], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void Renderer::analyze_motion(const IngestedSource& src, const float clip_to_prev_clip[16], float scale_x, float scale_y, bool scale_valid,
                              bool depth_inverted, bool near_rule, bool turn_rule, std::uint64_t frame, float floor_pivot_depth) {
    game_vectors_ = src.has_motion && !src.motion_estimated && scale_valid;  // (the game's own motion vectors this frame - see infill_memory_)
    // (whether the follow share measured the frame taken in before this one - set again by this frame's: see cs_gun_motion's check)
    const bool share_before = share_measured_;
    share_measured_ = false;
    if (!src.has_depth || !src.has_motion) return;
    const auto& depth = private_[kPDepth];
    const UINT w = depth.width, h = depth.height, gx = (w + 7) / 8, gy = (h + 7) / 8;
    if (!ensure_private(kPObject, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)) return;
    if (partial_groups_ < gx * gy) {
        wait_idle();
        partials_.Reset();
        D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = UINT64(gx) * gy * 2 * 16; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&partials_)))) return;
        partial_groups_ = gx * gy;
    }
    // Descriptors are rewritten each time; the resources behind them only change after wait_idle.
    set_x_srv(kXAnalyzeSrv + 0, kPDepth);
    set_x_srv(kXAnalyzeSrv + 1, kPMotion);
    set_x_srv(kXAnalyzeSrv + 2, own_motion_ ? kPFlowB : kPDepth);  // (XPAR's own motion: which of it is trusted)
    for (UINT i = 3; i < kXSrvCount; ++i) set_x_srv(kXAnalyzeSrv + i, kPDepth);
    set_x_uav(kXAnalyzeUav + 0, kPObject);
    auto buffer_uav = [&](UINT index, ID3D12Resource* r, UINT elements) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; d.Format = DXGI_FORMAT_UNKNOWN;
        d.Buffer.NumElements = elements; d.Buffer.StructureByteStride = 16;
        device_->CreateUnorderedAccessView(r, nullptr, &d, cpu(note_desc(index, r)));
    };
    buffer_uav(kXAnalyzeUav + 1, partials_.Get(), partial_groups_ * 2);
    buffer_uav(kXReduceUav + 0, partials_.Get(), partial_groups_ * 2);
    buffer_uav(kXReduceUav + 1, sums_.Get(), 2);

    XConstants c{};
    std::memcpy(c.clip_to_prev, clip_to_prev_clip, sizeof(c.clip_to_prev));
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    c.grid[0] = w; c.grid[1] = h;
    c.mv_size[0] = private_[kPMotion].width; c.mv_size[1] = private_[kPMotion].height;
    c.mv_scale[0] = scale_x; c.mv_scale[1] = scale_y;
    analyzed_mv_scale_[0] = scale_x; analyzed_mv_scale_[1] = scale_y;
    c.threshold = 1.0f;
    c.groups_x = gx;
    c.flags = (scale_valid ? 1u : 0u) | (depth_inverted ? 16u : 0u) | (near_rule ? 0u : 64u) | (turn_rule ? 128u : 0u) |
              (floor_pivot_depth > 0 ? 512u : 0u) | (rig_check_ ? 2048u : 0u) | (mem_static_ ? 4096u : 0u);
    c.alpha = floor_pivot_depth;  // (the floor release's pivot depth; alpha is unused by this pass otherwise)
    if (own_motion_) { c.flags |= 2u; c.out_size[0] = std::max(1u, w / 2); c.out_size[1] = std::max(1u, h / 2); }  // (level 0 of the displacements)
    // (set_motion_reference: the depth the game's vectors explain, before anything reads it - cs_depth_vec, in place of the game's
    // where its own does not explain its vector. FW_DEPTH_VEC_OFF, development: the game's depth as it is)
    static const bool depth_vec_off = std::getenv("FW_DEPTH_VEC_OFF") != nullptr;
    if (motion_ref_ && scale_valid && !depth_vec_off && ensure_private(kPDepthVA, w, h, DXGI_FORMAT_R32_FLOAT) &&
        ensure_private(kPDepthVB, w, h, DXGI_FORMAT_R32_FLOAT)) {
        const PrivateId chain[6] = {kPDepth, kPDepthVA, kPDepthVB, kPDepthVA, kPDepthVB, kPDepth};
        XConstants v = c;
        for (UINT pass = 0; pass < 5; ++pass) {
            const UINT srv = kXDepthVec + pass * 8, uav = srv + 6;
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(srv + i, chain[pass]);
            set_x_srv(srv + 1, kPMotion);
            set_x_uav(uav + 0, chain[pass + 1]); set_x_uav(uav + 1, chain[pass + 1]);
            transition(private_[chain[pass]], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[chain[pass + 1]], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            v.groups_x = 16u >> pass;
            x_dispatch(cs_depth_vec_.Get(), &v, srv, uav, gx, gy);
        }
        transition(private_[kPDepth], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    transition(private_[kPObject], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    x_dispatch(cs_analyze_.Get(), &c, kXAnalyzeSrv, kXAnalyzeUav, gx, gy);
    D3D12_RESOURCE_BARRIER uav{}; uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uav.UAV.pResource = partials_.Get();
    list_->ResourceBarrier(1, &uav);
    c.groups_x = gx * gy;
    x_dispatch(cs_reduce_.Get(), &c, kXAnalyzeSrv, kXReduceUav, 1, 1);
    auto to_copy = transition_barrier(sums_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list_->ResourceBarrier(1, &to_copy);
    list_->CopyBufferRegion(fit_readback_.Get(), UINT64(frame_index_) * 32, sums_.Get(), 0, 32);
    std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
    list_->ResourceBarrier(1, &to_copy);
    transition(private_[kPObject], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // (set_held_between: the attached pixels' mean motion - see cs_gun_sum)
    gun_built_ = false;
    ref_built_ = ref_frac_built_ = false;
    // (set_motion_reference: the attached mask and the motion between game frames both from the game's vectors - cs_ref_pick -
    // in place of cs_gun_motion here and cs_attached in build_no_warp_mask)
    if (motion_ref_ && ensure_private(kPGunMove, w, h, DXGI_FORMAT_R16G16_FLOAT) && ensure_private(kPAttached, w, h, DXGI_FORMAT_R8_UNORM)) {
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXGunSrv + i, kPDepth);
        set_x_srv(kXGunSrv + 1, kPMotion);
        set_x_uav(kXGunUav + 0, kPAttached); set_x_uav(kXGunUav + 1, kPGunMove);
        transition(private_[kPAttached], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(private_[kPGunMove], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // (every pixel the whole camera warp - one image, its order kept - and the rest of its motion between the two frames, flag
        // 2097152. FW_REF_SHARE, development: each its share instead - parts of one body took different shares and, the camera
        // shown not as it moved last, split apart: the wall's flashlight glow in the gap across Leon's shoulder, seq_23 162)
        static const bool ref_share = std::getenv("FW_REF_SHARE") != nullptr, ref_world = std::getenv("FW_REF_WORLD") != nullptr;
        const std::uint32_t flags0 = c.flags;
        if (ref_world) c.flags |= 2097152u;
        // (the default: the shares smoothed - cs_share_weights / rows / cols - then read by cs_ref_pick and cs_ref_frac, t2, flag
        // 8388608. FW_REF_SHARE: as measured; FW_REF_WORLD: the whole warp)
        if (!ref_share && !ref_world && ensure_private(kPShareSm, w, h, DXGI_FORMAT_R32G32_FLOAT) &&
            ensure_private(kPShareSmA, w, h, DXGI_FORMAT_R16G16_FLOAT)) {
            auto table = [&](UINT n, PrivateId t0, PrivateId u0, PrivateId u1) {
                const UINT srv = kXShareSm + n * 8;
                for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(srv + i, t0);
                if (t0 == kPDepth) set_x_srv(srv + 1, kPMotion);
                set_x_uav(srv + 6, u0); set_x_uav(srv + 7, u1);
                return srv;
            };
            D3D12_RESOURCE_BARRIER sb{}; sb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; sb.UAV.pResource = private_[kPShareSm].texture.Get();
            transition(private_[kPShareSm], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(private_[kPShareSmA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            UINT t = table(0, kPDepth, kPShareSm, kPShareSm);
            x_dispatch(cs_ref_raw_.Get(), &c, t, t + 6, (w + 7) / 8, (h + 7) / 8);
            t = table(1, kPDepth, kPShareSm, kPShareSmA);
            x_dispatch(cs_share_weights_.Get(), &c, t, t + 6, (w + 7) / 8, (h + 7) / 8);
            transition(private_[kPShareSmA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            for (UINT k = 0; k < 4; ++k) {
                list_->ResourceBarrier(1, &sb);
                t = table(2 + k, kPShareSmA, kPShareSm, kPShareSm);
                const bool rows = (k & 1) == 0;
                x_dispatch((rows ? cs_share_rows_ : cs_share_cols_).Get(), &c, t, t + 6, ((rows ? c.rect[3] : c.rect[2]) + 63) / 64, 1);
            }
            transition(private_[kPShareSm], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            set_x_srv(kXGunSrv + 2, kPShareSm);
            c.flags |= 8388608u;
        }
        static const bool rest_all = std::getenv("FW_REST_ALL") != nullptr;
        if (rest_all) c.flags |= 4194304u;
        x_dispatch(cs_ref_pick_.Get(), &c, kXGunSrv, kXGunUav, (w + 7) / 8, (h + 7) / 8);
        transition(private_[kPAttached], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[kPGunMove], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        gun_built_ = true;
        ref_built_ = true;
        // (the share of every pixel - cs_ref_frac - into the stretch's follow texture; its own passes do not run then, so its slots
        // are this one's: see build_no_warp_mask)
        if (ensure_private(kPRamp, w, h, DXGI_FORMAT_R16_FLOAT)) {
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXRampSrv + i, kPDepth);
            set_x_srv(kXRampSrv + 1, kPMotion);
            if (c.flags & 8388608u) set_x_srv(kXRampSrv + 2, kPShareSm);
            set_x_uav(kXRampUav + 0, kPRamp); set_x_uav(kXRampUav + 1, kPRamp);
            transition(private_[kPRamp], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            x_dispatch(cs_ref_frac_.Get(), &c, kXRampSrv, kXRampUav, (w + 7) / 8, (h + 7) / 8);
            transition(private_[kPRamp], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ref_frac_built_ = true;
        }
        c.flags = flags0;
        ++held_stats_.sums;
    } else if (held_between_ && ensure_private(kPGunMove, w, h, DXGI_FORMAT_R16G16_FLOAT)) {
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXGunSrv + i, kPDepth);
        set_x_srv(kXGunSrv + 0, kPObject);
        set_x_srv(kXGunSrv + 1, kPMotion);
        set_x_uav(kXGunUav + 0, kPGunMove); set_x_uav(kXGunUav + 1, kPGunMove);
        transition(private_[kPGunMove], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // (each vector checked against the frame before - cs_gun_check: the follow share's sums of that frame, the ones its
        // next measure reads. Only when it measured the frame taken in before this one, at this size: otherwise unchecked)
        XConstants g = c;
        const PrivateId before = share_flip_ ? kPShareB : kPShareA;
        static const bool gun_check_off = std::getenv("FW_GUN_CHECK_OFF") != nullptr;  // (development: the vectors as they are)
        if (!gun_check_off && share_before && private_[before].texture && private_[before].width == (c.rect[2] + 1) / 2 &&
            private_[before].height == (c.rect[3] + 1) / 2 && ensure_private(kPGunFlag, w, h, DXGI_FORMAT_R8_UNORM)) {
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXGunCheckSrv + i, kPDepth);
            set_x_srv(kXGunCheckSrv + 0, kPObject);
            set_x_srv(kXGunCheckSrv + 1, kPMotion);
            set_x_srv(kXGunCheckSrv + 3, before);
            set_x_uav(kXGunCheckUav + 0, kPGunFlag); set_x_uav(kXGunCheckUav + 1, kPGunFlag);
            transition(private_[before], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[kPGunFlag], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            x_dispatch(cs_gun_check_.Get(), &g, kXGunCheckSrv, kXGunCheckUav, gx, gy);
            transition(private_[kPGunFlag], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            set_x_srv(kXGunSrv + 4, kPGunFlag);
            g.flags |= 8192u;
        }
        x_dispatch(cs_gun_motion_.Get(), &g, kXGunSrv, kXGunUav, gx, gy);
        transition(private_[kPGunMove], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        gun_built_ = true;
        ++held_stats_.sums;
    }
    fit_pending_[frame_index_] = true;
    fit_frame_[frame_index_] = frame;
}

// The projection's depth terms (row vectors: clip z = vz a + b, clip w = vz c + e) for view_w in the shaders.
static void projection_terms(const float view_to_clip[16], float out[4]) {
    out[0] = view_to_clip[10]; out[1] = view_to_clip[14]; out[2] = view_to_clip[11]; out[3] = view_to_clip[15];
}

// StencilMask=1: which stencil values mark characters, from a frame's histogram (cs_sten_hist) - the share of each value's pixels the
// analysis finds attached to the camera, summed over frames (fading, ~30 frames). Only frames where the analysis finds anything attached
// (a turn: still, it finds nothing) count, fading over ~200 of them (the clothes of a player among enemies went from 0 to 1 attached frame to
// frame). Stopgaps: the least size (0.1% of the picture - a lamp's 0.05% marked apart was taken), the frames' (0.2% attached).
void Renderer::sten_learn(const std::uint32_t* counts) {
    double all = 0, attached = 0;
    for (int v = 0; v < 256; ++v) { all += counts[v]; attached += counts[256 + v]; }
    // (found: the player's cells this frame - 4 at least; a stopgap)
    sten_found_ = counts[512] >= 4;
    sten_turning_ = all > 0 && attached >= 0.002 * all;
    if (!sten_turning_) return;
    for (int v = 0; v < 256; ++v) {
        sten_n_[v] = sten_n_[v] * 0.995 + counts[v];
        sten_a_[v] = sten_a_[v] * 0.995 + counts[256 + v];
    }
    sten_total_ = sten_total_ * 0.995 + all;
    // (the scenery's value: the least attached of those big enough - Requiem: 0, never attached, against 0.4-1.0 for the characters'
    // values. Not the most common one: a close-up of the character in a scripted sequence made its clothes the most common, they were
    // dropped and taken again frame after frame. A value is the characters' at a quarter attached; kept while clearly more attached than
    // the scenery's, 4 times and 1% at least - the clothes of a player among enemies were attached none of 100 frames in a row. Stopgaps)
    double scenery = 1;
    for (int v = 0; v < 256; ++v)
        if (sten_n_[v] >= 0.001 * sten_total_) scenery = std::min(scenery, sten_a_[v] / sten_n_[v]);
    for (int v = 0; v < 256; ++v) {
        const bool in = (sten_set_[v >> 5] >> (v & 31)) & 1u;
        const double share = sten_n_[v] > 0 ? sten_a_[v] / sten_n_[v] : 0;
        const bool keep = sten_n_[v] >= 0.001 * sten_total_ && share > (in ? std::max(4 * scenery, 0.01) : std::max(4 * scenery, 0.25));
        if (keep) sten_set_[v >> 5] |= 1u << (v & 31);
        else sten_set_[v >> 5] &= ~(1u << (v & 31));
    }
}

void Renderer::stencil_character(const IngestedSource& src, const float view_to_clip[16], const float clip_to_prev[16], float scale_x,
                                  float scale_y, bool scale_valid, bool depth_inverted) {
    const bool had = sten_prev_;
    sten_prev_ = false;
    if (!src.has_stencil || !src.has_depth || !src.has_motion) { sten_found_ = false; return; }
    const auto& object = private_[kPObject];
    if (!object.texture || !private_[kPStencil].texture || object.width != private_[kPStencil].width || object.height != private_[kPStencil].height ||
        object.width != private_[kPDepth].width || object.height != private_[kPDepth].height) { sten_found_ = false; return; }
    const UINT w = object.width, h = object.height, cw = (w + 7) / 8, ch = (h + 7) / 8;
    if (!sten_hist_) {
        D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 2080; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sten_hist_)))) return;
        D3D12_HEAP_PROPERTIES rbh{}; rbh.Type = D3D12_HEAP_TYPE_READBACK;
        bd.Width = kRing * 2080; bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(device_->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&sten_readback_)))) {
            sten_hist_.Reset(); return;
        }
    }
    const bool fresh_mask = !private_[kPStenMask].texture || private_[kPStenMask].width != w || private_[kPStenMask].height != h;
    const UINT hw = (w + 1) / 2, hh = (h + 1) / 2;
    if (!ensure_private(kPStenCellsA, cw, ch, DXGI_FORMAT_R32G32B32A32_FLOAT) || !ensure_private(kPStenCellsB, cw, ch, DXGI_FORMAT_R32G32B32A32_FLOAT) ||
        !ensure_private(kPStenMask, w, h, DXGI_FORMAT_R8_UNORM) || !ensure_private(kPStenGrowA, hw, hh, DXGI_FORMAT_R32G32_FLOAT) ||
        !ensure_private(kPStenGrowB, hw, hh, DXGI_FORMAT_R32G32_FLOAT)) return;
    const bool fresh_age = !private_[kPStenAge].texture || private_[kPStenAge].width != cw || private_[kPStenAge].height != ch;
    if (!ensure_private(kPStenAge, cw, ch, DXGI_FORMAT_R32_FLOAT)) return;
    XConstants c{};
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    c.grid[0] = w; c.grid[1] = h;
    c.mv_size[0] = private_[kPMotion].width; c.mv_size[1] = private_[kPMotion].height;
    c.mv_scale[0] = scale_x; c.mv_scale[1] = scale_y;
    c.flags = scale_valid ? 1u : 0u;
    c.out_size[0] = cw; c.out_size[1] = ch;
    std::memcpy(c.clip_to_prev, clip_to_prev, sizeof(c.clip_to_prev));
    if (depth_inverted) c.flags |= 16u;  // (the floor test - see sc_floor)
    XConstants g = c;  // (the half grid's passes)
    g.out_size[0] = hw; g.out_size[1] = hh;
    float wc[kWConstants] = {};
    for (int k = 0; k < 16; ++k) wc[k] = float((sten_set_[k >> 1] >> ((k & 1) * 16)) & 0xFFFFu);
    projection_terms(view_to_clip, wc + 16);
    wc[20] = sten_turning_ ? 1.0f : 0.0f;
    wc[21] = had && !fresh_mask ? 1.0f : 0.0f;
    wc[22] = sten_found_ ? 1.0f : 0.0f;
    // (held away from the player: only after 20 game frames in a row in the same place - a stopgap)
    wc[23] = 20.0f;
    wc[24] = fresh_age ? 1.0f : 0.0f;
    auto table = [&](UINT t, std::initializer_list<PrivateId> srvs) {
        for (UINT k = 0; k < kWSrvCount; ++k) set_x_srv(kWSrv(t) + k, kPDepth);
        UINT k = 0;
        for (const PrivateId id : srvs) set_x_srv(kWSrv(t) + k++, id);
    };
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; ud.Format = DXGI_FORMAT_UNKNOWN;
    ud.Buffer.NumElements = 520; ud.Buffer.StructureByteStride = 4;  // ([0, 512) the histogram, [512] the player's cells, [513] [514] its sums)
    // The histogram (sten_learn, read back a few frames later).
    table(kWStenHist, {kPStencil, kPObject});
    device_->CreateUnorderedAccessView(sten_hist_.Get(), nullptr, &ud, cpu(note_desc(kWUav(kWStenHist) + 0, sten_hist_.Get())));
    device_->CreateUnorderedAccessView(sten_hist_.Get(), nullptr, &ud, cpu(note_desc(kWUav(kWStenHist) + 1, sten_hist_.Get())));
    w_dispatch(cs_sten_clear_.Get(), &c, wc, kWStenHist, 9, 1);
    D3D12_RESOURCE_BARRIER uav{}; uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uav.UAV.pResource = sten_hist_.Get();
    list_->ResourceBarrier(1, &uav);
    w_dispatch(cs_sten_hist_.Get(), &c, wc, kWStenHist, (w + 15) / 16, (h + 15) / 16);
    bool any = false;
    for (auto bits : sten_set_) any = any || bits;
    if (any) {
        // The cells, the player's spread over the marked ones (an even number of steps: back in A), the analysis changed.
        table(kWStenCells, {kPStencil, kPDepth, kPObject, kPMotion, kPStenMask});
        set_x_uav(kWUav(kWStenCells) + 0, kPStenCellsA);
        device_->CreateUnorderedAccessView(sten_hist_.Get(), nullptr, &ud, cpu(note_desc(kWUav(kWStenCells) + 1, sten_hist_.Get())));
        list_->ResourceBarrier(1, &uav);
        transition(private_[kPStenCellsA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_sten_cells_.Get(), &c, wc, kWStenCells, cw, ch);
        transition(private_[kPStenCellsA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        table(kWStenFloodAB, {kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPStenCellsA});
        set_x_uav(kWUav(kWStenFloodAB) + 0, kPStenCellsB); set_x_uav(kWUav(kWStenFloodAB) + 1, kPStenCellsB);
        table(kWStenFloodBA, {kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPStenCellsB});
        set_x_uav(kWUav(kWStenFloodBA) + 0, kPStenCellsA); set_x_uav(kWUav(kWStenFloodBA) + 1, kPStenCellsA);
        // (passes: across the picture's groups of 16x16 cells and back - see cs_sten_flood)
        const UINT steps = ((std::max(cw, ch) + 15) / 16 * 2 + 2) & ~1u;
        for (UINT k = 0; k < steps; ++k) {
            const bool ab = (k & 1) == 0;
            auto& to = private_[ab ? kPStenCellsB : kPStenCellsA];
            transition(to, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_sten_flood_.Get(), &c, wc, ab ? kWStenFloodAB : kWStenFloodBA, (cw + 15) / 16, (ch + 15) / 16);
            transition(to, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        // The pieces carried over by themselves dropped (see cs_sten_prune).
        const UINT pieces = cw * ch + 2;
        if (!sten_comp_ || sten_comp_n_ != pieces) {
            D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = UINT64(pieces) * 4; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            static std::vector<ComPtr<ID3D12Resource>> replaced;  // (a size change: the old one may still be in flight - kept)
            if (sten_comp_) replaced.push_back(sten_comp_);
            sten_comp_.Reset();
            if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sten_comp_)))) return;
            sten_comp_n_ = pieces;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC pd = ud;
        pd.Buffer.NumElements = pieces;
        table(kWStenComp, {kPDepth, kPDepth, kPStenCellsA});
        device_->CreateUnorderedAccessView(sten_comp_.Get(), nullptr, &pd, cpu(note_desc(kWUav(kWStenComp) + 0, sten_comp_.Get())));
        device_->CreateUnorderedAccessView(sten_comp_.Get(), nullptr, &pd, cpu(note_desc(kWUav(kWStenComp) + 1, sten_comp_.Get())));
        table(kWStenPrune, {kPDepth});
        set_x_uav(kWUav(kWStenPrune) + 0, kPStenCellsA);
        device_->CreateUnorderedAccessView(sten_comp_.Get(), nullptr, &pd, cpu(note_desc(kWUav(kWStenPrune) + 1, sten_comp_.Get())));
        D3D12_RESOURCE_BARRIER comp{}; comp.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; comp.UAV.pResource = sten_comp_.Get();
        w_dispatch(cs_sten_comp_clear_.Get(), &c, wc, kWStenComp, (pieces + 63) / 64, 1);
        list_->ResourceBarrier(1, &comp);
        w_dispatch(cs_sten_comp_count_.Get(), &c, wc, kWStenComp, (cw + 7) / 8, (ch + 7) / 8);
        list_->ResourceBarrier(1, &comp);
        w_dispatch(cs_sten_comp_max_.Get(), &c, wc, kWStenComp, (cw + 7) / 8, (ch + 7) / 8);
        list_->ResourceBarrier(1, &comp);
        transition(private_[kPStenCellsA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_sten_prune_.Get(), &c, wc, kWStenPrune, (cw + 7) / 8, (ch + 7) / 8);
        transition(private_[kPStenCellsA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // What the game leaves unmarked grown from the player (half grid; ping-pong, an even number of passes: back in A).
        table(kWStenGrowInit, {kPStencil, kPDepth, kPStenCellsA, kPMotion, kPStenMask, kPObject});
        set_x_uav(kWUav(kWStenGrowInit) + 0, kPStenGrowA); set_x_uav(kWUav(kWStenGrowInit) + 1, kPStenGrowA);
        transition(private_[kPStenGrowA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_sten_grow_init_.Get(), &g, wc, kWStenGrowInit, (hw + 7) / 8, (hh + 7) / 8);
        transition(private_[kPStenGrowA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        table(kWStenGrowAB, {kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPStenGrowA});
        set_x_uav(kWUav(kWStenGrowAB) + 0, kPStenGrowB); set_x_uav(kWUav(kWStenGrowAB) + 1, kPStenGrowB);
        table(kWStenGrowBA, {kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPStenGrowB});
        set_x_uav(kWUav(kWStenGrowBA) + 0, kPStenGrowA); set_x_uav(kWUav(kWStenGrowBA) + 1, kPStenGrowA);
        for (UINT k = 0; k < 4; ++k) {  // (4 passes: 64 half grid pixels across groups at least - 128 rendered)
            const bool ab = (k & 1) == 0;
            auto& to = private_[ab ? kPStenGrowB : kPStenGrowA];
            transition(to, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_sten_grow_.Get(), &g, wc, ab ? kWStenGrowAB : kWStenGrowBA, (hw + 15) / 16, (hh + 15) / 16);
            transition(to, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        table(kWStenAge, {kPStencil, kPDepth, kPStenCellsA, kPDepth, kPDepth, kPObject});
        set_x_uav(kWUav(kWStenAge) + 0, kPStenAge); set_x_uav(kWUav(kWStenAge) + 1, kPStenAge);
        transition(private_[kPStenAge], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_sten_age_.Get(), &c, wc, kWStenAge, cw, ch);
        transition(private_[kPStenAge], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        table(kWStenApply, {kPStencil, kPDepth, kPStenCellsA, kPStenAge, kPDepth, kPStenGrowA});
        set_x_uav(kWUav(kWStenApply) + 0, kPObject); set_x_uav(kWUav(kWStenApply) + 1, kPStenMask);
        transition(private_[kPObject], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(private_[kPStenMask], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_sten_apply_.Get(), &c, wc, kWStenApply, (w + 7) / 8, (h + 7) / 8);
        transition(private_[kPStenMask], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        table(kWStenClose, {kPStencil, kPDepth, kPDepth, kPDepth, kPStenMask});
        set_x_uav(kWUav(kWStenClose) + 0, kPObject); set_x_uav(kWUav(kWStenClose) + 1, kPObject);
        D3D12_RESOURCE_BARRIER object_written{}; object_written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; object_written.UAV.pResource = private_[kPObject].texture.Get();
        list_->ResourceBarrier(1, &object_written);
        w_dispatch(cs_sten_close_.Get(), &c, wc, kWStenClose, (w + 7) / 8, (h + 7) / 8);
        // The fringe drawn over the picture without depth (see cs_sten_elig): this frame's brightness, which pixels may join, grown from
        // the player, held.
        const auto& colour = private_[kPBackbuffer];
        const bool fresh_fringe = !private_[kPStenLumaA].texture || private_[kPStenLumaA].width != w || private_[kPStenLumaA].height != h;
        // (development only, FW_STEN_FRINGE: in replay it held a 10-20 px halo of scenery beside the player and missed the strands it was
        // for - the colour's stay-or-follow test is too noisy at the player's edge)
        static const bool fringe_on = std::getenv("FW_STEN_FRINGE") != nullptr;
        if (fringe_on && colour.texture && ensure_private(kPStenLumaA, w, h, DXGI_FORMAT_R16_FLOAT) && ensure_private(kPStenLumaB, w, h, DXGI_FORMAT_R16_FLOAT) &&
            ensure_private(kPStenElig, w, h, DXGI_FORMAT_R8_UNORM) && ensure_private(kPStenFringeA, w, h, DXGI_FORMAT_R8_UNORM) &&
            ensure_private(kPStenFringeB, w, h, DXGI_FORMAT_R8_UNORM)) {
            if (fresh_fringe) sten_fringe_valid_ = false;
            sten_flip_ = !sten_flip_;
            const PrivateId luma_now = sten_flip_ ? kPStenLumaB : kPStenLumaA, luma_prev = sten_flip_ ? kPStenLumaA : kPStenLumaB;
            const PrivateId fringe_now = sten_flip_ ? kPStenFringeB : kPStenFringeA, fringe_prev = sten_flip_ ? kPStenFringeA : kPStenFringeB;
            wc[25] = sten_fringe_valid_ ? 1.0f : 0.0f;
            table(kWStenLuma, {kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPBackbuffer});
            set_x_uav(kWUav(kWStenLuma) + 0, luma_now); set_x_uav(kWUav(kWStenLuma) + 1, luma_now);
            transition(private_[luma_now], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_sten_luma_.Get(), &c, wc, kWStenLuma, (w + 7) / 8, (h + 7) / 8);
            transition(private_[luma_now], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (sten_fringe_valid_) {
                table(kWStenElig, {kPDepth, kPDepth, kPStenCellsA, kPMotion, kPStenMask, kPDepth, kPDepth, luma_now, luma_prev, fringe_prev});
                set_x_uav(kWUav(kWStenElig) + 0, kPStenElig); set_x_uav(kWUav(kWStenElig) + 1, kPStenElig);
                transition(private_[kPStenElig], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                w_dispatch(cs_sten_elig_.Get(), &c, wc, kWStenElig, (w + 7) / 8, (h + 7) / 8);
                transition(private_[kPStenElig], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                table(kWStenFringe, {kPDepth, kPDepth, kPDepth, kPDepth, kPStenMask, kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPStenElig});
                set_x_uav(kWUav(kWStenFringe) + 0, fringe_now); set_x_uav(kWUav(kWStenFringe) + 1, fringe_now);
                transition(private_[fringe_now], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                w_dispatch(cs_sten_fringe_.Get(), &c, wc, kWStenFringe, (w + 15) / 16, (h + 15) / 16);
                transition(private_[fringe_now], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                table(kWStenFringeApply, {kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, kPDepth, fringe_now});
                set_x_uav(kWUav(kWStenFringeApply) + 0, kPObject); set_x_uav(kWUav(kWStenFringeApply) + 1, kPObject);
                list_->ResourceBarrier(1, &object_written);
                w_dispatch(cs_sten_fringe_apply_.Get(), &c, wc, kWStenFringeApply, (w + 7) / 8, (h + 7) / 8);
            }
            sten_fringe_valid_ = true;
        }
        transition(private_[kPObject], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        table(kWStenCount, {kPDepth, kPDepth, kPStenCellsA});
        device_->CreateUnorderedAccessView(sten_hist_.Get(), nullptr, &ud, cpu(note_desc(kWUav(kWStenCount) + 0, sten_hist_.Get())));
        device_->CreateUnorderedAccessView(sten_hist_.Get(), nullptr, &ud, cpu(note_desc(kWUav(kWStenCount) + 1, sten_hist_.Get())));
        list_->ResourceBarrier(1, &uav);
        w_dispatch(cs_sten_count_.Get(), &c, wc, kWStenCount, (cw + 7) / 8, (ch + 7) / 8);
        sten_prev_ = true;
    }
    auto to_copy = transition_barrier(sten_hist_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list_->ResourceBarrier(1, &to_copy);
    list_->CopyBufferRegion(sten_readback_.Get(), UINT64(frame_index_) * 2080, sten_hist_.Get(), 0, 2080);
    std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
    list_->ResourceBarrier(1, &to_copy);
    sten_pending_[frame_index_] = true;
}

bool Renderer::has_generated() const {
    for (int id = kPGen0; id <= kPGenZ2; ++id)
        if (private_[id].texture || front_[id].texture || back_[id].texture) return true;
    for (int slot = 0; slot < kSlots; ++slot)
        for (int i = 0; i < kMaxGenerated; ++i) if (shared_[slot][kGen0 + i].resource) return true;
    return false;
}

void Renderer::release_reticle_layers() {
    if (ret_create_) {
        while (!ret_create_->done.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ret_create_.reset();
    }
    ret_window_seen_ = false;
    ret_seen_bits_ = 0;
    retire(kPRetA); retire(kPRetB);
}

void Renderer::release_memory() {
    mem_last_ = shown_.mem = mem_pending_ = -1;
    for (const PrivateId id : {kPMem0, kPMem1, kPMemZ0, kPMemZ1, kPMemVis, kPMemF0, kPMemF1, kPMemFZ0, kPMemFZ1, kPMemRatio}) retire(id);
    mem_front_valid_ = false;
}

void Renderer::release_generated() {
    wait_idle();
    for (int id = kPGen0; id <= kPGenZ2; ++id) private_[id] = Private{}, front_[id] = Private{}, back_[id] = Private{};
    for (int slot = 0; slot < kSlots; ++slot)
        for (int i = 0; i < kMaxGenerated; ++i) {
            shared_[slot][kGen0 + i] = SharedTex{};
            srv_resource_[kSrcSrv + slot * kTexCount + kGen0 + i] = nullptr;
        }
}

void Renderer::prepare_generated(const IngestedSource& src, float scale_x, float scale_y, bool scale_valid, bool use_ui_tags,
                                 bool depth_inverted) {
    if (!src.generated || !src.has_depth || !private_[kPDepth].texture) return;
    const auto& depth = private_[kPDepth];
    const UINT w = depth.width, h = depth.height;
    const bool motion = src.has_motion && !src.motion_estimated && private_[kPMotion].texture;
    const bool unui = use_ui_tags && src.has_hudless && src.has_ui && private_[kPHudless].texture && private_[kPUi].texture;
    XConstants c{};
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    c.grid[0] = w; c.grid[1] = h;
    c.mv_size[0] = motion ? private_[kPMotion].width : 1; c.mv_size[1] = motion ? private_[kPMotion].height : 1;
    c.mv_scale[0] = scale_x; c.mv_scale[1] = scale_y;
    c.flags = (motion && scale_valid ? 1u : 0u) | (depth_inverted ? 16u : 0u);
    float wc[kWConstants] = {};
    for (int i = 0; i < src.generated; ++i) {
        const auto z = static_cast<PrivateId>(kPGenZ0 + i), colour = static_cast<PrivateId>(kPGen0 + i);
        if (!ensure_private(z, w, h, DXGI_FORMAT_R32_FLOAT) || !private_[colour].texture) return;
        c.alpha = float(src.gen_index[i]) / float(src.per_frame + 1);
        const UINT d = kWGenDepth0 + i;
        for (UINT k = 0; k < kWSrvCount; ++k) set_x_srv(kWSrv(d) + k, kPDepth);
        if (motion) set_x_srv(kWSrv(d) + 1, kPMotion);
        set_x_uav(kWUav(d) + 0, z); set_x_uav(kWUav(d) + 1, z);
        transition(private_[z], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_gen_depth_.Get(), &c, wc, d, (w + 7) / 8, (h + 7) / 8);
        transition(private_[z], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (unui && private_[kPUi].width == private_[colour].width && private_[kPUi].height == private_[colour].height) {
            XConstants u = c;
            u.out_size[0] = private_[colour].width; u.out_size[1] = private_[colour].height;
            const UINT t = kWGenUi0 + i;
            for (UINT k = 0; k < kWSrvCount; ++k) set_x_srv(kWSrv(t) + k, kPUi);
            set_x_srv(kWSrv(t) + 1, kPHudless);
            set_x_uav(kWUav(t) + 0, colour); set_x_uav(kWUav(t) + 1, colour);
            transition(private_[colour], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_gen_unui_.Get(), &u, wc, t, (u.out_size[0] + 7) / 8, (u.out_size[1] + 7) / 8);
            transition(private_[colour], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }
}

void Renderer::hold_characters(const IngestedSource& src, const float clip_to_prev_clip[16], const float view_to_clip[16], bool scale_valid,
                                bool depth_inverted) {
    const auto& depth = private_[kPDepth];
    if (!src.has_depth || !src.has_motion || !private_[kPObject].texture || !depth.texture) return;
    const UINT w = depth.width, h = depth.height;
    if (private_[kPObject].width != w || private_[kPObject].height != h) return;
    const bool fresh = !private_[kPStill].texture || private_[kPStill].width != w || private_[kPStill].height != h;
    if (!ensure_private(kPStill, w, h, DXGI_FORMAT_R16_FLOAT) || !ensure_private(kPObjKindA, w, h, DXGI_FORMAT_R16_FLOAT) ||
        !ensure_private(kPObjKindB, w, h, DXGI_FORMAT_R16_FLOAT))
        return;
    float wc[kWConstants] = {};
    projection_terms(view_to_clip, wc + 16);
    // How much each spot has stayed in place lately (cs_still).
    XConstants c{};
    std::memcpy(c.clip_to_prev, clip_to_prev_clip, sizeof(c.clip_to_prev));
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    c.grid[0] = w; c.grid[1] = h;
    c.flags = (scale_valid ? 1u : 0u) | (depth_inverted ? 16u : 0u) | (fresh || still_reset_ ? 8u : 0u);
    if (own_motion_ && private_[kPFlowB].texture) { c.flags |= 2u; c.out_size[0] = std::max(1u, w / 2); c.out_size[1] = std::max(1u, h / 2); }
    still_reset_ = false;
    for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWStill) + i, kPDepth);
    set_x_srv(kWSrv(kWStill) + 0, kPObject);
    set_x_srv(kWSrv(kWStill) + 1, kPDepth);
    if (c.flags & 2u) set_x_srv(kWSrv(kWStill) + 2, kPFlowB);
    set_x_uav(kWUav(kWStill) + 0, kPStill); set_x_uav(kWUav(kWStill) + 1, kPStill);
    transition(private_[kPStill], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_still_.Get(), &c, wc, kWStill, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
    transition(private_[kPStill], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // One character, held whole (cs_obj_join with the score): written back into the analysis before the mask is built.
    XConstants j{};
    j.grid[0] = w; j.grid[1] = h;
    j.rect[1] = 1;
    auto table = [&](UINT t, PrivateId kind_in, PrivateId out) {
        for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(t) + i, kPDepth);
        set_x_srv(kWSrv(t) + 0, kPObject);
        set_x_srv(kWSrv(t) + 1, kind_in);
        set_x_srv(kWSrv(t) + 2, kPDepth);
        set_x_srv(kWSrv(t) + 3, kPStill);
        set_x_uav(kWUav(t) + 0, out); set_x_uav(kWUav(t) + 1, out);
    };
    auto barrier = [&](PrivateId id) {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = private_[id].texture.Get();
        list_->ResourceBarrier(1, &b);
    };
    table(kWHoldInit, kPObjKindB, kPObjKindA);
    table(kWHoldAB, kPObjKindA, kPObjKindB);
    table(kWHoldBA, kPObjKindB, kPObjKindA);
    transition(private_[kPObjKindA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_obj_join_init_.Get(), &j, wc, kWHoldInit, (w + 7) / 8, (h + 7) / 8);
    bool in_a = true;
    for (const UINT step : {64u, 32u, 16u, 8u, 4u, 2u, 1u}) {
        const PrivateId from = in_a ? kPObjKindA : kPObjKindB, to = in_a ? kPObjKindB : kPObjKindA;
        transition(private_[from], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[to], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        barrier(to);
        j.rect[0] = step;
        w_dispatch(cs_obj_join_.Get(), &j, wc, in_a ? kWHoldAB : kWHoldBA, (w + 7) / 8, (h + 7) / 8);
        in_a = !in_a;
    }
    const PrivateId result = in_a ? kPObjKindA : kPObjKindB;
    transition(private_[result], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    table(kWHoldFinal, result, kPObject);
    transition(private_[kPObject], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_obj_join_final_.Get(), &j, wc, kWHoldFinal, (w + 7) / 8, (h + 7) / 8);
    transition(private_[kPObject], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // Holes in what is held (cs_hold_fill): 3% of the render height, in 12 steps.
    const UINT reach = std::max(4u, static_cast<UINT>(std::lround(0.03 * double(c.rect[3]))));
    XConstants f = j;
    f.rect[0] = std::max(1u, (reach + 11) / 12); f.rect[1] = std::min(12u, reach);
    const PrivateId scratch = in_a ? kPObjKindB : kPObjKindA;  // (the one the join did not end in)
    table(kWHoldFill, kPDepth, scratch);
    transition(private_[scratch], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_hold_fill_.Get(), &f, wc, kWHoldFill, (w / 2 + 8) / 8, (h / 2 + 8) / 8);
    transition(private_[scratch], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    table(kWHoldFillFinal, scratch, kPObject);
    transition(private_[kPObject], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_obj_join_final_.Get(), &j, wc, kWHoldFillFinal, (w + 7) / 8, (h + 7) / 8);
    transition(private_[kPObject], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // Growing along depth where the motion is unknown (cs_grow_*): only with XPAR's own motion estimate, on the half grid
    // (its size); as many passes as a tenth of the held area's size (its cell count, read back a few frames ago).
    const UINT hw = std::max(1u, w / 2), hh = std::max(1u, h / 2);
    // (the estimate's texture holds its level 0 - half the render grid - at its origin, the coarser levels beside and below)
    if (!(c.flags & 2u) || private_[kPFlowB].width < hw || private_[kPFlowB].height < hh ||
        !ensure_private(kPGrowA, hw, hh, DXGI_FORMAT_R16G16_FLOAT) || !ensure_private(kPGrowB, hw, hh, DXGI_FORMAT_R16G16_FLOAT))
        return;
    const UINT passes = std::min(24u, static_cast<UINT>(std::lround(0.1 * std::sqrt(double(grow_cells_)))));
    XConstants g{};
    g.grid[0] = w; g.grid[1] = h;
    g.out_size[0] = hw; g.out_size[1] = hh;
    g.flags = c.flags & 16u;
    g.groups_x = 1;
    auto gtable = [&](UINT t, PrivateId half_in, PrivateId out) {
        for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(t) + i, kPDepth);
        set_x_srv(kWSrv(t) + 0, kPObject);
        set_x_srv(kWSrv(t) + 2, kPDepth);
        set_x_srv(kWSrv(t) + 4, kPFlowB);
        set_x_srv(kWSrv(t) + 5, half_in);
        set_x_uav(kWUav(t) + 0, out);
    };
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.Buffer.NumElements = 4; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    gtable(kWGrowInit, kPGrowB, kPGrowA);
    XConstants gi = g;
    if (private_[kPMask].texture) { set_x_srv(kWSrv(kWGrowInit) + 1, kPMask); gi.flags |= 32u; }  // (not from the HUD)
    device_->CreateUnorderedAccessView(grow_counts_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWGrowInit) + 1, grow_counts_.Get())));
    D3D12_RESOURCE_BARRIER counts{}; counts.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; counts.UAV.pResource = grow_counts_.Get();
    transition(private_[kPGrowA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_grow_clear_.Get(), &g, wc, kWGrowInit, 1, 1);
    list_->ResourceBarrier(1, &counts);
    w_dispatch(cs_grow_init_.Get(), &gi, wc, kWGrowInit, (hw + 7) / 8, (hh + 7) / 8);
    auto to_copy = transition_barrier(grow_counts_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list_->ResourceBarrier(1, &to_copy);
    list_->CopyBufferRegion(grow_readback_.Get(), UINT64(frame_index_) * 4, grow_counts_.Get(), 0, 4);
    std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
    list_->ResourceBarrier(1, &to_copy);
    grow_pending_[frame_index_] = true;
    gtable(kWGrowAB, kPGrowA, kPGrowB);
    gtable(kWGrowBA, kPGrowB, kPGrowA);
    for (UINT kWG : {kWGrowAB, kWGrowBA}) set_x_uav(kWUav(kWG) + 1, kWG == kWGrowAB ? kPGrowB : kPGrowA);
    set_x_uav(kWUav(kWGrowInit) + 0, kPGrowA);
    bool grow_a = true;  // (the result is in A)
    for (UINT n = 0; n < passes; ++n) {
        const PrivateId from = grow_a ? kPGrowA : kPGrowB, to = grow_a ? kPGrowB : kPGrowA;
        transition(private_[from], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[to], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_grow_.Get(), &g, wc, grow_a ? kWGrowAB : kWGrowBA, (hw + 7) / 8, (hh + 7) / 8);
        grow_a = !grow_a;
    }
    const PrivateId grown = grow_a ? kPGrowA : kPGrowB;
    transition(private_[grown], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    gtable(kWGrowFinal, grown, kPObject);
    set_x_uav(kWUav(kWGrowFinal) + 1, kPObject);
    transition(private_[kPObject], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_grow_final_.Get(), &g, wc, kWGrowFinal, (w + 7) / 8, (h + 7) / 8);
    transition(private_[kPObject], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void Renderer::follow_share(const IngestedSource& src, const float clip_to_prev_clip[16], bool scale_valid, bool depth_inverted,
                            bool whole_motion, int share_mode) {
    share_built_ = false;
    const auto& depth = private_[kPDepth];
    if (!src.has_depth || !src.has_motion || !private_[kPObject].texture || !depth.texture) return;
    const UINT w = depth.width, h = depth.height;
    if (private_[kPObject].width != w || private_[kPObject].height != h) return;
    float wc[kWConstants] = {};
    XConstants c{};
    std::memcpy(c.clip_to_prev, clip_to_prev_clip, sizeof(c.clip_to_prev));
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    // (the cells: one per 2x2 block of the rect's render pixels - see share_cells)
    const UINT cw = (c.rect[2] + 1) / 2, ch = (c.rect[3] + 1) / 2;
    const bool fresh = !private_[kPShareA].texture || private_[kPShareA].width != cw || private_[kPShareA].height != ch;
    if (!ensure_private(kPShareA, cw, ch, DXGI_FORMAT_R32G32B32A32_UINT) || !ensure_private(kPShareB, cw, ch, DXGI_FORMAT_R32G32B32A32_UINT) ||
        !ensure_private(kPShareT, cw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT) || !ensure_private(kPShareT2, cw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !ensure_private(kPShareHalf, cw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT) || !ensure_private(kPShare, w, h, DXGI_FORMAT_R16G16B16A16_UNORM))
        return;
    c.grid[0] = w; c.grid[1] = h;
    // (the game's vectors, for what moves on its own - game_px)
    c.mv_size[0] = private_[kPMotion].width; c.mv_size[1] = private_[kPMotion].height;
    c.mv_scale[0] = analyzed_mv_scale_[0]; c.mv_scale[1] = analyzed_mv_scale_[1];
    // (the game's own camera - set_share_whole: measured against its whole motion, see share_measure_at's flag 256)
    const bool auto_whole = share_whole_ && !whole_motion;
    c.flags = (scale_valid ? 1u : 0u) | (whole_motion ? 4u : 0u) | (depth_inverted ? 16u : 0u) | (fresh || share_reset_ ? 8u : 0u) |
              (auto_whole ? 256u : 0u) | (whole_motion && orbit_centre_turn_ ? 512u : 0u) | (zoom_freeze_ && projection_changed_ ? 1024u : 0u);
    if (own_motion_ && private_[kPFlowB].texture) { c.flags |= 2u; c.out_size[0] = std::max(1u, w / 2); c.out_size[1] = std::max(1u, h / 2); }
    if (share_mode) c.flags |= 32u | (share_mode == 1 ? 64u : 0u);
    if (share_diag_ && share_readback_) c.flags |= 128u;
    share_reset_ = false;
    // (the sums ping-pong between A and B: last frame's read, this frame's written)
    const PrivateId from = share_flip_ ? kPShareB : kPShareA, to = share_flip_ ? kPShareA : kPShareB;
    share_flip_ = !share_flip_;
    for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWShareMeasure) + i, kPDepth);
    set_x_srv(kWSrv(kWShareMeasure) + 0, kPObject);
    if (c.flags & 2u) set_x_srv(kWSrv(kWShareMeasure) + 2, kPFlowB);
    set_x_srv(kWSrv(kWShareMeasure) + 3, from);
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.Buffer.NumElements = 300; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    set_x_uav(kWUav(kWShareMeasure) + 0, to);
    device_->CreateUnorderedAccessView(share_bins_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWShareMeasure) + 1, share_bins_.Get())));
    transition(private_[from], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(private_[to], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_share_measure_.Get(), &c, wc, kWShareMeasure, (cw + 7) / 8, (ch + 7) / 8);
    transition(private_[to], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    share_measured_ = true;  // (this frame's nearness per cell is in `to`: analyze_motion's check of the next frame's gun vectors)
    // The bands (cs_share_bins).
    D3D12_RESOURCE_BARRIER bins{}; bins.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; bins.UAV.pResource = share_bins_.Get();
    list_->ResourceBarrier(1, &bins);
    // (diagnostics: the bands' shares so far and this frame's near-camera sums, read back a few frames later - share.csv)
    if (c.flags & 128u) {
        auto to_copy = transition_barrier(share_bins_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list_->ResourceBarrier(1, &to_copy);
        list_->CopyBufferRegion(share_readback_.Get(), UINT64(frame_index_) * kShareDiagBytes, share_bins_.Get(), 240 * 4, kShareDiagBytes);
        std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
        list_->ResourceBarrier(1, &to_copy);
        share_diag_pending_[frame_index_] = true;
        share_diag_meta_[frame_index_].frame = share_diag_frame_;
        share_diag_meta_[frame_index_].mode = share_mode;
    }
    for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWShareBins) + i, kPDepth);
    device_->CreateUnorderedAccessView(share_bins_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWShareBins) + 0, share_bins_.Get())));
    device_->CreateUnorderedAccessView(share_bins_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWShareBins) + 1, share_bins_.Get())));
    w_dispatch(cs_share_bins_.Get(), &c, wc, kWShareBins, 1, 1);
    list_->ResourceBarrier(1, &bins);
    // Spread over the cells: across into T, then down into the cells' verdicts (taps 1/270 of the render height apart: +-3%
    // of it); then back to render resolution (cs_share_up).
    XConstants b = c;
    b.groups_x = std::max(1u, static_cast<UINT>(std::lround(double(c.rect[3]) / (share_spread_ >= 3 ? 135.0 : 270.0))));
    const UINT spread_flags = (share_spread_ >= 1 ? 2048u : 0u) | (share_spread_ >= 2 ? 4096u : 0u);
    b.flags = spread_flags;
    for (UINT i = 0; i < kWSrvCount; ++i) {
        set_x_srv(kWSrv(kWShareH) + i, kPDepth); set_x_srv(kWSrv(kWShareV) + i, kPDepth); set_x_srv(kWSrv(kWShareUp) + i, kPDepth);
    }
    set_x_srv(kWSrv(kWShareH) + 0, to);
    set_x_uav(kWUav(kWShareH) + 0, kPShareT); set_x_uav(kWUav(kWShareH) + 1, kPShareT2);
    set_x_srv(kWSrv(kWShareV) + 0, kPShareT);
    set_x_srv(kWSrv(kWShareV) + 2, kPShareT2);
    device_->CreateUnorderedAccessView(share_bins_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWShareV) + 0, share_bins_.Get())));
    set_x_uav(kWUav(kWShareV) + 1, kPShareHalf);
    set_x_srv(kWSrv(kWShareUp) + 0, kPShareHalf);
    device_->CreateUnorderedAccessView(share_bins_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWShareUp) + 0, share_bins_.Get())));
    set_x_uav(kWUav(kWShareUp) + 1, kPShare);
    set_x_srv(kWSrv(kWShareUp) + 3, kPObject);  // (the pixels' kind, see cs_share_up)
    // (the attached rule averaged over frames - see cs_att_hist)
    const bool att_hist = attached_carried_ && (game_vectors_ || attached_est_) && att_smooth_ && ensure_private(kPAttHist, w, h, DXGI_FORMAT_R32_FLOAT);
    if (att_hist) {
        for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWAttHist) + i, kPDepth);
        set_x_srv(kWSrv(kWAttHist) + 3, kPObject);
        set_x_uav(kWUav(kWAttHist) + 0, kPAttHist); set_x_uav(kWUav(kWAttHist) + 1, kPAttHist);
        set_x_srv(kWSrv(kWShareUp) + 4, kPAttHist);
    }
    transition(private_[kPShareT], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(private_[kPShareT2], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_share_blur_.Get(), &b, wc, kWShareH, (cw + 7) / 8, (ch + 7) / 8);
    transition(private_[kPShareT], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(private_[kPShareT2], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(private_[kPShareHalf], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    b.flags = (whole_motion || auto_whole ? 4u : 0u) | (depth_inverted ? 16u : 0u) | (share_mode ? 32u : 0u) | (chars_carried_ ? 256u : 0u) |
              (attached_carried_ && (game_vectors_ || attached_est_) ? 1024u : 0u) | spread_flags;
    w_dispatch(cs_share_final_.Get(), &b, wc, kWShareV, (cw + 7) / 8, (ch + 7) / 8);
    transition(private_[kPShareHalf], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (att_hist) {
        XConstants ah = c;
        // (not while the projection changes - see share_measure_at's flag 1024: the attached history stays as it was)
        ah.flags = att_hist_valid_ ? 0u : 1u;
        if (!(zoom_freeze_ && projection_changed_ && att_hist_valid_)) {
            transition(private_[kPAttHist], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_att_hist_.Get(), &ah, wc, kWAttHist, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
            transition(private_[kPAttHist], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        b.flags |= 8192u;
    }
    b.flags |= att_cut_ == 1 ? 16384u : att_cut_ == 2 ? 32768u : 0u;
    if (share_scenery_ && (game_vectors_ || attached_est_)) b.flags |= 262144u;  // (not on XPAR's own estimate: it does not find the gun, synthetic attached +57-89%)
    if (att_absolute_) b.flags |= 131072u;  // (see cs_share_up)
    share_orbit_ = whole_motion && attached_carried_ && (game_vectors_ || attached_est_);  // (the warp's claims too - see ow_beside_carried)
    if (orbit_kind_ && share_orbit_) b.flags |= 64u;  // (see cs_share_up)
    att_hist_valid_ = att_hist;
    transition(private_[kPShare], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_share_up_.Get(), &b, wc, kWShareUp, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
    transition(private_[kPShare], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // (seams blended - see cs_share_seam: across into kPShareSeam, down back into kPShare; taps 1/360 of the render height apart)
    if (share_seam_ && ensure_private(kPShareSeam, w, h, DXGI_FORMAT_R16G16B16A16_UNORM)) {
        XConstants s = c;
        s.groups_x = std::max(1u, static_cast<UINT>(std::lround(double(c.rect[3]) / 360.0)));
        for (UINT i = 0; i < kWSrvCount; ++i) { set_x_srv(kWSrv(kWSeamH) + i, kPDepth); set_x_srv(kWSrv(kWSeamV) + i, kPDepth); }
        set_x_srv(kWSrv(kWSeamH) + 0, kPShare);
        set_x_uav(kWUav(kWSeamH) + 0, kPShareSeam); set_x_uav(kWUav(kWSeamH) + 1, kPShareSeam);
        set_x_srv(kWSrv(kWSeamV) + 0, kPShareSeam);
        set_x_uav(kWUav(kWSeamV) + 0, kPShare); set_x_uav(kWUav(kWSeamV) + 1, kPShare);
        transition(private_[kPShareSeam], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        s.flags = 0;
        w_dispatch(cs_share_seam_.Get(), &s, wc, kWSeamH, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
        transition(private_[kPShareSeam], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[kPShare], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        s.flags = 1;
        w_dispatch(cs_share_seam_.Get(), &s, wc, kWSeamV, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
        transition(private_[kPShare], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    share_built_ = true;
    if (share_stamps_) pass_stamp(kPassShareOnly);
    // What the characters do on their own, per cell (cs_share_resid): with the measuring pass's constants (this frame's
    // camera motion, its flags) against the shares just made.
    // (only for a warp that carries characters on along it - set_warp_ahead, development: the presenter keeps it at 0, so these
    // four passes and their textures fed nothing)
    // (...or shows them between game frames - set_objects_between: only by the game's own vectors. XPAR's estimate from the
    // picture is no measure of a thing's own motion - what it marked moving, carried on, was shredded: see cs_share_resid)
    if (warp_ahead_ <= 0 && !(objects_between_ && game_vectors_)) {
        if (private_[kPShareResid].texture) retire(kPShareResid);
        if (private_[kPOwnMove].texture) retire(kPOwnMove);
        for (const PrivateId id : {kPToPrev, kPPrevCol, kPPrevTo})
            if (private_[id].texture) retire(id);
    } else if (ensure_private(kPShareResid, cw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
        for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWShareResid) + i, kPDepth);
        set_x_srv(kWSrv(kWShareResid) + 0, kPObject);
        set_x_srv(kWSrv(kWShareResid) + 2, kPShare);
        if (private_[kPMotion].texture) set_x_srv(kWSrv(kWShareResid) + 5, kPMotion);  // (game_px)
        set_x_uav(kWUav(kWShareResid) + 0, kPShareResid); set_x_uav(kWUav(kWShareResid) + 1, kPShareResid);
        transition(private_[kPShareResid], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        XConstants rc = c;
        rc.flags &= ~512u;  // (the measuring pass's 512 is another thing - orbit_centre_turn_)
        if (own_carried_only_) rc.flags |= 512u;
        // (the two frames blended: the weapon and hands are movers as any - each pixel by its own vector outside the blocks'
        // solve, what they leave taken from the frame before; the warp then leaves their own shift out - see own_warp)
        static const bool gun_apart = std::getenv("FW_GUN_APART") != nullptr;  // (development: the weapon by its own shift in this mode too)
        if (objects_between_ && held_between_ && (!objects_blend_ || gun_apart)) rc.flags |= 65536u;
        if (auto_whole) rc.flags |= 4u;  // (the shares as the warp applies them: one for the whole motion)
        w_dispatch(cs_share_resid_.Get(), &rc, wc, kWShareResid, (cw + 7) / 8, (ch + 7) / 8);
        transition(private_[kPShareResid], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // (spread over each character, set_own_smooth cells apart: across into T - free after the spread - then down back)
        if (own_smooth_ > 0) {
            XConstants r = c;
            r.groups_x = UINT(own_smooth_);
            for (UINT i = 0; i < kWSrvCount; ++i) { set_x_srv(kWSrv(kWResidBlurH) + i, kPShareResid); set_x_srv(kWSrv(kWResidBlurV) + i, kPShareT); }
            set_x_uav(kWUav(kWResidBlurH) + 0, kPShareT); set_x_uav(kWUav(kWResidBlurH) + 1, kPShareT);
            set_x_uav(kWUav(kWResidBlurV) + 0, kPShareResid); set_x_uav(kWUav(kWResidBlurV) + 1, kPShareResid);
            transition(private_[kPShareT], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            r.flags = own_depth_blind_ ? 2u : 0u;
            w_dispatch(cs_resid_blur_.Get(), &r, wc, kWResidBlurH, (cw + 7) / 8, (ch + 7) / 8);
            transition(private_[kPShareT], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[kPShareResid], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            r.flags = own_depth_blind_ ? 3u : 1u;
            w_dispatch(cs_resid_blur_.Get(), &r, wc, kWResidBlurV, (cw + 7) / 8, (ch + 7) / 8);
            transition(private_[kPShareResid], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        // (per rendered pixel, for the warp: cs_own_up)
        if (ensure_private(kPOwnMove, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
            for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWOwnUp) + i, kPDepth);
            set_x_srv(kWSrv(kWOwnUp) + 0, kPShareResid);
            // (set_pass_limits: a tile a group - 1 where anything moves on its own - for the halo passes below to skip by)
            const bool tiles = pass_limits_ && objects_between_ &&
                               ensure_private(kPOwnTiles, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8, DXGI_FORMAT_R32_UINT);
            XConstants uc = c;
            if (tiles) uc.flags |= 268435456u;
            set_x_uav(kWUav(kWOwnUp) + 0, kPOwnMove); set_x_uav(kWUav(kWOwnUp) + 1, tiles ? kPOwnTiles : kPOwnMove);
            transition(private_[kPOwnMove], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (tiles) transition(private_[kPOwnTiles], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_own_up_.Get(), &uc, wc, kWOwnUp, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
            transition(private_[kPOwnMove], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (tiles) transition(private_[kPOwnTiles], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // (between game frames: the scenery around each mover - cs_own_halo_h into T, _v back; the reach 24 rendered px at 720)
            if (objects_between_ && ensure_private(kPOwnT, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                XConstants hr = c;
                hr.groups_x = std::clamp(UINT(c.rect[3]) / 30u, 8u, 64u);
                hr.alpha = objects_blend_ ? 2.0f : 0.0f;  // (the two frames blended: nothing stretched - see cs_own_halo_v)
                for (UINT i = 0; i < kWSrvCount; ++i) { set_x_srv(kWSrv(kWOwnHaloH) + i, kPDepth); set_x_srv(kWSrv(kWOwnHaloV) + i, kPDepth); }
                set_x_srv(kWSrv(kWOwnHaloH) + 0, kPOwnMove); set_x_srv(kWSrv(kWOwnHaloV) + 0, kPOwnT);
                if (objects_blend_) {  // (each pixel's own motion - see cs_own_halo_h: with cs_share_resid's flags)
                    set_x_srv(kWSrv(kWOwnHaloH) + 2, kPObject); set_x_srv(kWSrv(kWOwnHaloH) + 3, kPShare);
                    if (private_[kPMotion].texture) set_x_srv(kWSrv(kWOwnHaloH) + 5, kPMotion);  // (game_px)
                    hr.flags = rc.flags;
                }
                if (tiles) {  // (the tiles just written: groups with no mover within reach skip - see cs_own_halo_h)
                    hr.flags |= 268435456u;
                    set_x_srv(kWSrv(kWOwnHaloH) + 4, kPOwnTiles); set_x_srv(kWSrv(kWOwnHaloV) + 4, kPOwnTiles);
                }
                set_x_uav(kWUav(kWOwnHaloH) + 0, kPOwnT); set_x_uav(kWUav(kWOwnHaloH) + 1, kPOwnT);
                set_x_uav(kWUav(kWOwnHaloV) + 0, kPOwnMove); set_x_uav(kWUav(kWOwnHaloV) + 1, kPOwnMove);
                transition(private_[kPOwnT], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                w_dispatch(cs_own_halo_h_.Get(), &hr, wc, kWOwnHaloH, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
                transition(private_[kPOwnT], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                transition(private_[kPOwnMove], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                w_dispatch(cs_own_halo_v_.Get(), &hr, wc, kWOwnHaloV, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
                transition(private_[kPOwnMove], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            // (the two frames blended: where each rendered pixel was in the frame before - cs_to_prev; only by the game's vectors
            // with their scale known. Kept for as long as the mode is on; the copies of the frame before go with it)
            if (!objects_blend_) {
                for (const PrivateId id : {kPToPrev, kPPrevCol, kPPrevTo})
                    if (private_[id].texture) retire(id);
            } else if (objects_between_ && game_vectors_ && (c.flags & 1u) && ensure_private(kPToPrev, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWToPrev) + i, kPDepth);
                set_x_srv(kWSrv(kWToPrev) + 0, kPObject);
                set_x_srv(kWSrv(kWToPrev) + 2, kPOwnMove);
                set_x_srv(kWSrv(kWToPrev) + 4, kPShare);  // (share_cam_px)
                if (private_[kPMotion].texture) set_x_srv(kWSrv(kWToPrev) + 5, kPMotion);  // (game_px)
                set_x_uav(kWUav(kWToPrev) + 0, kPToPrev); set_x_uav(kWUav(kWToPrev) + 1, kPToPrev);
                transition(private_[kPToPrev], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                XConstants tc = c;
                tc.flags = rc.flags;  // (the shares as cs_share_resid applies them - see share_cam_px)
                tc.alpha = 0.0f;
                // (the camera's own error this frame - see cs_fit_sums)
                const UINT fgx = ((c.rect[2] + 3) / 4 + 7) / 8, fgy = ((c.rect[3] + 3) / 4 + 7) / 8;  // (a sample in 4 x 4 - see cs_fit_sums)
                if (private_[kPMotion].texture && ensure_private(kPFitPart, fgx * 7, fgy, DXGI_FORMAT_R32G32B32A32_FLOAT) &&
                    ensure_private(kPFit, 3, 1, DXGI_FORMAT_R32G32B32A32_FLOAT)) {
                    for (UINT i = 0; i < kWSrvCount; ++i) { set_x_srv(kWSrv(kWFitSums) + i, kPDepth); set_x_srv(kWSrv(kWFitTotal) + i, kPDepth); }
                    set_x_srv(kWSrv(kWFitSums) + 0, kPObject);
                    set_x_srv(kWSrv(kWFitSums) + 5, kPMotion);
                    set_x_uav(kWUav(kWFitSums) + 0, kPFitPart); set_x_uav(kWUav(kWFitSums) + 1, kPFitPart);
                    transition(private_[kPFitPart], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    w_dispatch(cs_fit_sums_.Get(), &c, wc, kWFitSums, fgx, fgy);
                    transition(private_[kPFitPart], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    set_x_srv(kWSrv(kWFitTotal) + 0, kPFitPart);
                    set_x_uav(kWUav(kWFitTotal) + 0, kPFit); set_x_uav(kWUav(kWFitTotal) + 1, kPFit);
                    transition(private_[kPFit], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    w_dispatch(cs_fit_total_.Get(), &c, wc, kWFitTotal, 1, 1);
                    transition(private_[kPFit], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    set_x_srv(kWSrv(kWToPrev) + 3, kPFit);
                    tc.alpha = 1.0f;
                }
                // (set_blend_near_movers, on by default: only where something moves on its own within the halo's reach)
                if (tiles && blend_near_movers_) {
                    tc.flags |= 268435456u;
                    tc.groups_x = std::clamp(UINT(c.rect[3]) / 30u, 8u, 64u);
                    set_x_srv(kWSrv(kWToPrev) + 6, kPOwnTiles);
                }
                w_dispatch(cs_to_prev_.Get(), &tc, wc, kWToPrev, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
                transition(private_[kPToPrev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                info_p_.to_prev = info_p_.serial;
            }
        }
    }
}

// Moving objects: the previous game frame's picture and depth, copied before this frame's replace them
// (with split queues from the shown set, read in place; the copies go to the set this frame fills). Only
// when this frame has the same sizes: otherwise the previous frame is of no use, and this frame's intake
// replaces the textures the copies would read before the GPU gets to them.
// (development, FW_HUD_EDGES_FIRST: hud_classify with both edges read before anything is decided, as before 2026-11-11)
static bool hud_edges_first() { static const bool on = std::getenv("FW_HUD_EDGES_FIRST") != nullptr; return on; }
ID3D12Resource* Renderer::build_no_warp_mask(const IngestedSource& src, const float clip_to_prev_clip[16], bool hud, bool attached,
                                             bool keep_attached, bool depth_inverted, bool combined, bool fill, int stretch, bool reticles,
                                             bool share) {
    if (!src.has_depth || !private_[kPObject].texture) return nullptr;
    const UINT ow = private_[kPBackbuffer].width, oh = private_[kPBackbuffer].height;
    const bool new_score = !private_[kPHudScore].texture || private_[kPHudScore].width != ow || private_[kPHudScore].height != oh;
    if (!ensure_private(kPHudScore, ow, oh, DXGI_FORMAT_R32_FLOAT) || !ensure_private(kPMask, ow, oh, DXGI_FORMAT_R8_UNORM)) return nullptr;
    XConstants c{};
    std::memcpy(c.clip_to_prev, clip_to_prev_clip, sizeof(c.clip_to_prev));
    const UINT w = private_[kPObject].width, h = private_[kPObject].height;
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    c.grid[0] = w; c.grid[1] = h;
    c.out_size[0] = ow; c.out_size[1] = oh;
    const bool previous = previous_valid_ && !previous_from_hudless_ && private_[kPPrevious].texture &&
                          private_[kPPrevious].width == ow && private_[kPPrevious].height == oh;
    const bool reset = new_score || reset_hud_;
    if (reset) {
        // New or resized score: start from "not HUD".
        reset_hud_ = false;
        hud_rules_.reference_reset();  // (HUD learning's reference starts over with it)
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        set_x_uav(kXHudUav + 0, kPHudScore); set_x_uav(kXHudUav + 1, kPHudScore);
        XConstants z = c; z.flags = 0;
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXHudSrv + i, kPBackbuffer);
        x_dispatch(cs_clear_score_.Get(), &z, kXHudSrv, kXHudUav, (ow + 7) / 8, (oh + 7) / 8);
    }
    fill_ready_ = false;
    hud_ref_ = 0;  // (set below by the path that learns: see score_hud_probe)
    // A HUD-less picture without a UI layer: the HUD is where the frame differs from it (see cs_hudless_*).
    const bool from_hudless = hud && src.has_hudless && !src.has_ui && private_[kPHudless].texture && private_[kPHudless].width == ow &&
                              private_[kPHudless].height == oh;
    // A HUD layer without a HUD-less picture (taken by the add-on, see cs_layer_hud): the HUD exactly, nothing to detect -
    // unless the check found it is no HUD (layer_trust_ 2).
    const bool layer_here = hud && !from_hudless && src.has_ui && !src.has_hudless && private_[kPUi].texture && private_[kPUi].width == ow &&
                            private_[kPUi].height == oh && layer_trust_ != 2;
    const bool scene_here = src.has_scene && private_[kPScene].texture && private_[kPScene].width == ow && private_[kPScene].height == oh;
    // ...where it can not be checked (no upscaler output: RE4's FSR 2), its coverage counted instead, every frame; a frame
    // after ones where it covered 90% of the screen or more does not take it (the learned detection instead). RE4: the layer
    // the add-on found is opaque over the whole picture - all of it held as HUD, the scenery at the game's frame rate. Not
    // for good (a game's full-screen menu is a real HUD layer: Requiem's pause menu), and not where it is checked.
    const bool cover_only = layer_here && layer_trust_ == 0 && !scene_here;
    const bool from_layer = layer_here && !(cover_only && layer_full_);
    // A frame without it once it has been checked (layer_trust_ 1): the game hides its HUD (Requiem, when not needed) -
    // no HUD, nothing to detect (detecting brought back lights taken for HUD, and its cost). The same where it can not be
    // checked but has been taken as the HUD (layer_taken_: a frame of it measured, covering under 90%): taken as the HUD
    // when it is there, its absence is no HUD too. Detecting instead took for HUD what stays put on the screen while the
    // camera turns - the scenery's edge right beside a third-person character, edges along the turn (Requiem without an
    // upscaler's output: lines of held pixels along Leon's shoulder and on walls). A layer always over the whole screen
    // (RE4's) is never taken: detected, as before.
    // Not where the last layer was the add-on's learned HUD point (hud_learned): that one says a hidden HUD itself, with an
    // empty layer; none at all is no word on the HUD. Returnal: checked on the learned point's layer, then with frame
    // generation on (the point gives nothing there) every frame was taken for a hidden HUD - nothing held, the HUD warped.
    if (src.has_ui) layer_learned_ = src.hud_learned != 0;
    const bool hidden = hud && !from_hudless && !from_layer && !src.has_hudless && !layer_learned_ &&
                        (layer_trust_ == 1 || (layer_trust_ == 0 && layer_taken_ && !scene_here));
    // Checking the layer (see cs_layer_check): with the upscaler's output, not on a frame that starts the score over.
    const bool check = from_layer && layer_trust_ == 0 && !reset && scene_here;
    if (!cover_only) layer_prev_ok_ = false;  // (development, set_layer_check_motion: the frame before's layer only from the frame before)
    if (cover_only && !layer_pending_[frame_index_]) {
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXCoverSrv + i, kPUi);
        const bool motion = layer_check_motion_ && layer_trust_ == 0 && !reset &&
                            ensure_private(kPLayerPrev, std::max(1u, ow / 2), std::max(1u, oh / 2), DXGI_FORMAT_R8_UNORM);
        const bool compare = motion && layer_prev_ok_;
        if (compare) {
            transition(private_[kPLayerPrev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            set_x_srv(kXCoverSrv + 1, kPLayerPrev); set_x_srv(kXCoverSrv + 2, kPDepth);
        }
        XConstants k = c; k.flags = compare ? 1u : 0u;
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.Buffer.NumElements = 4; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(layer_counts_.Get(), nullptr, &raw, cpu(note_desc(kXCoverUav + 0, layer_counts_.Get())));
        device_->CreateUnorderedAccessView(layer_counts_.Get(), nullptr, &raw, cpu(note_desc(kXCoverUav + 1, layer_counts_.Get())));
        D3D12_RESOURCE_BARRIER counts{}; counts.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; counts.UAV.pResource = layer_counts_.Get();
        x_dispatch(cs_layer_check_clear_.Get(), &k, kXCoverSrv, kXCoverUav, 1, 1);
        list_->ResourceBarrier(1, &counts);
        x_dispatch(cs_layer_check_.Get(), &k, kXCoverSrv, kXCoverUav, (ow / 2 + 7) / 8, (oh / 2 + 7) / 8);
        if (motion) {  // (this frame's layer for the next one's check)
            transition(private_[kPLayerPrev], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            set_x_uav(kXCoverUav + 1, kPLayerPrev);
            x_dispatch(cs_layer_keep_.Get(), &k, kXCoverSrv, kXCoverUav, (std::max(1u, ow / 2) + 7) / 8, (std::max(1u, oh / 2) + 7) / 8);
            transition(private_[kPLayerPrev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            layer_prev_ok_ = true;
        } else layer_prev_ok_ = false;
        layer_motion_[frame_index_] = compare;
        auto to_copy = transition_barrier(layer_counts_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list_->ResourceBarrier(1, &to_copy);
        list_->CopyBufferRegion(layer_readback_.Get(), UINT64(frame_index_) * 16, layer_counts_.Get(), 0, 16);
        std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
        list_->ResourceBarrier(1, &to_copy);
        layer_pending_[frame_index_] = true;
        layer_cover_only_[frame_index_] = true;
        layer_frame_samples_ = double(ow / 2) * double(oh / 2);
    }
    if (!layer_here) layer_full_ = false;
    const bool from_scene = hud && !from_hudless && !from_layer && !hidden && src.has_scene && private_[kPScene].texture &&
                            private_[kPScene].width == ow && private_[kPScene].height == oh;
    // The detections' own textures: only while the HUD is detected. Where the game hands its HUD over (its HUD-less
    // picture, its HUD layer) they are released after 300 game frames without (not at once: a game that alternates
    // would have them made again and again, each time waiting for the GPU).
    // (the camera check's maps at half the size - see the combined detection below; FW_HUD_CHECK_FULL=1: full size, as before 2026-11-07)
    static const bool check_full = GetEnvironmentVariableW(L"FW_HUD_CHECK_FULL", nullptr, 0) != 0;
    const UINT check_step = from_scene && combined && previous && !check_full ? 2u : 1u;
    const UINT cw = (ow + check_step - 1) / check_step, ch = (oh + check_step - 1) / check_step;
    if (hud && !from_hudless && !from_layer && !hidden) {
        detection_idle_ = 0;
        if (!ensure_private(kPHudKind, cw, ch, DXGI_FORMAT_R32_UINT)) return nullptr;
    } else if (check) {
        detection_idle_ = 0;
    } else if (++detection_idle_ == 300) {
        // (released once the GPU is past them - no waiting here: no hitch)
        for (const PrivateId id : {kPHudKind, kPWorld, kPHudLearned, kPHudTiles}) retire(id);
    }
    if (from_hudless) {
        hud_from_scene_ = true;  // (the learned map starts over when this stops)
        XConstants h = c;
        h.threshold = 3.0f / 255.0f;
        set_x_srv(kXHudlessSrv + 0, kPBackbuffer);
        set_x_srv(kXHudlessSrv + 1, kPHudless);
        for (UINT i = 2; i < kXSrvCount; ++i) set_x_srv(kXHudlessSrv + i, kPHudless);
        set_x_uav(kXHudlessUav + 0, kPHudScore);
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.Buffer.NumElements = 4; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, &raw, cpu(note_desc(kXHudlessUav + 1, hud_counts_.Get())));
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_RESOURCE_BARRIER counts{}; counts.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; counts.UAV.pResource = hud_counts_.Get();
        x_dispatch(cs_hudless_clear_.Get(), &h, kXHudlessSrv, kXHudlessUav, 1, 1);
        list_->ResourceBarrier(1, &counts);
        x_dispatch(cs_hudless_count_.Get(), &h, kXHudlessSrv, kXHudlessUav, (ow + 7) / 8, (oh + 7) / 8);
        list_->ResourceBarrier(1, &counts);
        x_dispatch(cs_hudless_score_.Get(), &h, kXHudlessSrv, kXHudlessUav, (ow + 7) / 8, (oh + 7) / 8);
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        const DXGI_FORMAT fill_format = private_[kPBackbuffer].format == DXGI_FORMAT_R11G11B10_FLOAT ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                                                                                    : private_[kPBackbuffer].format;
        if (fill && ensure_private(kPFill, ow, oh, fill_format)) {
            set_x_srv(kXFillSrv + 0, kPHudless);
            set_x_srv(kXFillSrv + 1, kPHudScore);
            for (UINT i = 2; i < kXSrvCount; ++i) set_x_srv(kXFillSrv + i, kPHudless);
            set_x_uav(kXFillUav + 0, kPFill); set_x_uav(kXFillUav + 1, kPFill);
            transition(private_[kPFill], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            x_dispatch(cs_hudless_fill_.Get(), &h, kXFillSrv, kXFillUav, (ow + 7) / 8, (oh + 7) / 8);
            transition(private_[kPFill], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            fill_ready_ = true;
        }
    } else if (from_layer) {
        hud_from_scene_ = true;  // (the learned map starts over when this stops)
        // (the check first: the upscaler-output detection into a texture of its own - kPWorld, unused without detection)
        const bool checking = check && ensure_private(kPWorld, ow, oh, DXGI_FORMAT_R32_FLOAT) && detect_hud_from_scene(c, false, kPWorld);
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXHudlessSrv + i, kPUi);
        set_x_uav(kXHudlessUav + 0, kPHudScore); set_x_uav(kXHudlessUav + 1, kPHudScore);
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        {
            XConstants k = c;
            k.flags = game_vectors_ || (flow_ui_masked_ && layer_faint_est_ != 0) || layer_faint_est_ == 2 ? 1u : 0u;  // (faint parts moved - see cs_layer_hud; and the warp, own_warp's cover)
            if (src.scene_derived) k.flags |= 2u;  // (the scenery taken out of the frame: held only where too little shows through)
            x_dispatch(cs_layer_hud_.Get(), &k, kXHudlessSrv, kXHudlessUav, (ow + 7) / 8, (oh + 7) / 8);
        }
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (checking) {
            // (its own tables: the learned detection's, which never runs on a frame with the layer)
            transition(private_[kPWorld], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXHudSrv + i, i == 0 ? kPUi : kPWorld);
            D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
            raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
            raw.Buffer.NumElements = 4; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            device_->CreateUnorderedAccessView(layer_counts_.Get(), nullptr, &raw, cpu(note_desc(kXHudUav + 0, layer_counts_.Get())));
            device_->CreateUnorderedAccessView(layer_counts_.Get(), nullptr, &raw, cpu(note_desc(kXHudUav + 1, layer_counts_.Get())));
            D3D12_RESOURCE_BARRIER counts{}; counts.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; counts.UAV.pResource = layer_counts_.Get();
            x_dispatch(cs_layer_check_clear_.Get(), &c, kXHudSrv, kXHudUav, 1, 1);
            list_->ResourceBarrier(1, &counts);
            x_dispatch(cs_layer_check_.Get(), &c, kXHudSrv, kXHudUav, (ow / 2 + 7) / 8, (oh / 2 + 7) / 8);
            auto to_copy = transition_barrier(layer_counts_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list_->ResourceBarrier(1, &to_copy);
            list_->CopyBufferRegion(layer_readback_.Get(), UINT64(frame_index_) * 16, layer_counts_.Get(), 0, 16);
            std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
            list_->ResourceBarrier(1, &to_copy);
            layer_pending_[frame_index_] = true;
            layer_cover_only_[frame_index_] = false;
            layer_frame_samples_ = double(ow / 2) * double(oh / 2);
        }
    } else if (hidden) {
        // (the checked layer is not there: the game shows no HUD now)
        hud_from_scene_ = true;
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        set_x_uav(kXHudUav + 0, kPHudScore); set_x_uav(kXHudUav + 1, kPHudScore);
        XConstants z = c; z.flags = 0;
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXHudSrv + i, kPBackbuffer);
        x_dispatch(cs_clear_score_.Get(), &z, kXHudSrv, kXHudUav, (ow + 7) / 8, (oh + 7) / 8);
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    } else if (from_scene) {
        hud_from_scene_ = true;
        detect_hud_from_scene(c, fill);
    } else if (hud_from_scene_) {
        // The upscaler's output stopped coming: the learned map starts over.
        hud_from_scene_ = false;
        reset_hud_ = true;
    }
    // Combined detection: where the pixels follow the world (world evidence, cs_hud_world), from the
    // previous colour. Its own UAV table: the score's may already be in use for this frame's clear.
    bool world = false, world_half = false, confirmed_tiles = false;
    if (from_scene && combined && previous) {
        // The camera check (2026-11-07): one pixel of each 2x2 classified into maps at half the size (flags 256) - its answer is
        // used per 8-px tile (cs_hud_tiles) and the world evidence per pixel only to drop found HUD (cs_mask); the world evidence
        // and the learned score in one pass (cs_hud_apply); and neither on a frame the camera moved less than 3 px (cs_hud_gate:
        // nothing to learn there). Metro 2033 Redux at 4K: ~4.4 ms of the presenter's GPU per game frame at full size on every
        // frame - the game 56 fps with the check, 70 without.
        const bool new_world = !private_[kPWorld].texture || private_[kPWorld].width != cw || private_[kPWorld].height != ch;
        const bool new_learned = !private_[kPHudLearned].texture || private_[kPHudLearned].width != cw || private_[kPHudLearned].height != ch;
        const UINT tw = (ow + 7) / 8, th = (oh + 7) / 8;
        if (ensure_private(kPWorld, cw, ch, DXGI_FORMAT_R32_FLOAT) && ensure_private(kPHudLearned, cw, ch, DXGI_FORMAT_R32_FLOAT) &&
            ensure_private(kPHudTiles, tw, th, DXGI_FORMAT_R8_UNORM) && ensure_hud_gate()) {
            world = true;
            hud_ref_ = 1;
            world_half = check_step == 2;
            set_x_srv(kXHudSrv + 0, kPBackbuffer);
            set_x_srv(kXHudSrv + 1, kPPrevious);
            set_x_srv(kXHudSrv + 2, kPDepth);
            set_x_srv(kXHudSrv + 3, kPObject);
            set_x_srv(kXHudSrv + 4, kPHudScore);
            for (UINT i = 5; i < kXSrvCount; ++i) set_x_srv(kXHudSrv + i, kPDepth);
            // (cs_hud_apply: t3 the frame's counts, t4 what the upscaler's output found, t5 each pixel's classification)
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXHudApplySrv + i, i == 0 ? kPBackbuffer : i == 1 ? kPPrevious : i == 2 ? kPDepth :
                                                                                 i == 4 ? kPHudScore : kPHudKind);
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; sd.Format = DXGI_FORMAT_R32_TYPELESS;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Buffer.NumElements = 4; sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device_->CreateShaderResourceView(hud_counts_.Get(), &sd, cpu(note_desc(kXHudApplySrv + 3, hud_counts_.Get())));
            }
            set_x_uav(kXHudApplyUav + 0, kPWorld); set_x_uav(kXHudApplyUav + 1, kPHudLearned);
            transition(private_[kPHudScore], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            set_x_uav(kXWorldUav + 0, kPWorld);
            D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
            raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
            raw.Buffer.NumElements = 4; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, &raw, cpu(note_desc(kXWorldUav + 1, hud_counts_.Get())));
            D3D12_UNORDERED_ACCESS_VIEW_DESC args_view = raw; args_view.Buffer.NumElements = 6;
            device_->CreateUnorderedAccessView(hud_gate_args_.Get(), nullptr, &args_view, cpu(note_desc(kXHudGateUav + 0, hud_gate_args_.Get())));
            device_->CreateUnorderedAccessView(hud_gate_args_.Get(), nullptr, &args_view, cpu(note_desc(kXHudGateUav + 1, hud_gate_args_.Get())));
            transition(private_[kPWorld], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(private_[kPHudLearned], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            XConstants z = c; z.flags = 0; z.out_size[0] = cw; z.out_size[1] = ch;
            if (new_world || reset) {
                x_dispatch(cs_clear_score_.Get(), &z, kXHudSrv, kXWorldUav, (cw + 7) / 8, (ch + 7) / 8);
                D3D12_RESOURCE_BARRIER uav{}; uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uav.UAV.pResource = private_[kPWorld].texture.Get();
                list_->ResourceBarrier(1, &uav);
            }
            if (new_learned || reset) {
                hud_rules_.reference_reset();
                set_x_uav(kXLearnedUav + 0, kPHudLearned);
                device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, &raw, cpu(note_desc(kXLearnedUav + 1, hud_counts_.Get())));
                x_dispatch(cs_clear_score_.Get(), &z, kXHudSrv, kXLearnedUav, (cw + 7) / 8, (ch + 7) / 8);
                D3D12_RESOURCE_BARRIER lu{}; lu.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; lu.UAV.pResource = private_[kPHudLearned].texture.Get();
                list_->ResourceBarrier(1, &lu);
            }
            c.flags = 2u | (depth_inverted ? 16u : 0u) | (attached ? 32u : 0u) | (check_step == 2 ? 256u : 0u) | (hud_edges_first() ? 4194304u : 0u);
            // The gate: the two dispatches below with their groups, or none.
            static const bool no_gate = GetEnvironmentVariableW(L"FW_HUD_CHECK_EVERY", nullptr, 0) != 0;  // (every frame, as before)
            XConstants g = c; g.mv_size[0] = (cw + 7) / 8; g.mv_size[1] = (ch + 7) / 8;
            if (!no_gate) {
                x_dispatch(cs_hud_gate_.Get(), &g, kXHudSrv, kXHudGateUav, 1, 1);
                auto to_args = transition_barrier(hud_gate_args_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                list_->ResourceBarrier(1, &to_args);
            }
            ID3D12Resource* const gated = no_gate ? nullptr : hud_gate_args_.Get();
            D3D12_RESOURCE_BARRIER counts{}; counts.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; counts.UAV.pResource = hud_counts_.Get();
            x_dispatch(cs_clear_counts_.Get(), &c, kXHudSrv, kXWorldUav, 1, 1);
            list_->ResourceBarrier(1, &counts);
            set_x_uav(kXKindUav + 0, kPHudKind);
            device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, &raw, cpu(note_desc(kXKindUav + 1, hud_counts_.Get())));
            transition(private_[kPHudKind], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            x_dispatch(cs_hud_count_.Get(), &c, kXHudSrv, kXKindUav, g.mv_size[0], g.mv_size[1], gated, 0);
            transition(private_[kPHudKind], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // (the counts to the log, and to cs_hud_apply)
            {
                auto to_copy = transition_barrier(hud_counts_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list_->ResourceBarrier(1, &to_copy);
                list_->CopyBufferRegion(hud_readback_.Get(), UINT64(frame_index_) * 16, hud_counts_.Get(), 0, 8);
                auto to_read = transition_barrier(hud_counts_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                list_->ResourceBarrier(1, &to_read);
                hud_pending_[frame_index_] = true;
                hud_pending_seq_[frame_index_] = intake_seq_;
                hud_count_scale_[frame_index_] = check_step * check_step;
            }
            x_dispatch(cs_hud_apply_.Get(), &c, kXHudApplySrv, kXHudApplyUav, g.mv_size[0], g.mv_size[1], gated, 12);
            {
                auto back = transition_barrier(hud_counts_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                list_->ResourceBarrier(1, &back);
            }
            if (!no_gate) {
                auto to_uav = transition_barrier(hud_gate_args_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                list_->ResourceBarrier(1, &to_uav);
            }
            transition(private_[kPWorld], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[kPHudLearned], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // The tiles: what the upscaler-output detector finds is HUD only where it joins HUD it confirms (see cs_hud_tiles,
            // cs_hud_spread, cs_mask).
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXTilesSrv + i, i == 1 ? kPHudScore : i == 2 ? kPWorld : kPHudLearned);
            set_x_uav(kXTilesUav + 0, kPHudTiles); set_x_uav(kXTilesUav + 1, kPHudTiles);
            transition(private_[kPHudTiles], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            x_dispatch(cs_hud_tiles_.Get(), &c, kXTilesSrv, kXTilesUav, (tw + 7) / 8, (th + 7) / 8);
            // (six passes, blocks shifted by half a block every other one: a panel up to ~5 blocks of 128 px across)
            D3D12_RESOURCE_BARRIER tu{}; tu.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; tu.UAV.pResource = private_[kPHudTiles].texture.Get();
            for (int pass = 0; pass < 6; ++pass) {
                list_->ResourceBarrier(1, &tu);
                XConstants sp = c;
                const UINT off = (pass & 1) ? 8u : 0u;
                sp.rect[0] = sp.rect[1] = off;
                x_dispatch(cs_hud_spread_.Get(), &sp, kXTilesSrv, kXTilesUav, (tw + off + 15) / 16, (th + off + 15) / 16);
            }
            transition(private_[kPHudTiles], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            // (the confirmation only while the learned detection is learning here: in a game where it barely does - dark
            // scenes held back by its guard, DOOM Eternal: 0-49 of 300 frames - it confirmed almost nothing, and almost
            // all of the HUD found was dropped and warped. Then what the upscaler's output finds is taken as it is,
            // with the camera-motion check alone, as before the confirmation; see learning_stalled_)
            confirmed_tiles = !learning_stalled_;
        }
    }
    // (the learned detection: not over a HUD the game hands over - it cost ~2.4 ms per game frame at 4K for nothing, and
    // could add to the layer's exact HUD what it learned)
    // (the progressive detection's tile marks hold only while this path runs frame after frame on the same score map)
    if (!(hud && previous && !from_scene && !from_hudless && !from_layer && !hidden) || reset) hud_marks_valid_ = false;
    if (hud && previous && !from_scene && !from_hudless && !from_layer && !hidden) {
        hud_ref_ = reset_hud_ ? 0 : 2;  // (not on the frame the upscaler output or a layer stopped: the map still holds what they gave, cleared next frame)
        set_x_srv(kXHudSrv + 0, kPBackbuffer);
        set_x_srv(kXHudSrv + 1, kPPrevious);
        set_x_srv(kXHudSrv + 2, kPDepth);
        set_x_srv(kXHudSrv + 3, kPObject);
        for (UINT i = 4; i < kXSrvCount; ++i) set_x_srv(kXHudSrv + i, kPDepth);
        // (the pass after the count reads each pixel's classification at t5)
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXHudAfterSrv + i, i == 0 ? kPBackbuffer : i == 1 ? kPPrevious : i == 2 ? kPDepth :
                                                                            i == 3 ? kPObject : i == 4 ? kPDepth : kPHudKind);
        set_x_uav(kXHudUav + 0, kPHudScore);
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.Buffer.NumElements = 4; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, &raw, cpu(note_desc(kXHudUav + 1, hud_counts_.Get())));
        c.flags = 2u | (depth_inverted ? 16u : 0u) | (attached ? 32u : 0u) | (hud_edges_first() ? 4194304u : 0u);
        // (set_hud_sparse: where nothing is learned yet, one pixel of each 2x2 a frame, turning - see cs_hud_count; the score read
        // at t4 as the frame before left it. The counts come out as estimates of the whole frame's: the log's scale stays 1)
        const float alpha_before = c.alpha;
        // (every pixel for the first 16 frames of a detection - a fresh one, or after reset_hud_detection: sparse from the start, a
        // HUD element was found only once a sample had landed on it and its tile filled in - a crosshair over a near wall not
        // found in 7 frames, pipeline test I. Then sparse, its marks built afresh from the score - flag 4096)
        const bool hud_sparse = hud_sparse_ && hud_full_left_ <= 0;
        if (hud_full_left_ > 0) { --hud_full_left_; hud_marks_valid_ = false; }
        if (hud_sparse) {
            static const bool all_sparse = std::getenv("FW_HUD_SPARSE_ALL") != nullptr;
            c.flags |= 1024u | (all_sparse ? 2048u : 0u) | (hud_marks_valid_ ? 0u : 4096u);
            hud_marks_valid_ = true;
            c.alpha = float(hud_sparse_turn_++ & 15u);
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC marks = raw;  // (the counts and the tiles' marks and levels after them)
        marks.Buffer.NumElements = (16 + 3 * kHudTileHalf) / 4;
        if (hud_sparse) device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, &marks, cpu(note_desc(kXHudUav + 1, hud_counts_.Get())));  // (cs_hud too)
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_RESOURCE_BARRIER counts{}; counts.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; counts.UAV.pResource = hud_counts_.Get();
        x_dispatch(cs_clear_counts_.Get(), &c, kXHudSrv, kXHudUav, 1, 1);
        list_->ResourceBarrier(1, &counts);
        set_x_uav(kXKindUav + 0, kPHudKind);
        device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, hud_sparse ? &marks : &raw, cpu(note_desc(kXKindUav + 1, hud_counts_.Get())));
        transition(private_[kPHudKind], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const UINT hgx = hud_sparse ? (ow + 31) / 32 : (ow + 7) / 8, hgy = hud_sparse ? (oh + 31) / 32 : (oh + 7) / 8;  // (see cs_hud_count)
        x_dispatch(cs_hud_count_.Get(), &c, kXHudSrv, kXKindUav, hgx, hgy);
        hud_count_scale_[frame_index_] = 1;
        list_->ResourceBarrier(1, &counts);
        transition(private_[kPHudKind], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_hud_.Get(), &c, kXHudAfterSrv, kXHudUav, hgx, hgy);
        c.alpha = alpha_before;
        // The counters go to the log (how often the whole-frame guard holds learning back).
        auto to_copy = transition_barrier(hud_counts_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list_->ResourceBarrier(1, &to_copy);
        list_->CopyBufferRegion(hud_readback_.Get(), UINT64(frame_index_) * 16, hud_counts_.Get(), 0, 8);
        std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
        list_->ResourceBarrier(1, &to_copy);
        hud_pending_[frame_index_] = true;
        hud_pending_seq_[frame_index_] = intake_seq_;
    }
    transition(private_[kPHudScore], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    pass_stamp(kPassHud);
    // The share of the turn followed (follow_share, this frame's), in place of the attached pixels and the stretch.
    const bool shared = share && attached && keep_attached && share_built_ && private_[kPShare].width == w && private_[kPShare].height == h;
    // Camera-attached pixels, widened once at render resolution (the mask reads one value per pixel; with the share only
    // for the sight reticles).
    const bool keep_att = attached && keep_attached && (!shared || reticles) && ensure_private(kPAttached, w, h, DXGI_FORMAT_R8_UNORM);
    if (keep_att && !(motion_ref_ && ref_built_ && private_[kPAttached].width == w && private_[kPAttached].height == h)) {  // (set_motion_reference: written by cs_ref_pick)
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXAttSrv + i, kPObject);
        set_x_uav(kXAttUav + 0, kPAttached); set_x_uav(kXAttUav + 1, kPAttached);
        transition(private_[kPAttached], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        XConstants ac = c;
        ac.flags = progressive_exact_ ? 1u : 0u;  // (the neighbours from the group's memory - see cs_attached; it reads no other flag)
        x_dispatch(cs_attached_.Get(), &ac, kXAttSrv, kXAttUav, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
        transition(private_[kPAttached], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    // Sight reticles drawn without depth (option, see cs_ret_layer): with the character/weapon held and the previous
    // game frame's picture to compare this one with (the HUD-less pictures when the previous one is HUD-less).
    bool reticle = false;
    UINT sight_cell = 0;  // (the sight windows found this frame: their cells' size - 0, none looked for)
    // (the layer only while a sight's window was seen in the last 8 game frames - cs_ret_args' count, read back every frame. Used
    // whenever it existed, it kept what it last held after the window had gone: a patch of an old one at the screen's centre,
    // Requiem captures 2-3 (2026-11-09), drawn into every refresh with no sight anywhere - a dark streak on a wall. Seen again
    // after a gap: made again from nothing - both textures, no history - so nothing older than the gap comes back)
    const bool window_lately = (ret_seen_bits_ & 0xFFull) != 0;
    if (reticles && keep_att && previous_valid_ && private_[kPPrevious].texture && private_[kPPrevious].width == ow &&
        private_[kPPrevious].height == oh) {
        const PrivateId current = previous_from_hudless_ ? kPHudless : kPBackbuffer;
        // cells of 0.55% of the render height (4 px at 720p)
        const UINT cell = std::max(1u, static_cast<UINT>(std::lround(0.0055 * double(c.rect[3]))));
        const UINT cw = (c.rect[2] + cell - 1) / cell, ch = (c.rect[3] + cell - 1) / cell;
        ID3D12Resource* const history_before = private_[kPRetA].texture.Get();
        const bool layers = ret_layers_ready(ow, oh);
        reticle = private_[current].texture && private_[current].width == ow && private_[current].height == oh &&
                  ensure_private(kPRetCells, cw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                  ensure_private(kPRetEncl, cw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT);
        ID3D12Resource* const dirty_before = private_[kPRetDirtyA].texture.Get();
        reticle = reticle && ensure_private(kPRetDirtyA, cw, ch, DXGI_FORMAT_R32_UINT) && ensure_private(kPRetDirtyB, cw, ch, DXGI_FORMAT_R32_UINT);
        if (reticle) {
            sight_cell = cell;
            const bool fresh = !layers || private_[kPRetA].texture.Get() != history_before;
            // (new cell maps or new layers: nothing known of what the layers hold - every cell taken as holding something, once each)
            if (private_[kPRetDirtyA].texture.Get() != dirty_before || fresh) ret_written_[0] = ret_written_[1] = 0;
            XConstants k = c;
            k.mv_size[0] = cw; k.mv_size[1] = ch;
            k.groups_x = cell;
            // reach: 25% of the screen height, in cells (sight windows of any size; the gun is needed in all 8 directions)
            k.threshold = std::ceil(0.25f * float(c.rect[3]) / float(cell));
            k.flags = (fresh ? 2u : 0u) | (depth_inverted ? 16u : 0u) | (progressive_exact_ ? 1048576u : 0u);  // (16: cs_ret_cells' nearness; 1048576: see ret_out_of_reach)
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXRetCellsSrv + i, i == 1 ? kPDepth : kPObject);
            set_x_uav(kXRetCellsUav + 0, kPRetCells); set_x_uav(kXRetCellsUav + 1, kPRetCells);
            transition(private_[kPRetCells], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // (cells of up to 8 px without the loop - see cs_ret_cells_flat; FW_RET_CELLS_OLD / set_ret_cells_old, development: the loop)
            static const bool cells_old_env = std::getenv("FW_RET_CELLS_OLD") != nullptr;
            x_dispatch((cell <= 8 && !cells_old_env && !ret_cells_old_ ? cs_ret_cells_flat_ : cs_ret_cells_).Get(), &k, kXRetCellsSrv, kXRetCellsUav, (cw + 7) / 8, (ch + 7) / 8);
            transition(private_[kPRetCells], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
            raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
            raw.Buffer.NumElements = kRetTrackN + 8; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            D3D12_RESOURCE_BARRIER buf{}; buf.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; buf.UAV.pResource = ret_buf_.Get();
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXRetEnclSrv + i, kPRetCells);
            set_x_uav(kXRetEnclUav + 0, kPRetEncl);
            device_->CreateUnorderedAccessView(ret_buf_.Get(), nullptr, &raw, cpu(note_desc(kXRetEnclUav + 1, ret_buf_.Get())));
            transition(private_[kPRetEncl], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            x_dispatch(cs_ret_enclose_.Get(), &k, kXRetEnclSrv, kXRetEnclUav, (cw + 7) / 8, (ch + 7) / 8);
            // The passes over the whole screen only while a sight's window was seen lately (cs_ret_args): no cost elsewhere.
            list_->ResourceBarrier(1, &buf);
            raw.Buffer.NumElements = 8;
            device_->CreateUnorderedAccessView(ret_args_.Get(), nullptr, &raw, cpu(note_desc(kXRetArgsUav + 0, ret_args_.Get())));
            raw.Buffer.NumElements = kRetTrackN + 8;
            device_->CreateUnorderedAccessView(ret_buf_.Get(), nullptr, &raw, cpu(note_desc(kXRetArgsUav + 1, ret_buf_.Get())));
            XConstants a = k;
            // (flag 4 - run the full-screen passes anyway - clears what old layers hold; without layers there is nothing to
            // clear, and it would read back as a window seen: the layers made in every game)
            a.flags = ((ret_ran_ && !(ret_restart_ && window_lately)) || !layers) ? 0u : 4u;  // (4 too when made again after a gap)
            x_dispatch(cs_ret_args_.Get(), &a, kXRetEnclSrv, kXRetArgsUav, 1, 1);
            ret_ran_ = true;
            list_->ResourceBarrier(1, &buf);
            // (whether a sight's window shows, read back: the layers are made once it does - see ret_layers_ready - and used while it does)
            {
                auto to_copy = transition_barrier(ret_args_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list_->ResourceBarrier(1, &to_copy);
                list_->CopyBufferRegion(ret_args_readback_.Get(), UINT64(frame_index_) * 32, ret_args_.Get(), 0, 32);
                std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
                list_->ResourceBarrier(1, &to_copy);
                ret_args_pending_[frame_index_] = true;
            }
        }
        reticle = reticle && layers;
        if (reticle && !window_lately) ret_restart_ = true;
        if (reticle && window_lately) {
            const bool fresh = private_[kPRetA].texture.Get() != history_before || ret_restart_;
            if (ret_restart_) { ret_written_[0] = ret_written_[1] = 0; ret_restart_ = false; }  // (every group rewrites both, in turn)
            const PrivateId from = ret_flip_ ? kPRetB : kPRetA, to = ret_flip_ ? kPRetA : kPRetB;
            XConstants k = c;
            k.mv_size[0] = cw; k.mv_size[1] = ch;
            k.groups_x = cell;
            k.threshold = std::ceil(0.25f * float(c.rect[3]) / float(cell));
            k.flags = fresh ? 2u : 0u;
            D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
            raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
            raw.Buffer.NumElements = kRetTrackN + 8; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            D3D12_RESOURCE_BARRIER buf{}; buf.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; buf.UAV.pResource = ret_buf_.Get();
            auto to_args = transition_barrier(ret_args_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            list_->ResourceBarrier(1, &to_args);
            // Where the reticle went since the previous frame (cs_ret_align, cs_ret_pick), into the cells (cs_ret_shift).
            if (!fresh) {
                for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXRetAlignSrv + i, i == 1 ? from : current);
                set_x_uav(kXRetAlignUav + 0, kPRetCells);
                device_->CreateUnorderedAccessView(ret_buf_.Get(), nullptr, &raw, cpu(note_desc(kXRetAlignUav + 1, ret_buf_.Get())));
                x_dispatch(cs_ret_align_.Get(), &k, kXRetAlignSrv, kXRetAlignUav, 0, 0, ret_args_.Get(), 0);
                list_->ResourceBarrier(1, &buf);
            }
            device_->CreateUnorderedAccessView(ret_buf_.Get(), nullptr, &raw, cpu(note_desc(kXRetPickUav + 0, ret_buf_.Get())));
            device_->CreateUnorderedAccessView(ret_buf_.Get(), nullptr, &raw, cpu(note_desc(kXRetPickUav + 1, ret_buf_.Get())));
            x_dispatch(cs_ret_pick_.Get(), &k, kXRetCellsSrv, kXRetPickUav, 1, 1);
            list_->ResourceBarrier(1, &buf);
            set_x_uav(kXRetShiftUav + 0, kPRetEncl);
            device_->CreateUnorderedAccessView(ret_buf_.Get(), nullptr, &raw, cpu(note_desc(kXRetShiftUav + 1, ret_buf_.Get())));
            D3D12_RESOURCE_BARRIER encl{}; encl.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; encl.UAV.pResource = private_[kPRetEncl].texture.Get();
            list_->ResourceBarrier(1, &encl);  // (the enclosure written above, read and rewritten here)
            x_dispatch(cs_ret_shift_.Get(), &k, kXRetEnclSrv, kXRetShiftUav, (cw + 7) / 8, (ch + 7) / 8);
            transition(private_[kPRetEncl], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            const PrivateId srvs[kXSrvCount] = {current, kPPrevious, kPDepth, kPAttached, kPRetEncl, from};
            for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXRetSrv + i, srvs[i]);
            const PrivateId dirty = to == kPRetA ? kPRetDirtyA : kPRetDirtyB;
            set_x_uav(kXRetUav + 0, to); set_x_uav(kXRetUav + 1, dirty);
            transition(private_[to], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(private_[dirty], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            XConstants lk = k;
            std::uint32_t& written = ret_written_[to == kPRetA ? 0 : 1];
            const std::uint32_t frames[2] = {written, ++ret_frame_};
            std::memcpy(lk.mv_scale, frames, sizeof(frames));
            written = ret_frame_;
            x_dispatch(cs_ret_layer_.Get(), &lk, kXRetSrv, kXRetUav, 0, 0, ret_args_.Get(), 16);
            transition(private_[dirty], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            std::swap(to_args.Transition.StateBefore, to_args.Transition.StateAfter);
            list_->ResourceBarrier(1, &to_args);
            transition(private_[to], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            ret_flip_ = !ret_flip_;
            ret_latest_ = to;
        }
    }
    if (!reticle) ret_ran_ = false;
    layer_built_ = reticle && window_lately;
    // The stretch around them (option): the distance share, in two passes.
    // (set_motion_reference: the follow texture is every pixel's share of the camera's motion, written with the analysis - cs_ref_frac)
    const bool ref_follow = motion_ref_ && ref_frac_built_ && keep_att && !shared && private_[kPRamp].width == w && private_[kPRamp].height == h;
    const bool ramp = ref_follow || (!motion_ref_ && keep_att && !shared && stretch > 0 && ensure_private(kPRampRows, w, h, DXGI_FORMAT_R8_UNORM) &&
                                     ensure_private(kPRamp, w, h, DXGI_FORMAT_R8_UNORM));
    if (ramp && !ref_follow) {
        XConstants a = c;
        a.mv_size[0] = static_cast<std::uint32_t>(std::clamp(stretch, 1, 32));
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXRowsSrv + i, kPAttached);
        set_x_uav(kXRowsUav + 0, kPRampRows); set_x_uav(kXRowsUav + 1, kPRampRows);
        transition(private_[kPRampRows], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_ramp_rows_.Get(), &a, kXRowsSrv, kXRowsUav, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
        transition(private_[kPRampRows], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXRampSrv + i, kPRampRows);
        set_x_uav(kXRampUav + 0, kPRamp); set_x_uav(kXRampUav + 1, kPRamp);
        transition(private_[kPRamp], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_ramp_.Get(), &a, kXRampSrv, kXRampUav, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
        transition(private_[kPRamp], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    pass_stamp(kPassCharacter);
    // (16 bits: the follow share moves pixels by up to hundreds of px; x, y the turn's shares, z the movement's - see cs_mask.
    // Not with the share: the warp reads the shares and the HUD themselves - see ow_mask_at)
    // (dev, set_share_full_mask: with the share too - as 2.0.0 - the warp mask at output resolution, the warp reading it)
    const bool direct = shared && !share_full_mask_;
    if (direct) {
        if (private_[kPWarpMask].texture) retire(kPWarpMask);
    } else if (!ensure_private(kPWarpMask, ow, oh, DXGI_FORMAT_R16G16B16A16_UNORM)) {
        return nullptr;
    }
    set_x_srv(kXMaskSrv + 0, kPHudScore);
    set_x_srv(kXMaskSrv + 1, keep_att ? kPAttached : kPHudScore);
    set_x_srv(kXMaskSrv + 2, world ? kPWorld : kPHudScore);
    set_x_srv(kXMaskSrv + 3, ramp ? kPRamp : shared && sight_cell ? kPRetEncl : kPHudScore);
    for (UINT i = 4; i < kXSrvCount; ++i) set_x_srv(kXMaskSrv + i, kPHudScore);
    if (confirmed_tiles) set_x_srv(kXMaskSrv + 4, kPHudTiles);
    if (shared) set_x_srv(kXMaskSrv + 5, kPShare);  // (t5: the two shares, see cs_mask)
    // (set_mask_smooth: cs_mask into a scratch texture, cs_mask_smooth from there into the mask - the warp mask stays as it is)
    const bool smooth = mask_smooth_ && direct && shared && ensure_private(kPMaskRaw, ow, oh, DXGI_FORMAT_R8_UNORM);
    const PrivateId mask_out = smooth ? kPMaskRaw : kPMask;
    set_x_uav(kXMaskUav + 0, mask_out); set_x_uav(kXMaskUav + 1, direct ? mask_out : kPWarpMask);
    c.flags = (hud ? 4u : 0u) | (keep_att ? 8u : 0u) | (world ? 64u : 0u) | (world && world_half ? 65536u : 0u) | (ramp ? 128u : 0u) | (confirmed_tiles ? 256u : 0u) |
              (shared ? 512u : 0u) | (direct ? 1024u : 0u) | (shared && sight_cell ? 2048u : 0u) | (outline_scenery_ ? 4096u : 0u) | (carried_edge_ ? 8192u : 0u) | (outline_wide_ ? 16384u : 0u) |
              (motion_ref_ && ref_built_ && !shared ? 32768u : 0u);
    c.groups_x = sight_cell;
    if (pass_limits_) c.flags |= 268435456u;  // (groups with nothing carried around them: the HUD alone - see cs_mask)
    if (progressive_exact_) c.flags |= 536870912u;  // (each test's reads only where the one before passed - see cs_mask)
    if (shared && sight_cell) transition(private_[kPRetEncl], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);  // (no layers yet: left as written)
    stretch_built_ = ramp || shared;  // (the warp's follow share: flag 128)
    share_mask_built_ = direct;
    transition(private_[mask_out], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!direct) transition(private_[kPWarpMask], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    x_dispatch(cs_mask_.Get(), &c, kXMaskSrv, kXMaskUav, (ow + 7) / 8, (oh + 7) / 8);
    transition(private_[mask_out], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (smooth) {
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXSmoothSrv + i, kPMaskRaw);
        set_x_uav(kXSmoothUav + 0, kPMask); set_x_uav(kXSmoothUav + 1, kPMask);
        transition(private_[kPMask], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_mask_smooth_.Get(), &c, kXSmoothSrv, kXSmoothUav, (ow + 7) / 8, (oh + 7) / 8);
        transition(private_[kPMask], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    } else if (private_[kPMaskRaw].texture) {
        retire(kPMaskRaw);
    }
    if (!direct) transition(private_[kPWarpMask], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    mask_ready_ = true;
    built_mask_ = true;
    pass_stamp(kPassMask);
    return private_[kPMask].texture.Get();
}

bool Renderer::detect_hud_from_scene(const XConstants& base, bool fill, PrivateId out) {
    const UINT ow = private_[kPBackbuffer].width, oh = private_[kPBackbuffer].height;
    XConstants c = base;
    c.grid[0] = (ow + kSceneTile - 1) / kSceneTile; c.grid[1] = (oh + kSceneTile - 1) / kSceneTile;
    if (c.grid[0] * c.grid[1] > kSceneMaxTiles) return false;
    set_x_srv(kXSceneSrv + 0, kPBackbuffer);
    set_x_srv(kXSceneSrv + 1, kPScene);
    for (UINT i = 2; i < kXSrvCount; ++i) set_x_srv(kXSceneSrv + i, kPScene);
    set_x_uav(kXSceneUav + 0, out);
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.Buffer.NumElements = kSceneFitBytes / 4; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device_->CreateUnorderedAccessView(scene_fit_.Get(), nullptr, &raw, cpu(note_desc(kXSceneUav + 1, scene_fit_.Get())));
    transition(private_[out], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_RESOURCE_BARRIER fit{}; fit.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; fit.UAV.pResource = scene_fit_.Get();
    auto run_pass = [&](ID3D12PipelineState* pso, UINT read, UINT write, UINT rule, UINT gx, UINT gy) {
        c.rect[0] = read; c.rect[1] = write; c.rect[2] = rule; c.rect[3] = 0;
        x_dispatch(pso, &c, kXSceneSrv, kXSceneUav, gx, gy);
        list_->ResourceBarrier(1, &fit);
    };
    UINT stamp = 0;
    auto mark = [&]() { if (scene_stamps_ && log_stamps_) list_->EndQuery(scene_stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * kSceneStamps + stamp++); };
    auto run = [&](ID3D12PipelineState* pso, UINT read, UINT write, UINT rule, UINT gx, UINT gy) {
        run_pass(pso, read, write, rule, gx, gy);
        mark();
    };
    const UINT hx = (ow / 4 + 7) / 8, hy = (oh / 4 + 7) / 8;  // (a sample every 4th pixel - see kStride)
    mark();
    run(cs_scene_clear_.Get(), 0, 0, 0, 1, 1);
    run(cs_scene_accum_.Get(), 0, 0, 0, hx, hy);   // curve 0 from every pixel
    run(cs_scene_finish_.Get(), 0, 0, 0, 1, 1);
    run(cs_scene_accum_.Get(), 0, 1, 1, hx, hy);   // curve 1 without what curve 0 misses
    run(cs_scene_finish_.Get(), 0, 1, 0, 1, 1);
    run(cs_scene_grey_.Get(), 0, 0, 0, hx, hy);    // wash-out 0 over curve 1, from every pixel (what the
    run(cs_scene_grey_finish_.Get(), 0, 0, 0, 1, 1);  // curve misses systematically is what it must learn)
    run(cs_scene_wash_.Get(), 1, 0, 0, hx, hy);
    run(cs_scene_wash_finish_.Get(), 0, 0, 0, 1, 1);
    run(cs_scene_tiles_.Get(), 1, 0, 0, c.grid[0], c.grid[1]);  // tile set 0 over predictor 1, every pixel
    run(cs_scene_accum_.Get(), 0, 2, 2, hx, hy);   // then all again without what that still misses:
    run(cs_scene_finish_.Get(), 0, 2, 0, 1, 1);    // curve 2,
    run(cs_scene_grey_.Get(), 0, 1, 2, hx, hy);    // wash-out 1 over curve 2,
    run(cs_scene_grey_finish_.Get(), 0, 1, 0, 1, 1);
    run(cs_scene_wash_.Get(), 2, 1, 2, hx, hy);
    run(cs_scene_wash_finish_.Get(), 0, 1, 0, 1, 1);
    run(cs_scene_tiles_.Get(), 2, 1, 2, c.grid[0], c.grid[1]);  // tile set 1 over predictor 2
    run(cs_scene_hud_.Get(), 2, 1, 0, (ow + 15) / 16, (oh + 15) / 16);  // (2x2 pixels a thread - see cs_scene_hud)
    // (alpha marks the filled pixels: the game's format when it has one, half-float otherwise)
    const DXGI_FORMAT fill_format = private_[kPBackbuffer].format == DXGI_FORMAT_R11G11B10_FLOAT ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                                                                                : private_[kPBackbuffer].format;
    if (fill && ensure_private(kPFill, ow, oh, fill_format)) {
        transition(private_[kPHudScore], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        set_x_srv(kXFillSrv + 0, kPBackbuffer);
        set_x_srv(kXFillSrv + 1, kPScene);
        set_x_srv(kXFillSrv + 2, kPHudScore);
        for (UINT i = 3; i < kXSrvCount; ++i) set_x_srv(kXFillSrv + i, kPScene);
        set_x_uav(kXFillUav + 0, kPFill);
        device_->CreateUnorderedAccessView(scene_fit_.Get(), nullptr, &raw, cpu(note_desc(kXFillUav + 1, scene_fit_.Get())));
        transition(private_[kPFill], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        c.rect[0] = 2; c.rect[1] = 1; c.rect[2] = 0; c.rect[3] = 0;
        x_dispatch(cs_scene_fill_.Get(), &c, kXFillSrv, kXFillUav, (ow + 7) / 8, (oh + 7) / 8);
        transition(private_[kPFill], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        fill_ready_ = true;
    }
    // The HUD pixel count and the passes' times go to the log - only while it is written (set_log_stamps).
    if (log_stamps_) {
        auto to_copy = transition_barrier(scene_fit_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list_->ResourceBarrier(1, &to_copy);
        list_->CopyBufferRegion(hud_readback_.Get(), UINT64(frame_index_) * 16 + 8, scene_fit_.Get(), kSceneHudCount, 4);
        std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
        list_->ResourceBarrier(1, &to_copy);
        if (scene_stamps_)
            list_->ResolveQueryData(scene_stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * kSceneStamps, kSceneStamps,
                                    scene_stamps_readback_.Get(), UINT64(frame_index_) * kSceneStamps * 8);
        hud_scene_pending_[frame_index_] = true;
    }
    hud_scene_pixels_ = double(ow) * double(oh);
    return true;
}

bool Renderer::own_warp(const IngestedSource& src, bool use_ui_tags, bool use_mask, const float source_to_target[16], bool depth_inverted,
                        bool memory, int generated, bool soft_edge, const float* input_to_target) {
    // (a capture pending - set_paths_capture: the same warp first with its paths, kept in kPPaths; the same textures bound
    // both times, so the descriptors the first one's dispatches read are the second's too)
    if (paths_capture_ && !in_paths_ && private_[kPOutput].texture) {
        in_paths_ = true;
        const bool paths = warp_paths_, blocks = warp_blocks_;
        warp_paths_ = true; warp_blocks_ = false;
        const bool ok = own_warp(src, use_ui_tags, use_mask, source_to_target, depth_inverted, memory, generated, soft_edge, input_to_target);
        warp_paths_ = paths; warp_blocks_ = blocks;
        in_paths_ = false;
        const auto& out = private_[kPOutput];
        if (ok && ensure_private(kPPaths, out.width, out.height, out.format)) {
            transition(private_[kPOutput], D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(private_[kPPaths], D3D12_RESOURCE_STATE_COPY_DEST);
            list_->CopyResource(private_[kPPaths].texture.Get(), private_[kPOutput].texture.Get());
            transition(private_[kPPaths], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }
    // (development, set_seam_clobber: the intake's own values scrambled for this warp, put back on the way out)
    struct Unscramble { Renderer* r = nullptr; LiveValues saved{}; ~Unscramble() { if (r) r->set_live_values(saved); } } unscramble;
    if (split_ && seam_clobber_ && !in_paths_) {
        unscramble.saved = live_values(); unscramble.r = this;
        LiveValues x = unscramble.saved;
        for (bool* b : {&x.built_mask, &x.mask_ready, &x.fill_ready, &x.stretch_built, &x.share_mask_built, &x.layer_built, &x.game_vectors, &x.flow_ui_masked, &x.share_orbit, &x.mem_front_valid,
                        &x.blend_linear, &x.layer_linear, &x.layer_full}) *b = !*b;
        x.layer_trust = x.layer_trust == 2 ? 1 : 2;
        x.ret_latest = x.ret_latest == kPRetA ? kPRetB : kPRetA;
        x.mem_pending = x.mem_pending == 0 ? 1 : 0; x.mem_last = x.mem_last == 0 ? 1 : 0;
        set_live_values(x);
    }
    // (the shown set with split queues)
    if (!src.valid || !src.has_depth || !private_[kPOutput].texture || !shown(kPDepth).texture) return false;
    // (GPU time by pass, the warps whose stamps fit the list's - see pass_stamp; not the paths capture's own warp)
    const bool stamps = !in_paths_ && pass_count_[frame_index_] + 6 <= kPassStamps;
    auto stamp = [&](IntakePass p) { if (stamps) pass_stamp(p); };
    stamp(kPassWarpStart);
    const bool split = use_ui_tags && src.has_hudless && src.has_ui && shown(kPHudless).texture && shown(kPUi).texture;
    const bool mask_ready = split_ ? shown_.mask : mask_ready_;
    // (the shown frame's, with split queues - see FrameMeta)
    // (FW_SEAM_NEGATIVE, development: the warp reads the intake's own values - with set_seam_clobber the hashes must move; the
    // check that the scenes exercise them)
    static const bool seam_negative = std::getenv("FW_SEAM_NEGATIVE") != nullptr;
    const bool from_shown = split_ && !seam_negative;
    const bool game_vectors = from_shown ? shown_.game_vectors : game_vectors_, flow_ui_masked = from_shown ? shown_.flow_ui_masked : flow_ui_masked_;
    const bool share_orbit = from_shown ? shown_.share_orbit : share_orbit_, mem_front_valid = from_shown ? shown_.mem_front_valid : mem_front_valid_;
    const bool blend_linear = from_shown ? shown_.blend_linear : blend_linear_, layer_linear = from_shown ? shown_.layer_linear : layer_linear_;
    const bool layer_full = from_shown ? shown_.layer_full : layer_full_;
    const int layer_trust = from_shown ? shown_.layer_trust : layer_trust_;
    const UINT ow = private_[kPOutput].width, oh = private_[kPOutput].height;
    // (with the follow share: the no-warp mask and the shares at render resolution - see ow_mask_at)
    const bool share_mask = (split_ ? shown_.share_mask : share_mask_built_) && shown(kPMask).texture && shown(kPMask).width == ow &&
                            shown(kPMask).height == oh && shown(kPShare).texture && shown(kPShare).width == shown(kPDepth).width &&
                            shown(kPShare).height == shown(kPDepth).height;
    const bool mask = use_mask && mask_ready && (share_mask || (shown(kPWarpMask).texture && shown(kPWarpMask).width == ow &&
                                                                shown(kPWarpMask).height == oh));
    const PrivateId mask_id = share_mask ? kPMask : kPWarpMask;
    XConstants c{};
    std::memcpy(c.clip_to_prev, source_to_target, sizeof(c.clip_to_prev));
    c.out_size[0] = ow; c.out_size[1] = oh;
    const UINT dw = shown(kPDepth).width, dh = shown(kPDepth).height;
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, dw, dh};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, dw - r.x); c.rect[3] = std::min(r.h, dh - r.y);
    c.grid[0] = dw; c.grid[1] = dh;
    // Row 2 (the rendered depth) does not reach x, y or w: a pure turn, the same for every depth.
    const float* m = source_to_target;
    const float scale = std::max({std::fabs(m[0]), std::fabs(m[5]), std::fabs(m[12]), std::fabs(m[13]), std::fabs(m[14]), std::fabs(m[15]), 1e-6f});
    // (a pure turn - nothing in the camera's matrix depends on depth - was warped without depth, by the search, as if every
    // pixel moved alike. With the forward splat on, never: with the follow share each spot moves by its own share - a
    // character none of it, the scenery all - and the search lost what is carried while the scenery swept past it: a gun in
    // a character's hand broke into pieces whenever the camera turned, RE2 - only in the refreshes between game frames, so
    // no capture ever showed it as bad as it looked. Pure turns are most of RE2's: the forward splat, with depth)
    // (whatever the forward splat is set to: tied to it, the splat off dropped the depth on every pure turn - and with the depth
    // the continuous warp, which needs it: the old holding by the search instead, every frame of AC6 seq_1, measured 2026-11-10.
    // splat_turns_ off - development, FW_SEARCH_TURNS - is the depthless search on pure turns, as before 2026-10-16)
    const bool no_depth = std::fabs(m[8]) <= 1e-6f * scale && std::fabs(m[9]) <= 1e-6f * scale && std::fabs(m[11]) <= 1e-6f * scale &&
                          !splat_turns_;
    const bool fill_ready = split_ ? shown_.fill : fill_ready_;
    const bool fill = mask && !split && fill_ready && shown(kPFill).width == ow && shown(kPFill).height == oh;
    const bool remembered = memory && mask && shown_.mem >= 0 && private_[kPMem0 + shown_.mem].texture;
    const bool stretched = mask && (split_ ? shown_.stretch : stretch_built_);
    c.flags = (split ? 1u : 0u) | (mask ? 2u : 0u) | (fill ? 4u : 0u) | (depth_inverted ? 16u : 0u) | (no_depth ? 32u : 0u) |
              (remembered ? 64u : 0u) | (stretched ? 128u : 0u) | (soft_edge ? 1024u : 0u) |
              (mask && share_mask ? 16384u : 0u) | (warp_paths_ ? 32768u : 0u);
    float wc[kWConstants] = {};
    tether_span_bits_ = 0;  // (set with the solve below - see ow_tether_quiet)
    wc[29] = (whole_pixels_ ? 4.0f : 0.0f) + 8.0f * float(tether_code());  // (the "Whole pixels" setting, on top of the claims' kind - see ow_pick, ow_claims_kind; + 8 x the stretch limit's code, see tether_limit_at)
    // (the characters carried on along their own motion - see ow_own: the cells of the shown frame, this many game frames on)
    // (set_objects_between: back instead - negative; not on one of the game's generated images, which has them at its own moment)
    const float own_frames = objects_between_ ? (generated >= 0 ? 0.0f : -std::clamp(objects_back_, -1.0f, 1.0f)) : warp_ahead_;
    const bool own_motion = mask && share_mask && stretched && (objects_between_ ? own_frames != 0.0f : own_frames > 0) && shown(kPOwnMove).texture &&
                            shown(kPOwnMove).width == dw && shown(kPOwnMove).height == dh;
    if (own_motion) { c.flags |= 65536u; wc[19] = own_frames; }
    c.threshold = float((tether_ ? 0 : rim_mode_) | (behind_own_share_ ? 4 : 0) | (orbit_kind_ && share_orbit && !tether_ ? 8 : 0) | (dither_holes_ ? 8192 : 0));  // (see ow_dev; the continuous warp holds no carried rim - see ow_tether)
    if (!outlines_held_) c.flags |= 131072u;
    // (the game's own vectors only: on XPAR's own estimate, which keeps no steady share across a character, carried pixels not held
    // scattered - RE2's Claire and AC6's mech in pieces, doubled edges, her outline adrift, 2026-10-30. Held, both stay whole)
    if (carried_free_ && game_vectors) c.flags |= 262144u;
    if (carried_edge_) c.flags |= 524288u;
    if (infill_mirror_) c.flags |= 1048576u;
    // (memory first for uncovered areas - only with the game's own motion vectors: with motion estimated from the picture
    // the remembered scenery lands off, RE2: false edges +3-6%; with them Cyberpunk -7.5%, the synthetic strafe -4.8%)
    if (infill_memory_ && (game_vectors || (infill_est_ && flow_ui_masked))) c.flags |= 2097152u;  // (dev infill_est_: with the estimate too)
    if (infill_memory_ && !game_vectors && flow_ui_masked) c.flags |= 268435456u;  // (landing on the HUD: see ow_finish)
    if (edge_dither_) c.flags |= 16777216u;
    if (!edge_dither_band_) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 64u);  // (see ow_dither_warped)
    if (ring_old_) c.flags |= 67108864u;
    if (fill_inside_old_) c.flags |= 134217728u;
    if (claim_rule_old_) c.flags |= 33554432u;  // (development: see set_claim_rule_old)  // (dithered screen edges - see ow_dither_warped)
    if (infill_wide_) c.flags |= 4194304u;
    const UINT t = kWSrv(kWWarp);
    // Frame generation: one of the game's generated images, with its own depth (prepare_generated).
    const bool gen = generated >= 0 && generated < src.generated && shown(static_cast<PrivateId>(kPGen0 + generated)).width == ow &&
                     shown(static_cast<PrivateId>(kPGenZ0 + generated)).width == dw;
    // (the weapon and hand held where a generated image has them in the continuous warp's field - see tether_target)
    if (gen) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 524288u);
    // (the scenery under a colour layer, taken out of the frame - see cs_layer_unblend: moved as a HUD-less picture is, the
    // layer laid over it again; held pixels the frame as it is)
    const bool derived = !split && !gen && src.scene_derived && shown(kPHudless).texture && shown(kPHudless).width == ow &&
                         shown(kPUi).texture && shown(kPUi).width == ow;
    const bool linear_over = (blend_linear || layer_linear) && color_space_ != 1;
    if (derived) c.flags |= 1u | 1073741824u | (linear_over ? 536870912u : 0u) | (linear_over && layer_linear ? 2147483648u : 0u);
    set_x_srv(t + 0, gen ? static_cast<PrivateId>(kPGen0 + generated) : split || derived ? kPHudless : kPBackbuffer, true);
    const PrivateId colour_id = split || derived ? kPHudless : kPBackbuffer;
    if (!gen) warp_colour_ = colour_id;  // (the picture the frame before is kept of - see keep_previous_frame)
    // (the add-on's HUD layer, its coverage alone - one channel - while it gives the HUD: its faint parts moved, see ow_faint)
    const bool cover = !split && !derived && mask && !gen && (game_vectors || (flow_ui_masked && layer_faint_est_ != 0) || layer_faint_est_ == 2) && src.has_ui && !src.has_hudless && layer_trust != 2 && !layer_full && shown(kPUi).texture &&
                       shown(kPUi).format == DXGI_FORMAT_R8_UNORM && shown(kPUi).width == ow && shown(kPUi).height == oh;
    if (cover) c.flags |= 8388608u;
    set_x_srv(t + 1, split || cover || derived ? kPUi : kPBackbuffer, true);  // (only read with a UI layer)
    set_x_srv(t + 2, mask ? mask_id : kPDepth, true);
    set_x_srv(t + 14, mask && share_mask ? kPShare : kPDepth, true);
    set_x_srv(t + 15, own_motion ? kPOwnMove : kPDepth, true);
    set_x_srv(t + 3, gen ? static_cast<PrivateId>(kPGenZ0 + generated) : kPDepth, true);
    if (remembered) set_x_srv(t + 4, static_cast<PrivateId>(kPMem0 + shown_.mem));
    else set_x_srv(t + 4, kPDepth, true);
    set_x_srv(t + 5, fill ? kPFill : kPBackbuffer, true);
    {
        for (UINT i = 6; i < 14; ++i) set_x_srv(t + i, kPDepth, true);
        // (t10: the HUD layer's tiles, when the layer is laid over - see ow_ui_at)
        if (!ui_tiles_off_ && (c.flags & 1u) && shown(kPUiTiles).texture && shown(kPUiTiles).width == (ow + 7) / 8 && shown(kPUiTiles).height == (oh + 7) / 8 &&
            shown(kPUi).texture && shown(kPUi).width == ow) {
            set_x_srv(t + 10, kPUiTiles, true);
            c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 16u);
        }
    }
    // (set_claims_beside_held, development: beside a held character or weapon its neighbours claim as any - only the HUD
    // keeps them from it, see ow_beside_held)
    if (claims_beside_held_) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 128u);
    // (set_beside_moved, development: see cs_warp_claim)
    if (beside_moved_ == 1 || beside_moved_ >= 3) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 512u);
    if (beside_moved_ == 2) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 1024u);
    if (beside_moved_ >= 3) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 2048u);  // (see ow_in_held_pixel)
    if (beside_moved_ == 4) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 4096u);  // (see ow_mem_fill's far_n)
    // Two shares (follow_share with the input's turn): the input's part of the turn on its own (wmat - free without moving
    // objects), each part by its share (ow_lands).
    if (input_to_target && stretched) { std::memcpy(wc, input_to_target, sizeof(float) * 16); c.flags |= 8192u; }
    // Sight reticles (option): the layer on the glass of the shown frame (not with the game's generated images: it
    // belongs to the frame itself).
    // (the history texture written last by the shown frame: the next intake writes the other one, and the one after
    // waits for the warps that read this, as for every shown texture - release_wait_)
    const PrivateId ret = split_ ? shown_.ret : ret_latest_;
    const bool layer = mask && !gen && (split_ ? shown_.layer : layer_built_) && private_[ret].texture &&
                       private_[ret].width == ow && private_[ret].height == oh;
    if (layer) { c.flags |= 2048u; set_x_srv(t + 11, ret); }
    // Forward splat (warp_splat_): the claims first, from the same depth, mask and camera (not for a pure turn: nothing
    // to sort out without depth).
    set_x_srv(t + 12, kPDepth, true);
    // (the memory's depth, t13: what it keeps is the scenery behind - see ow_from_memory_behind)
    if (remembered) set_x_srv(t + 13, static_cast<PrivateId>(kPMemZ0 + shown_.mem));
    else set_x_srv(t + 13, kPDepth, true);
    // (the memory's front layer - set_mem_two, ow_dev 16384 - see ow_mem_front)
    const bool front_layer = remembered && (mem_two_ || mem_last_frame_) && mem_front_valid && private_[kPMemF0 + shown_.mem].texture &&
                             private_[kPMemF0 + shown_.mem].width == private_[kPMem0 + shown_.mem].width;
    if (front_layer) {
        set_x_srv(t + 16, static_cast<PrivateId>(kPMemF0 + shown_.mem));
        set_x_srv(t + 17, static_cast<PrivateId>(kPMemFZ0 + shown_.mem));
        c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 16384u | (mem_last_frame_ ? 32768u : 0u));
    } else {
        set_x_srv(t + 16, kPDepth, true);
        set_x_srv(t + 17, kPDepth, true);
    }
    // (set_held_between: the weapon where it was at the displayed position's moment - ow_dev 256, alpha game frames back, t18)
    ++held_stats_.warps;
    if (!held_between_) ++held_stats_.off;
    else if (!shown(kPGunMove).texture) ++held_stats_.no_texture;
    else if (!mask) ++held_stats_.no_mask;
    else if (held_back_ <= 0.0f) ++held_stats_.at_zero;
    // (not with the two frames blended while what moves on its own is shifted: the weapon is one of those there - twice otherwise)
    if (held_between_ && held_back_ != 0.0f && shown(kPGunMove).texture && mask && !(objects_blend_ && own_motion && !std::getenv("FW_GUN_APART"))) {
        ++held_stats_.shifted; held_stats_.back += held_back_;
        set_x_srv(t + 18, kPGunMove, true);
        c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 256u | (motion_ref_ ? 65536u : 0u));
        c.alpha = std::clamp(held_back_, -1.0f, 1.0f);  // (negative: ahead - seq_replay FW_GUN_BACK, whose truth lies ahead)
    } else {
        set_x_srv(t + 18, kPDepth, true);
    }
    // (claims_reuse_, development: the claims made for an earlier refresh of the same frame - nothing taken in since, same
    // shown set - are used again, this refresh's NDC mapped onto theirs by the turn between the two cameras: see
    // ow_claims_uv. Points at infinity: clip = (x, y, d_inf, 1) M - a 3x3 map from the source's NDC per camera)
    // Continuous warp (set_tether, development key ContinuousWarp - see ow_tether): the field every landing is read from, made
    // for this refresh's camera before the claims: each rendered pixel's displacement, then coarse to fine no two neighbours
    // pulling apart by more than kTetherL px a px. The tables take the warp's own views (the shares, the mask, depth, own motion).
    set_x_srv(t + 19, kPDepth, true);
    PrivateId tether_field = kPCount;
    // (blocks of B x B rendered pixels, about 480 x 270 of them whatever the game renders at - the same share of the screen
    // each, so the same result at every resolution: 1 at 360p and below - every rendered pixel its own - 2 at 540p, 3 at 720p,
    // 4 at 1080p, 5 at 1440p, 8 at 4K. Synthetic scenes - a 960x540 render - turn / orbit error: 960x540 blocks 0.01185 /
    // 0.01049, 480x270 0.01189 / 0.01047, 240x135 0.01196 / 0.01051; each step to finer blocks costs ~4x. At every 2x2 of a 4K
    // render, AC6, it cost ~0.9 ms a refresh)
    const UINT tb0 = tether_block_ > 0 ? UINT(tether_block_)
                                       : std::max(1u, UINT(std::lround(std::max(float(c.rect[2]) / 480.0f, float(c.rect[3]) / 270.0f))));
    // (set_tether_by_speed: the blocks by how fast the picture moves - the camera's move of the screen's centre at the far plane
    // since the shown frame, as a share of the output's height (the synthetic benchmark's speed bands, turn_px, at 1080p). Twice
    // the side while still or slow - up to 10 px of 1080 - down to the size above by 40 px, in between in steps of a rendered
    // pixel. Measured, base2 vs 240x135 blocks, synthetic 60 fps: still -6% error, slow -5%, medium +7%, fast +27% (30 fps: -2,
    // -2, +9, +71) - coarse blocks are the better solve while the view is slow, the finer one once it moves fast; the solve on
    // them is 55-65% cheaper (EDF6 seq_1). The textures stay at the finest size: a coarser refresh uses a corner of them)
    UINT tb = tb0;
    if (tether_by_speed_ && tether_block_ <= 0) {
        const float* sm = source_to_target;
        const float fz = depth_inverted ? 0.0f : 1.0f;  // (the far plane: the camera's turn, no strafe's parallax)
        const float x = sm[8] * fz + sm[12], y = sm[9] * fz + sm[13], w = sm[11] * fz + sm[15];
        const float v = std::fabs(w) > 1e-6f ? std::hypot(x / w * 0.5f * float(ow), y / w * 0.5f * float(oh)) / float(oh) * 1080.0f : 0.0f;
        // (decided once per shown frame, from how far the view had moved by the last refresh of the frame before - the same
        // blocks for all of a frame's refreshes: chosen at each, the size changed between them as the move since the frame
        // grew, and the solve's answer with it - the weapon's outline flickered, synthetic medium speeds +8-10%)
        if (!in_paths_ && shown_serial_ != speed_serial_) {
            speed_serial_ = shown_serial_;
            speed_frame_v_ = speed_last_v_;
        }
        if (!in_paths_) speed_last_v_ = v;
        const float k = 2.0f - std::clamp((speed_frame_v_ - 10.0f) / 30.0f, 0.0f, 1.0f);
        tb = std::max(tb0, UINT(std::lround(float(tb0) * k)));
    }
    c.groups_x = tb;
    const UINT hw = (c.rect[2] + tb - 1) / tb, hh = (c.rect[3] + tb - 1) / tb;
    const UINT aw = (c.rect[2] + tb0 - 1) / tb0, ah = (c.rect[3] + tb0 - 1) / tb0;  // (allocated: the finest)
    PrivateId tether_solved = kPCount;
    if (tether_ && !no_depth && ensure_private(kPTetherA, aw, ah, DXGI_FORMAT_R32G32B32A32_FLOAT) &&
        ensure_private(kPTetherB, aw, ah, DXGI_FORMAT_R32G32B32A32_FLOAT) && ensure_private(kPTetherT, aw, ah, DXGI_FORMAT_R32G32_FLOAT) &&
        ensure_private(kPTetherF, c.rect[2], c.rect[3], DXGI_FORMAT_R32G32_FLOAT) && ensure_private(kPTetherP, aw, ah, DXGI_FORMAT_R32G32_UINT) &&
        ensure_private(kPTetherRA, aw, ah, DXGI_FORMAT_R32G32_UINT) && ensure_private(kPTetherRB, aw, ah, DXGI_FORMAT_R32G32_UINT)) {
        c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 131072u);
        // (a block stands for a surface, not a lone point - see cs_tether_pick; FW_RULE_A_OFF, development: off)
        static const bool rule_a_off = std::getenv("FW_RULE_A_OFF") != nullptr;
        if (!rule_a_off) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 8388608u);
        const auto bound = warp_srv_;
        for (const UINT table : {UINT(kWTetherInit), UINT(kWTetherAB), UINT(kWTetherBA), UINT(kWTetherFinal)})
            for (UINT i = 0; i < 19; ++i) set_x_srv(kWSrv(table) + i, bound[i].first, bound[i].second);
        set_x_srv(kWSrv(kWTetherAB) + 19, kPTetherA);
        set_x_srv(kWSrv(kWTetherBA) + 19, kPTetherB);
        set_x_uav(kWUav(kWTetherInit) + 0, kPTetherA); set_x_uav(kWUav(kWTetherInit) + 1, kPTetherT);
        set_x_uav(kWUav(kWTetherAB) + 0, kPTetherB); set_x_uav(kWUav(kWTetherAB) + 1, kPTetherB);
        set_x_uav(kWUav(kWTetherBA) + 0, kPTetherA); set_x_uav(kWUav(kWTetherBA) + 1, kPTetherA);
        const UINT gx = (hw + 7) / 8, gy = (hh + 7) / 8;
        // (the blocks' nearest pixels, from the depth the warp reads - t3 - once per shown frame: the same key as the claim rules')
        // (beside_kept_ / split_ as for those: without split queues the intake may rewrite the depth between two warps of one serial)
        const std::array<std::uint64_t, 5> pick_key = {shown_serial_, reinterpret_cast<std::uint64_t>(private_[kPTetherP].texture.Get()),
                                                       std::uint64_t(c.rect[0]) | std::uint64_t(c.rect[1]) << 32, std::uint64_t(c.rect[2]) | std::uint64_t(c.rect[3]) << 32,
                                                       std::uint64_t(tb) | std::uint64_t(c.flags & 16u) << 32 | std::uint64_t(gen ? generated + 1 : 0) << 40};
        if (!(tether_pick_valid_ && (split_ || beside_kept_) && pick_key == tether_pick_key_)) {
            for (UINT i = 0; i < 19; ++i) set_x_srv(kWSrv(kWTetherPick) + i, bound[i].first, bound[i].second);
            set_x_uav(kWUav(kWTetherPick) + 0, kPTetherP); set_x_uav(kWUav(kWTetherPick) + 1, kPTetherP);
            transition(private_[kPTetherP], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // (64 threads a group, a thread per 4 x 4 piece of a block - see cs_tether_pick; rows of 1024 groups)
            const UINT pick_side = progressive_exact_ ? 4 : tb, pick_ns = (tb + pick_side - 1) / pick_side, pick_per = std::max(1u, 64 / (pick_ns * pick_ns)),
                       pick_groups = (hw * hh + pick_per - 1) / pick_per;
            XConstants pc = c;
            pc.alpha = progressive_exact_ ? 1.0f : 0.0f;  // (see cs_tether_pick)
            w_dispatch(cs_tether_pick_.Get(), &pc, wc, kWTetherPick, std::min(pick_groups, 1024u), (pick_groups + 1023) / 1024);
            // (how far each block's surface runs on, from the picks - see cs_tether_reach0: 1, then doubled six times, ending in A)
            transition(private_[kPTetherP], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            for (const UINT table : {UINT(kWTetherReach0), UINT(kWTetherReachAB), UINT(kWTetherReachBA)})
                for (UINT i = 0; i < 19; ++i) set_x_srv(kWSrv(table) + i, bound[i].first, bound[i].second);
            set_x_srv(kWSrv(kWTetherReach0) + 20, kPTetherP);
            set_x_uav(kWUav(kWTetherReach0) + 0, kPTetherRA); set_x_uav(kWUav(kWTetherReach0) + 1, kPTetherRA);
            set_x_srv(kWSrv(kWTetherReachAB) + 21, kPTetherRA);
            set_x_uav(kWUav(kWTetherReachAB) + 0, kPTetherRB); set_x_uav(kWUav(kWTetherReachAB) + 1, kPTetherRB);
            set_x_srv(kWSrv(kWTetherReachBA) + 21, kPTetherRB);
            set_x_uav(kWUav(kWTetherReachBA) + 0, kPTetherRA); set_x_uav(kWUav(kWTetherReachBA) + 1, kPTetherRA);
            transition(private_[kPTetherRA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_tether_reach0_.Get(), &c, wc, kWTetherReach0, gx, gy);
            XConstants rc = c;
            bool r_in_a = true;
            for (int L = 1; L <= 32; L *= 2) {
                rc.alpha = float(L);
                transition(private_[r_in_a ? kPTetherRA : kPTetherRB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                transition(private_[r_in_a ? kPTetherRB : kPTetherRA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                w_dispatch(cs_tether_reach_.Get(), &rc, wc, r_in_a ? kWTetherReachAB : kWTetherReachBA, gx, gy);
                r_in_a = !r_in_a;
            }
            tether_pick_key_ = pick_key;
            tether_pick_valid_ = true;
        }
        transition(private_[kPTetherP], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[kPTetherRA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        set_x_srv(kWSrv(kWTetherAB) + 21, kPTetherRA);
        set_x_srv(kWSrv(kWTetherBA) + 21, kPTetherRA);
        set_x_srv(kWSrv(kWTetherInit) + 20, kPTetherP);
        transition(private_[kPTetherA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(private_[kPTetherT], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_tether_init_.Get(), &c, wc, kWTetherInit, gx, gy);
        // (the displacements asked for, t20: the last pass writes each block's correction against them - see cs_tether_step)
        transition(private_[kPTetherT], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        set_x_srv(kWSrv(kWTetherAB) + 20, kPTetherT);
        set_x_srv(kWSrv(kWTetherBA) + 20, kPTetherT);
        XConstants tc = c;
        bool in_a = true;
        int passes = 0;
        // (the default passes - one a step, four at step 1: steps 2 and 1 in one dispatch, cs_tether_fine - the same result)
        const bool fused = tether_iters_ == 1 && tether_iters_fine_ == 4 && tether_fine_ == 1;
        const int last_step = fused ? 4 : 1;
        // (passes at a step: the fine count at 1 (and 2 unfused), the coarse count above - or the dev schedule's, set_tether_schedule)
        const auto iters_at = [&](int step) {
            int l = 0;
            while ((1 << (l + 1)) <= step) ++l;
            return step <= tether_fine_ ? tether_iters_fine_ : tether_sched_[std::min(l, 6)] >= 0 ? tether_sched_[std::min(l, 6)] : tether_iters_;
        };
        // (set_tether_adaptive, a variant: the steps per area - each 8 x 8 blocks' largest tear, then the step it needs within
        // reach, t22 of the passes - see cs_tether_need. The default passes only: five coarse, then the fused fine end)
        const UINT tw = (hw + 7) / 8, th = (hh + 7) / 8;
        const bool spans = (tether_adapt_ || tether_skip_) && fused && ensure_private(kPTetherN, (aw + 7) / 8, (ah + 7) / 8, DXGI_FORMAT_R32_FLOAT) &&
                           ensure_private(kPTetherS, (aw + 7) / 8, (ah + 7) / 8, DXGI_FORMAT_R32_FLOAT);
        const bool adapt = tether_adapt_ && spans;
        // (set_tether_skip: blocks with no tear within reach left as they are by every pass - +16384 on the passes' alpha)
        const float quiet = tether_skip_ && spans ? 16384.0f : 0.0f;
        if (spans) {
            for (const UINT table : {UINT(kWTetherNeed), UINT(kWTetherSpan)})
                for (UINT i = 0; i < 19; ++i) set_x_srv(kWSrv(table) + i, bound[i].first, bound[i].second);
            set_x_srv(kWSrv(kWTetherNeed) + 19, kPTetherA);
            set_x_srv(kWSrv(kWTetherNeed) + 20, kPTetherT);
            set_x_uav(kWUav(kWTetherNeed) + 0, kPTetherN); set_x_uav(kWUav(kWTetherNeed) + 1, kPTetherN);
            transition(private_[kPTetherA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[kPTetherN], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_tether_need_.Get(), &c, wc, kWTetherNeed, gx, gy);
            transition(private_[kPTetherN], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            set_x_srv(kWSrv(kWTetherSpan) + 22, kPTetherN);
            set_x_uav(kWUav(kWTetherSpan) + 0, kPTetherS); set_x_uav(kWUav(kWTetherSpan) + 1, kPTetherS);
            transition(private_[kPTetherS], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_tether_span_.Get(), &c, wc, kWTetherSpan, tw, th);
            transition(private_[kPTetherS], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            set_x_srv(kWSrv(kWTetherAB) + 22, kPTetherS);
            set_x_srv(kWSrv(kWTetherBA) + 22, kPTetherS);
            // (the far steps of the shipped passes where a tear needs them, the near ones of the 8 x 2, 4 x 3 schedule elsewhere)
            static const int kFar[5] = {64, 32, 16, 8, 4}, kNear[5] = {8, 8, 4, 4, 4};
            for (int i = 0; i < 5 && adapt; ++i) {
                tc.alpha = float(kFar[i] + 128 * kNear[i]) + quiet + (quiet > 0.0f && i > 0 ? 32768.0f : 0.0f);
                transition(private_[in_a ? kPTetherA : kPTetherB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                transition(private_[in_a ? kPTetherB : kPTetherA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                w_dispatch(cs_tether_step_.Get(), &tc, wc, in_a ? kWTetherAB : kWTetherBA, gx, gy);
                in_a = !in_a;
            }
        }
        if (!adapt)
            for (int step = tether_first_; step >= last_step; step /= 2) passes += iters_at(step);
        const int passes_all = adapt ? 5 : passes;
        if (!adapt)
        for (int step = tether_first_; step >= last_step; step /= 2)
            for (int it = 0; it < iters_at(step); ++it) {
                tc.alpha = --passes == 0 && !fused ? -float(step) : float(step) + quiet + (quiet > 0.0f && passes + 1 < passes_all ? 32768.0f : 0.0f);  // (fused: cs_tether_fine is the last)
                transition(private_[in_a ? kPTetherA : kPTetherB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                transition(private_[in_a ? kPTetherB : kPTetherA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                w_dispatch(cs_tether_step_.Get(), &tc, wc, in_a ? kWTetherAB : kWTetherBA, gx, gy);
                in_a = !in_a;
            }
        if (fused) {
            transition(private_[in_a ? kPTetherA : kPTetherB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[in_a ? kPTetherB : kPTetherA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            tc.alpha = 2.0f + quiet;
            w_dispatch(cs_tether_fine_.Get(), &tc, wc, in_a ? kWTetherAB : kWTetherBA, (hw + 15) / 16, (hh + 15) / 16);
            in_a = !in_a;
        } else if (passes_all == 0) {  // (development, FW_TETHER_IT with no passes at all: one at step 1, for the corrections the claims read)
            tc.alpha = -1.0f;
            transition(private_[in_a ? kPTetherA : kPTetherB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[in_a ? kPTetherB : kPTetherA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_tether_step_.Get(), &tc, wc, in_a ? kWTetherAB : kWTetherBA, gx, gy);
            in_a = !in_a;
        }
        const PrivateId solved = in_a ? kPTetherA : kPTetherB;
        transition(private_[solved], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[kPTetherT], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        tether_solved = solved;
        // (each rendered pixel's place in the field: worked out by the claims - see cs_warp_claim - or, with no claims made,
        // by a pass of its own)
        if (!warp_splat_) {
            set_x_srv(kWSrv(kWTetherFinal) + 19, solved);
            set_x_srv(kWSrv(kWTetherFinal) + 20, kPTetherT);
            set_x_uav(kWUav(kWTetherFinal) + 0, kPTetherF); set_x_uav(kWUav(kWTetherFinal) + 1, kPTetherF);
            transition(private_[kPTetherF], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_tether_final_.Get(), &c, wc, kWTetherFinal, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
            transition(private_[kPTetherF], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        tether_field = kPTetherF;
        set_x_srv(t + 19, tether_field);
        // (set_tether_dither: the span tiles for the warp's test - see ow_tether_quiet; only where the passes skipped the untorn)
        tether_span_bits_ = tether_dither_ && quiet > 0.0f && tb <= 31u ? 8192u | (tb << 14) : 0u;
        if (tether_span_bits_) set_x_srv(t + 20, kPTetherS);
        wc[29] = (whole_pixels_ ? 4.0f : 0.0f) + 8.0f * float(tether_code());
        stamp(kPassWarpClaim);
    }
    // The two frames blended (set_objects_between 2 - see ow_two_frames): the frame before, where it is whole and the one right
    // before the shown one, of the same sizes. With split queues the set the intake writes next, read in place - until the
    // intake begins (back_valid_), and the intake waits for this warp (warp_read_back_, see signal); otherwise the copies made as
    // the shown frame was taken in. Without it this refresh is drawn from the shown frame alone - nothing stretched.
    if (static const bool why = std::getenv("FW_TWO_WHY") != nullptr; why && !in_paths_)  // (development: why the two frames are not blended)
        std::printf("two-frame blend: blend %d own_motion %d (mask %d share_mask %d stretched %d own_frames %.2f ownmove %d) field %d gen %d toprev %d | back_valid %d f.to_prev %d b.to_prev %d p.to_prev %d\n",
                    int(objects_blend_), int(own_motion), int(mask), int(share_mask), int(stretched), own_frames, int(shown(kPOwnMove).texture != nullptr),
                    int(tether_field != kPCount), int(gen), int(shown(kPToPrev).texture != nullptr), int(back_valid_), int(info_f_.to_prev == info_f_.serial),
                    int(info_b_.to_prev == info_b_.serial), int(info_p_.to_prev == info_p_.serial));
    for (UINT i = 21; i < 24; ++i) set_x_srv(t + i, kPDepth, true);
    if (objects_blend_ && own_motion && tether_field != kPCount && !gen && shown(kPToPrev).texture && shown(kPToPrev).width == dw &&
        shown(kPToPrev).height == dh) {
        const Private& cur = shown(colour_id);
        auto same = [](const Private& a, const Private& b) { return a.texture && b.texture && a.width == b.width && a.height == b.height && a.format == b.format; };
        const auto ready = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        bool two = false;
        if (split_ && three_sets_) {
            two = back_valid_ && info_f_.to_prev == info_f_.serial && info_b_.to_prev == info_b_.serial && same(back_[colour_id], cur) &&
                  same(back_[kPToPrev], front_[kPToPrev]) && back_[colour_id].state == ready && back_[kPToPrev].state == ready;
            if (two) { set_x_srv_back(t + 21, colour_id); set_x_srv(t + 22, kPToPrev, true); set_x_srv_back(t + 23, kPToPrev); }
        } else if (split_) {
            two = back_valid_ && info_f_.to_prev == info_f_.serial && info_p_.to_prev == info_p_.serial && same(private_[colour_id], cur) &&
                  same(private_[kPToPrev], front_[kPToPrev]) && private_[colour_id].state == ready && private_[kPToPrev].state == ready;
            if (two) {
                set_x_srv(t + 21, colour_id); set_x_srv(t + 22, kPToPrev, true); set_x_srv(t + 23, kPToPrev);
                warp_read_back_ = true;
            }
        } else {
            two = info_p_.consecutive && info_prev_.serial != 0 && info_prev_.serial + 1 == info_p_.serial && info_p_.to_prev == info_p_.serial &&
                  info_prev_.to_prev == info_prev_.serial && prev_colour_ == colour_id && same(private_[kPPrevCol], cur) &&
                  same(private_[kPPrevTo], private_[kPToPrev]);
            if (two) { set_x_srv(t + 21, kPPrevCol); set_x_srv(t + 22, kPToPrev, true); set_x_srv(t + 23, kPPrevTo); }
        }
        static const bool two_debug = std::getenv("FW_TWO_DEBUG") != nullptr;
        static const bool strip_old = std::getenv("FW_STRIP_OLD") != nullptr;  // (development: see ow_two_frames)
        if (two) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 1048576u | (two_debug ? 2097152u : 0u) | (strip_old ? 4194304u : 0u));
        if (static const bool why = std::getenv("FW_TWO_WHY") != nullptr; why && !in_paths_) std::printf("two-frame blend: %s\n", two ? "BLENDED" : "not blended");
    }
    const bool reuse_claims = !tether_ && claims_reuse_ && warp_splat_ && !no_depth && claims_valid_ && claims_serial_ == shown_serial_ &&
                              private_[kPWarpClaims].texture && private_[kPWarpClaims].width == dw && private_[kPWarpClaims].height == dh;
    if (reuse_claims) {
        const float dinf = (c.flags & 16u) ? 0.0f : 1.0f;
        auto plane = [&](const float* M, double A[9]) {
            A[0] = M[0]; A[1] = M[1]; A[2] = M[3];
            A[3] = M[4]; A[4] = M[5]; A[5] = M[7];
            A[6] = dinf * M[8] + M[12]; A[7] = dinf * M[9] + M[13]; A[8] = dinf * M[11] + M[15];
        };
        double an[9], ac[9];
        plane(source_to_target, an); plane(claims_matrix_, ac);
        const double det = an[0] * (an[4] * an[8] - an[5] * an[7]) - an[1] * (an[3] * an[8] - an[5] * an[6]) + an[2] * (an[3] * an[7] - an[4] * an[6]);
        if (std::fabs(det) > 1e-12) {
            const double inv[9] = {(an[4] * an[8] - an[5] * an[7]) / det, (an[2] * an[7] - an[1] * an[8]) / det, (an[1] * an[5] - an[2] * an[4]) / det,
                                   (an[5] * an[6] - an[3] * an[8]) / det, (an[0] * an[8] - an[2] * an[6]) / det, (an[2] * an[3] - an[0] * an[5]) / det,
                                   (an[3] * an[7] - an[4] * an[6]) / det, (an[1] * an[6] - an[0] * an[7]) / det, (an[0] * an[4] - an[1] * an[3]) / det};
            double h[9] = {};
            for (int r = 0; r < 3; ++r)
                for (int k = 0; k < 3; ++k) h[r * 3 + k] = inv[r * 3 + 0] * ac[0 * 3 + k] + inv[r * 3 + 1] * ac[1 * 3 + k] + inv[r * 3 + 2] * ac[2 * 3 + k];
            for (int i = 0; i < 9; ++i) wc[20 + i] = float(h[i]);
            wc[29] = (claims_turn_only_ ? 1.0f : 2.0f) + (whole_pixels_ ? 4.0f : 0.0f) + 8.0f * float(tether_code());
            set_x_srv(t + 12, kPWarpClaims);
            c.flags |= 4096u;
            stamp(kPassWarpClaim);
        }
    }
    if (!(c.flags & 4096u) && warp_splat_ && !no_depth && ensure_private(kPWarpClaims, dw, dh, DXGI_FORMAT_R32_UINT) &&
        ensure_private(kPWarpBeside, dw, dh, DXGI_FORMAT_R8_UINT)) {
        std::memcpy(claims_matrix_, source_to_target, sizeof(claims_matrix_));
        claims_serial_ = shown_serial_;
        claims_valid_ = true;
        const UINT ct = kWSrv(kWClaim), bt = kWSrv(kWBeside);
        for (const UINT table : {ct, bt}) {
            for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(table + i, kPDepth, true);
            set_x_srv(table + 2, mask ? mask_id : kPDepth, true);
            set_x_srv(table + 14, mask && share_mask ? kPShare : kPDepth, true);
            set_x_srv(table + 15, own_motion ? kPOwnMove : kPDepth, true);
            set_x_srv(table + 3, gen ? static_cast<PrivateId>(kPGenZ0 + generated) : kPDepth, true);
            if (c.threshold >= 0 && (static_cast<std::uint32_t>(c.threshold + 0.5f) & 256u)) set_x_srv(table + 18, kPGunMove, true);
        }
        if (tether_solved != kPCount) { set_x_srv(ct + 19, tether_solved); set_x_srv(ct + 20, kPTetherT); }
        // The claim rules of the shown frame's rendered pixels (cs_warp_beside): from the same textures, once per shown frame
        // with split queues - the intake writes the other set until the next swap (shown_serial_) - for every warp otherwise
        // (the intake may still rewrite the mask or the share between two warps of one serial). The same result either way.
        std::uint32_t threshold_bits;
        std::memcpy(&threshold_bits, &c.threshold, 4);
        // (and the texture itself: one made again - released meanwhile - holds nothing yet)
        const std::array<std::uint64_t, 7> key = {shown_serial_, reinterpret_cast<std::uint64_t>(private_[kPWarpBeside].texture.Get()), c.flags, std::uint64_t(c.rect[0]) | std::uint64_t(c.rect[1]) << 32,
                                                  std::uint64_t(c.rect[2]) | std::uint64_t(c.rect[3]) << 32, std::uint64_t(ow) | std::uint64_t(oh) << 32,
                                                  std::uint64_t(threshold_bits) | std::uint64_t(gen ? generated + 1 : 0) << 32 |
                                                      std::uint64_t((mask ? 1 : 0) | (share_mask ? 2 : 0) | (mask_id == kPMask ? 4 : 0)) << 40};
        if (!(beside_valid_ && (split_ || beside_kept_) && key == beside_key_) && ensure_private(kPWarpHeld, dw, dh, DXGI_FORMAT_R8_UINT)) {
            for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWHeld) + i, kPDepth, true);
            set_x_srv(kWSrv(kWHeld) + 2, mask ? mask_id : kPDepth, true);
            set_x_srv(kWSrv(kWHeld) + 14, mask && share_mask ? kPShare : kPDepth, true);
            set_x_uav(kWUav(kWHeld) + 0, kPWarpHeld); set_x_uav(kWUav(kWHeld) + 1, kPWarpHeld);
            transition(private_[kPWarpHeld], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_warp_held_.Get(), &c, wc, kWHeld, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
            transition(private_[kPWarpHeld], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            set_x_srv(bt + 12, kPWarpHeld);
            set_x_uav(kWUav(kWBeside) + 0, kPWarpBeside); set_x_uav(kWUav(kWBeside) + 1, kPWarpBeside);
            transition(private_[kPWarpBeside], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            w_dispatch(cs_warp_beside_.Get(), &c, wc, kWBeside, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
            transition(private_[kPWarpBeside], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            beside_key_ = key;
            beside_valid_ = true;
        }
        set_x_srv(ct + 12, kPWarpBeside);
        set_x_uav(kWUav(kWClaim) + 0, kPWarpClaims); set_x_uav(kWUav(kWClaim) + 1, tether_solved != kPCount ? kPTetherF : kPWarpClaims);
        transition(private_[kPWarpClaims], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (tether_solved != kPCount) transition(private_[kPTetherF], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_warp_claims_clear_.Get(), &c, wc, kWClaim, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
        D3D12_RESOURCE_BARRIER cleared{}; cleared.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; cleared.UAV.pResource = private_[kPWarpClaims].texture.Get();
        list_->ResourceBarrier(1, &cleared);
        w_dispatch(cs_warp_claim_.Get(), &c, wc, kWClaim, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
        transition(private_[kPWarpClaims], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (tether_solved != kPCount) transition(private_[kPTetherF], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        set_x_srv(t + 12, kPWarpClaims);
        c.flags |= 4096u;
        stamp(kPassWarpClaim);
    }
    if (warp_stop_ <= 1) return true;
    // (set_lowres_between, development: a refresh of the same shown frame as the last warp - between two game frames -
    // warped at the game's resolution, one pixel of each 2x2 block, then scaled up - see ow_low)
    const bool low = lowres_between_ && last_warp_serial_ == shown_serial_ && (c.flags & 4096) && warp_blocks_ && !in_paths_ &&
                     ensure_private(kPLowScene, (ow + 1) / 2, (oh + 1) / 2, DXGI_FORMAT_R16G16B16A16_FLOAT);
    last_warp_serial_ = shown_serial_;
    if (low) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 32u);
    const PrivateId target = low ? kPLowScene : kPOutput;
    set_x_uav(kWUav(kWWarp) + 0, target); set_x_uav(kWUav(kWWarp) + 1, target);
    transition(private_[target], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // (forward splat: the plain pixels first, the rest packed for the full warp - see cs_own_warp_lean; the splat off, the
    // continuous warp's search the same way - see cs_own_warp_seek. With a sight-reticle layer or the warp paths the full warp)
    // (a sight-reticle layer too - see ow_seek; FW_SEEK_LAYER_OFF, development: with a layer the full warp, as before)
    static const bool seek_layer_off = std::getenv("FW_SEEK_LAYER_OFF") != nullptr;
    // (development: FW_SEEK_TOL=<px> the search's stopping miss, FW_SEEK_STEPS=<n> its most steps - see ow_seek_search)
    static const float seek_tol = std::getenv("FW_SEEK_TOL") ? float(std::atof(std::getenv("FW_SEEK_TOL"))) : 0.0f;
    static const float seek_steps = std::getenv("FW_SEEK_STEPS") ? float(std::atoi(std::getenv("FW_SEEK_STEPS"))) : 0.0f;
    c.mv_scale[0] = seek_tol; c.mv_scale[1] = seek_steps;
    const bool seek = !(c.flags & 4096) && tether_field != kPCount && !warp_paths_ && !(layer && (seek_layer_off || !seek_layer_));
    if (seek && seek_rim_) c.flags |= 256u;  // (set_seek_rim - see ow_seek_rim)
    // (the search's steps without the depth - see ow_seek_search: w = x m3 + y m7 + d m11 + m15 is linear, so over the box the
    // search may wander in - uv in [-1, 2]: x, y in [-3, 3] - and any depth in [0, 1] its least value is at a corner. Clearly
    // positive there - a thousandth of the terms' sizes, far above the shader's rounding: nothing in the box is behind the shown
    // camera. FW_SEEK_DEPTH, development: never - the depth read at every step, as before)
    static const bool seek_depth_env = std::getenv("FW_SEEK_DEPTH") != nullptr;
    if (seek && !seek_depth_env) {
        const float s3 = 3.0f * std::fabs(m[3]), s7 = 3.0f * std::fabs(m[7]);
        const float w_min = m[15] - s3 - s7 + std::min(0.0f, m[11]);
        const bool safe = w_min > 1e-6f + 1e-3f * (s3 + s7 + std::fabs(m[11]) + std::fabs(m[15]));
        if (safe) c.threshold = float(static_cast<std::uint32_t>(c.threshold + 0.5f) | 262144u);
    }
    // (Feature test "no stretch" - dev/PLAN_fill_visibility.md: the gap's fill and the outline kept, for the final warp's dispatches:
    // groups_x's high bits - see ow_fill_mode. Fill 4 / 6: the refresh before's output and camera at t24 / t25 while it warped the
    // same game frame; 5 / 6: the push-pull picture at t26, made once a game frame)
    if (tether_dither_ && tether_field != kPCount) {
        c.groups_x = (c.groups_x & 65535u) | (std::uint32_t(tether_fill_) << 16) | (std::uint32_t(tether_outline_) << 20);
        const UINT wt = kWSrv(kWWarp);
        set_x_srv(wt + 24, kPDepth, true);
        set_x_srv(wt + 26, kPDepth, true);
        float mat[20] = {};
        const bool steady = tether_fill_ == 4 || tether_fill_ == 6 || tether_fill_ == 7;
        if (steady && fill_prev_ok_ && !gen && private_[kPFillPrev].texture && private_[kPFillPrev].width == ow && private_[kPFillPrev].height == oh) {
            // (7, across game frames: this frame's clip -> the kept refresh's camera, from main - set_fill_cross; within a frame as 4)
            const bool cross = tether_fill_ == 7 && fill_cross_ok_;
            if (cross || fill_prev_serial_ == shown_serial_) {
                std::memcpy(mat, cross ? fill_cross_ : fill_prev_mat_, sizeof(fill_prev_mat_));
                mat[16] = 1.0f;
                mat[17] = fill_prev_serial_ != shown_serial_ ? 1.0f : 0.0f;
                transition(private_[kPFillPrev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                set_x_srv(wt + 24, kPFillPrev);
            }
        }
        if (!fill_mat_buf_) {
            D3D12_HEAP_PROPERTIES uh{}; uh.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = kRing * 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(device_->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&fill_mat_buf_))))
                fill_mat_buf_->Map(0, nullptr, reinterpret_cast<void**>(&fill_mat_ptr_));
        }
        if (fill_mat_buf_ && fill_mat_ptr_) {
            const UINT slot = frame_index_ % kRing;
            std::memcpy(fill_mat_ptr_ + slot * 256, mat, sizeof(mat));
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Buffer.FirstElement = slot * 16; sd.Buffer.NumElements = 5; sd.Buffer.StructureByteStride = 16;
            device_->CreateShaderResourceView(fill_mat_buf_.Get(), &sd, cpu(note_desc(wt + 25, fill_mat_buf_.Get())));
        }
        if (tether_fill_ >= 5) {
            const UINT pw = std::max(1u, ow / 4), ph = std::max(1u, oh / 4);  // (a quarter of the output: a smooth fill)
            bool ok = true;
            for (int k = 0; k < 6 && ok; ++k)
                ok = ensure_private(static_cast<PrivateId>(kPPush0 + k), std::max(1u, pw >> k), std::max(1u, ph >> k), DXGI_FORMAT_R16G16B16A16_FLOAT);
            if (ok && (push_serial_ != shown_serial_ || !push_valid_)) {
                push_serial_ = shown_serial_; push_valid_ = true;
                const auto bound = warp_srv_;
                for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWPush) + i, bound[i].first, bound[i].second);
                auto level = [&](int k) { return static_cast<PrivateId>(kPPush0 + k); };
                auto run = [&](ID3D12PipelineState* pso, int dst, int src) {
                    if (src >= 0) { transition(private_[level(src)], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); set_x_srv(kWSrv(kWPush) + 24, level(src)); }
                    transition(private_[level(dst)], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    set_x_uav(kWUav(kWPush) + 0, level(dst)); set_x_uav(kWUav(kWPush) + 1, level(dst));
                    const auto& d = private_[level(dst)];
                    w_dispatch(pso, &c, wc, kWPush, (d.width + 7) / 8, (d.height + 7) / 8);
                };
                run(cs_pp_init_.Get(), 0, -1);
                for (int k = 1; k < 6; ++k) run(cs_pp_down_.Get(), k, k - 1);
                for (int k = 5; k >= 1; --k) run(cs_pp_up_.Get(), k - 1, k);
                transition(private_[kPPush0], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            if (ok) set_x_srv(wt + 26, kPPush0);
        }
    }
    if (((c.flags & 4096) || seek) && warp_blocks_ && ensure_warp_list(ow, oh)) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        raw.Buffer.NumElements = UINT(warp_list_->GetDesc().Width / 4);
        device_->CreateUnorderedAccessView(warp_list_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWWarp) + 1, warp_list_.Get())));
        for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWWarpArgs) + i, kPDepth, true);
        device_->CreateUnorderedAccessView(warp_list_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWWarpArgs) + 1, warp_list_.Get())));
        raw.Buffer.NumElements = 4;
        device_->CreateUnorderedAccessView(warp_args_.Get(), nullptr, &raw, cpu(note_desc(kWUav(kWWarpArgs) + 0, warp_args_.Get())));
        D3D12_RESOURCE_BARRIER lb{}; lb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; lb.UAV.pResource = warp_list_.Get();
        w_dispatch(cs_own_warp_reset_.Get(), &c, wc, kWWarp, 1, 1);
        list_->ResourceBarrier(1, &lb);
        w_dispatch((seek ? cs_own_warp_seek_ : cs_own_warp_lean_).Get(), &c, wc, kWWarp, ((ow + 1) / 2 + 7) / 8, ((oh + 1) / 2 + 7) / 8);
        stamp(kPassWarpLean);
        if (warp_stop_ <= 2) return true;
        list_->ResourceBarrier(1, &lb);
        w_dispatch(cs_own_warp_args_.Get(), &c, wc, kWWarpArgs, 1, 1);
        auto to_args = transition_barrier(warp_args_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        list_->ResourceBarrier(1, &to_args);
        w_dispatch_indirect(cs_own_warp_rest_.Get(), &c, wc, kWWarp, warp_args_.Get());
        std::swap(to_args.Transition.StateBefore, to_args.Transition.StateAfter);
        list_->ResourceBarrier(1, &to_args);
    } else {
        w_dispatch(cs_own_warp_.Get(), &c, wc, kWWarp, (ow + 7) / 8, (oh + 7) / 8);
    }
    if (low) {
        transition(private_[kPLowScene], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        const UINT ut = kWSrv(kWWarpUp);
        const auto bound = warp_srv_;
        for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(ut + i, bound[i].first, bound[i].second);
        set_x_srv(ut + 8, kPLowScene);
        set_x_uav(kWUav(kWWarpUp) + 0, kPOutput); set_x_uav(kWUav(kWWarpUp) + 1, kPOutput);
        transition(private_[kPOutput], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        w_dispatch(cs_own_warp_up_.Get(), &c, wc, kWWarpUp, (ow + 7) / 8, (oh + 7) / 8);
    }
    // (the steady fill - fill 4 / 6: this refresh's output and camera for the next one's - see ow_steady)
    fill_prev_ok_ = false;
    if (tether_dither_ && tether_field != kPCount && (tether_fill_ == 4 || tether_fill_ == 6 || tether_fill_ == 7) && !in_paths_ && !gen && !low) {
        auto& o = private_[kPOutput];
        if (ensure_private(kPFillPrev, o.width, o.height, o.format)) {
            transition(o, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(private_[kPFillPrev], D3D12_RESOURCE_STATE_COPY_DEST);
            list_->CopyResource(private_[kPFillPrev].texture.Get(), o.texture.Get());
            transition(private_[kPFillPrev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            std::memcpy(fill_prev_mat_, c.clip_to_prev, sizeof(fill_prev_mat_));
            fill_prev_serial_ = shown_serial_;
            fill_prev_ok_ = true;
        }
    }
    stamp(kPassWarpRest);
    return true;
}

void Renderer::tint_mask() {
    // (with split queues the HUD score belongs to the intake queue: magenta only)
    if (!(split_ ? shown_.mask : mask_ready_) || !private_[kPOutput].texture || !private_[kPHudScore].texture) return;
    const UINT ow = private_[kPOutput].width, oh = private_[kPOutput].height;
    if (shown(kPMask).width != ow || shown(kPMask).height != oh) return;
    XConstants c{};
    c.out_size[0] = ow; c.out_size[1] = oh;
    c.flags = (hud_from_scene_ || split_ ? 0u : 1u) | (tether_ ? 2u : 0u);
    set_x_srv(kXTintSrv + 0, kPMask, true);
    if (split_) set_x_srv(kXTintSrv + 1, kPMask, true);
    else set_x_srv(kXTintSrv + 1, kPHudScore);
    for (UINT i = 2; i < kXSrvCount; ++i) set_x_srv(kXTintSrv + i, kPMask, true);
    set_x_uav(kXTintUav + 0, kPOutput); set_x_uav(kXTintUav + 1, kPOutput);
    transition(private_[kPOutput], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_RESOURCE_BARRIER written{}; written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; written.UAV.pResource = private_[kPOutput].texture.Get();
    list_->ResourceBarrier(1, &written);  // after Latewarp's writes
    x_dispatch(cs_tint_.Get(), &c, kXTintSrv, kXTintUav, (ow + 7) / 8, (oh + 7) / 8);
}

void Renderer::pass_stamp(IntakePass pass) {
    int& n = pass_count_[frame_index_];
    if (!log_stamps_ || !pass_stamps_ || !pass_readback_ || n >= kPassStamps) return;
    list_->EndQuery(pass_stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * kPassStamps + n);
    pass_ids_[frame_index_][n++] = static_cast<std::uint8_t>(pass);
}

void Renderer::execute() {
    if (const int n = pass_count_[frame_index_]; n > 0 && pass_stamps_)
        list_->ResolveQueryData(pass_stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * kPassStamps, n, pass_readback_.Get(),
                                UINT64(frame_index_) * kPassStamps * 8);
    g_profile.resolve(list_.Get());
    list_->Close();
    ID3D12CommandQueue* q = context_queue();
    // (IntakeAtPresent: the intake's waits and list kept for the game's present - see flush_at_present; signal() adds its value)
    if (context_ == 1 && intake_at_present_ && outside_iqueue_) {
        DeferredIntake d;
        d.list = list_;
        if (pending_game_waits_[1] && fence_game_) d.game_wait = pending_game_waits_[1];
        pending_game_waits_[1] = 0;
        d.release_wait = release_wait_;
        LARGE_INTEGER qn; QueryPerformanceCounter(&qn);
        d.recorded_qpc = qn.QuadPart;
        std::lock_guard<std::mutex> lock(deferred_mutex_);
        deferred_.push_back(std::move(d));
        ++submissions_[1];
        return;
    }
    std::uint64_t& game_wait = pending_game_waits_[context_];
    if (game_wait && fence_game_) { q->Wait(fence_game_.Get(), game_wait); game_wait = 0; }
    // The intake rewrites the set the warp showed until the last swap: after the warps that read it.
    if (context_ == 1 && release_wait_) q->Wait(fences_[0].Get(), release_wait_);
    // The intake between the warps (see set_intake_gate): this piece after the warp of the first gap between refreshes it fits in by
    // its measured time - gap 1 from now to the next warp, gap k after the warp k-1 refreshes later; a piece longer than a gap takes a
    // gap of its own. At most 3 gaps ahead: a wait on a warp further ahead deadlocks the GPU. That warp is not submitted yet,
    // and before drawing it the refresh queue waits for DWM to give back the swap chain buffer of present N-3 (3 buffers),
    // which DWM does once a newer present reaches it. Each present waits for every queue that worked since the present
    // before, the intake too, so a present behind this piece's wait never goes out. At 4 gaps ahead the buffer needs
    // exactly such a present: the refresh, intake and present queues wait on each other for good and the presenter freezes
    // (a late start in a heavy scene: Metro 2033 Redux, DOOM Eternal, 2026-11-15/17 - WPR GPU trace, dev/hang_doom_2026-11-15_stacks.txt).
    // 3 ahead needs at most present P+2 (P: presents called so far - every warp submitted has had its Present) to be
    // drawn, whose buffer comes back with present P, already sent (DWM was seen to give a buffer back on the next present).
    // Played: 3 ahead thousands of times (Metro 2033 Redux a third of its pieces, DOOM, AC6, Returnal), 4 ahead only in the freezes.
    constexpr int kGateGaps = 3;
    if (context_ == 1 && split_ && gate_on_ && warp_fence_ && gate_period_ > 0 && gate_tick_ > 0) {
        LARGE_INTEGER qn, qf; QueryPerformanceCounter(&qn); QueryPerformanceFrequency(&qf);
        const double f = double(qf.QuadPart);
        const std::int64_t now = qn.QuadPart, period = gate_period_;
        const std::int64_t span = static_cast<std::int64_t>(piece_ema_[gate_piece_] * 1e-3 * f);
        const std::int64_t warp = static_cast<std::int64_t>(warp_ema_ * 1e-3 * f), margin = static_cast<std::int64_t>(0.5e-3 * f);
        std::int64_t tick = gate_tick_;
        while (tick <= now) tick += period;  // (past the tick, the warp not yet submitted: the next one is the one coming)
        const std::int64_t start = std::max(now, gate_last_end_);
        int k = 1;
        std::int64_t s0 = start;
        for (; k <= kGateGaps; ++k) {
            const std::int64_t gap_start = k == 1 ? now : tick + (k - 2) * period + warp, gap_end = tick + (k - 1) * period - margin;
            s0 = std::max(start, gap_start);
            if (s0 + span <= gap_end || k == kGateGaps || (k > 1 && s0 == gap_start && span > gap_end - gap_start)) break;
        }
        k = std::min(k, kGateGaps);
        const std::uint64_t target = warps_signaled_ + std::uint64_t(k - 1);
        q->Wait(warp_fence_.Get(), target);
        gate_requested_ = std::max(gate_requested_, target);
        gate_last_end_ = s0 + span;
        ++gate_gaps_[k];
    }
    ID3D12CommandList* lists[] = {list_.Get()};
    q->ExecuteCommandLists(1, lists);
    g_profile.collect(q);
    ++submissions_[context_ == 1 ? 1 : 0];  // (counted for the log - each one a scheduling event, see take_submissions)
}

void Renderer::signal() {
    if (context_ == 1 && intake_at_present_ && outside_iqueue_) {
        std::lock_guard<std::mutex> lock(deferred_mutex_);
        if (!deferred_.empty() && !deferred_.back().signal) deferred_.back().signal = ++fence_values_[1];
        else if (!deferred_.empty()) { DeferredIntake d; d.signal = ++fence_values_[1]; deferred_.push_back(std::move(d)); }  // (after what is kept)
        else outside_iqueue_->Signal(fences_[1].Get(), ++fence_values_[1]);  // (nothing kept: as before)
    } else
    context_queue()->Signal(fences_[context_].Get(), ++fence_values_[context_]);
    frame_values_[frame_index_] = fence_values_[context_];
    // (a warp that read the set the intake writes next - the frame before, see ow_two_frames: the intake rewrites it after it)
    if (context_ == 0 && warp_read_back_) { release_wait_ = fence_values_[0]; warp_read_back_ = false; }
    for (auto& r : rec_)
        if (r.state.load(std::memory_order_acquire) == 1 && r.context == context_) {
            r.fence = fence_values_[context_];
            r.state.store(2, std::memory_order_release);
        }
}

void Renderer::flush_and_wait() {
    execute();
    signal();
    wait_idle();
    reset_allocator(fence_values_[frame_index_ >= 3 ? 1 : 0]);
    list_->Reset(allocators_[frame_index_].Get(), nullptr);
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
}

bool Renderer::record_motion_samples(const IngestedSource& src, std::uint32_t grid_w, std::uint32_t grid_h) {
    if (!src.has_depth || !src.has_motion) return false;
    const UINT count = grid_w * grid_h * 2, bytes = count * 16;  // (the second half: the motion search's candidate)
    if (!samples_ || samples_count_ < count) {
        wait_idle();
        samples_.Reset(); samples_readback_.Reset();
        D3D12_HEAP_PROPERTIES def{}; def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device_->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&samples_))))
            return false;
        D3D12_HEAP_PROPERTIES rb{}; rb.Type = D3D12_HEAP_TYPE_READBACK;
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(device_->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&samples_readback_)))) return false;
        samples_count_ = count;
    }
    set_x_srv(kXSampleSrv + 0, kPDepth);
    set_x_srv(kXSampleSrv + 1, kPMotion);
    set_x_srv(kXSampleSrv + 2, own_motion_ ? kPFlowB : kPDepth);  // (the displacements found, with their confidence)
    const bool probe = src.motion_candidate && private_[kPMotionProbe].texture;
    for (UINT i = 3; i < kXSrvCount; ++i) set_x_srv(kXSampleSrv + i, i == 3 && probe ? kPMotionProbe : kPDepth);
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; d.Format = DXGI_FORMAT_UNKNOWN;
    d.Buffer.NumElements = count; d.Buffer.StructureByteStride = 16;
    device_->CreateUnorderedAccessView(samples_.Get(), nullptr, &d, cpu(note_desc(kXSampleUav + 0, samples_.Get())));
    device_->CreateUnorderedAccessView(samples_.Get(), nullptr, &d, cpu(note_desc(kXSampleUav + 1, samples_.Get())));
    XConstants c{};
    const UINT w = private_[kPDepth].width, h = private_[kPDepth].height;
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    c.grid[0] = w; c.grid[1] = h;
    c.mv_size[0] = grid_w; c.mv_size[1] = grid_h;
    if (own_motion_) { c.flags = 2; c.out_size[0] = std::max(1u, w / 2); c.out_size[1] = std::max(1u, h / 2); }  // (level 0 of the displacements)
    if (probe) c.flags |= 4;
    x_dispatch(cs_sample_.Get(), &c, kXSampleSrv, kXSampleUav, (grid_w + 7) / 8, (grid_h + 7) / 8);
    auto to_copy = transition_barrier(samples_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list_->ResourceBarrier(1, &to_copy);
    const UINT read = probe ? bytes : bytes / 2;
    list_->CopyBufferRegion(samples_readback_.Get(), 0, samples_.Get(), 0, read);
    samples_pending_bytes_ = read;
    last_flush_ms_ = 0;
    return true;
}

bool Renderer::read_motion_samples(std::vector<float>& out) {
    if (!samples_readback_ || !samples_pending_bytes_) return false;
    const UINT bytes = samples_pending_bytes_;
    samples_pending_bytes_ = 0;
    float* mapped = nullptr;
    D3D12_RANGE range{0, bytes};
    if (FAILED(samples_readback_->Map(0, &range, reinterpret_cast<void**>(&mapped)))) return false;
    out.assign(mapped, mapped + bytes / 4);
    D3D12_RANGE none{0, 0};
    samples_readback_->Unmap(0, &none);
    return true;
}

bool Renderer::sample_motion(const IngestedSource& src, std::uint32_t grid_w, std::uint32_t grid_h, std::vector<float>& out) {
    if (!record_motion_samples(src, grid_w, grid_h)) return false;
    LARGE_INTEGER a, b, f; QueryPerformanceCounter(&a);
    flush_and_wait();
    QueryPerformanceCounter(&b); QueryPerformanceFrequency(&f);
    last_flush_ms_ = float(double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart));
    return read_motion_samples(out);
}

void Renderer::wait_for(std::uint64_t value) {
    if (completed(value)) return;
    fences_[0]->SetEventOnCompletion(value, fence_event_);
    WaitForSingleObject(fence_event_, 1000);
}

int Renderer::print_debug_messages() {
    ComPtr<ID3D12InfoQueue> info;
    if (!device_ || FAILED(device_.As(&info))) { std::printf("D3D12 debug layer: not available\n"); return 0; }
    int errors = 0;
    const UINT64 n = info->GetNumStoredMessages();
    for (UINT64 i = 0; i < n; ++i) {
        SIZE_T size = 0;
        info->GetMessage(i, nullptr, &size);
        std::vector<char> buffer(size);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
        if (FAILED(info->GetMessage(i, m, &size))) continue;
        if (m->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
        ++errors;
        if (errors <= 20) std::printf("D3D12 %s: %s\n", m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION" : "ERROR", m->pDescription);
    }
    std::printf("D3D12 debug layer: %llu messages, %d errors\n", static_cast<unsigned long long>(n), errors);
    info->ClearStoredMessages();
    return errors;
}

void Renderer::wait_for_intake(std::uint64_t value) {
    ID3D12Fence* f = fences_[split_ ? 1 : 0].Get();
    if (f->GetCompletedValue() >= value) return;
    f->SetEventOnCompletion(value, fence_event_);
    WaitForSingleObject(fence_event_, 1000);
}

// ---- split queues
void Renderer::swap_shown(bool rotate) {
    ++shown_serial_;  // (claims made before are not used again - see own_warp's reuse_claims)
    // (rotate: written -> shown -> shown before -> written next)
    if (rotate) { const SetInfo b = info_b_; info_b_ = info_f_; info_f_ = info_p_; info_p_ = b; }
    else std::swap(info_p_, info_f_);
    back_valid_ = false;
    for (int i = 0; i < kPCount; ++i) {
        const auto id = static_cast<PrivateId>(i);
        if (!shown_id(id)) continue;
        if (rotate) { Private b = std::move(back_[id]); back_[id] = std::move(front_[id]); front_[id] = std::move(private_[id]); private_[id] = std::move(b); }
        else std::swap(private_[id], front_[id]);
        // The per-texture descriptors describe the texture the intake writes next.
        if (private_[id].texture) {
            device_->CreateUnorderedAccessView(private_[id].texture.Get(), nullptr, nullptr, cpu(note_desc(kPrivUav + id, private_[id].texture.Get())));
            device_->CreateShaderResourceView(private_[id].texture.Get(), nullptr, cpu(note_desc(kPrivSrv + id, private_[id].texture.Get())));
        }
    }
}

bool Renderer::set_intake_queue(ID3D12CommandQueue* queue) {
    if (!lists_[1] || !wait_idle()) return false;
    if (queue) {
        const D3D12_COMMAND_QUEUE_DESC qd = queue->GetDesc();
        if (qd.Type != lists_[1]->GetType()) return false;  // (a list runs only on a queue of its type)
        ComPtr<ID3D12Device> owner;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != device_.Get()) return false;
    }
    outside_iqueue_ = queue;
    UINT64 f = 0;
    timestamp_frequencies_[1] = intake_queue() && SUCCEEDED(intake_queue()->GetTimestampFrequency(&f)) && f ? f : timestamp_frequency_;
    return true;
}

bool Renderer::set_split(bool on) {
    if (on && !iqueue_) on = false;
    if (on == split_) return false;
    // (the sets swap and their descriptors are rewritten: only once the GPU is done with them - otherwise tried again next refresh)
    if (!wait_idle()) return false;
    // Turning on: what was taken in so far becomes the shown set. Turning off: the shown set goes back to
    // where the single queue reads everything.
    swap_shown();
    for (auto& b : back_) b = Private{};  // (the GPU is idle - see wait_idle above)
    info_b_ = SetInfo{};
    if (on) {
        shown_.mask = mask_ready_; shown_.fill = fill_ready_; shown_.stretch = stretch_built_; shown_.share_mask = share_mask_built_; shown_.layer = layer_built_; shown_.ret = ret_latest_;
        shown_.game_vectors = game_vectors_; shown_.flow_ui_masked = flow_ui_masked_; shown_.share_orbit = share_orbit_; shown_.mem_front_valid = mem_front_valid_;
        shown_.blend_linear = blend_linear_; shown_.layer_linear = layer_linear_; shown_.layer_full = layer_full_; shown_.layer_trust = layer_trust_;
    }
    else { mask_ready_ = shown_.mask; fill_ready_ = shown_.fill; }
    private_[kPPrevious] = Private{};  // (with split queues an alias of a shown texture)
    previous_valid_ = false;
    pending_show_ = 0; release_wait_ = 0;
    info_p_ = info_f_ = info_prev_ = info_b_ = SetInfo{}; warp_read_back_ = false;
    mem_last_ = shown_.mem = mem_pending_ = -1;
    split_ = on;
    for (auto* a : {seam_warp_reads_, seam_intake_front_, seam_intake_warpmade_, seam_stale_, seam_warp_stale_, seam_desc_w_}) std::fill(a, a + kPCount, 0u);
    std::fill(std::begin(seam_written_), std::end(seam_written_), std::uint8_t(0));
    return true;
}

ID3D12GraphicsCommandList* Renderer::begin_intake() {
    if (!split_) return begin_frame();
    std::fill(std::begin(seam_fresh_), std::end(seam_fresh_), false);
    built_mask_ = false;
    fill_ready_ = false;
    mem_pending_ = -1;
    return begin(1);
}

Renderer::LiveValues Renderer::live_values() const {
    return {built_mask_, mask_ready_, fill_ready_, stretch_built_, share_mask_built_, layer_built_, game_vectors_, flow_ui_masked_, share_orbit_,
            mem_front_valid_, blend_linear_, layer_linear_, layer_full_, layer_trust_, ret_latest_, mem_pending_, mem_last_};
}

void Renderer::set_live_values(const LiveValues& v) {
    built_mask_ = v.built_mask; mask_ready_ = v.mask_ready; fill_ready_ = v.fill_ready; stretch_built_ = v.stretch_built;
    share_mask_built_ = v.share_mask_built; layer_built_ = v.layer_built; game_vectors_ = v.game_vectors; flow_ui_masked_ = v.flow_ui_masked;
    share_orbit_ = v.share_orbit; mem_front_valid_ = v.mem_front_valid; ret_latest_ = v.ret_latest; mem_pending_ = v.mem_pending; mem_last_ = v.mem_last;
    blend_linear_ = v.blend_linear; layer_linear_ = v.layer_linear; layer_full_ = v.layer_full; layer_trust_ = v.layer_trust;
}

Renderer::FrameMeta Renderer::made_meta() const {
    FrameMeta m;
    m.mask = built_mask_; m.fill = fill_ready_; m.stretch = stretch_built_; m.share_mask = share_mask_built_; m.layer = layer_built_;
    m.ret = ret_latest_; m.mem = mem_pending_;
    m.game_vectors = game_vectors_; m.flow_ui_masked = flow_ui_masked_; m.share_orbit = share_orbit_; m.mem_front_valid = mem_front_valid_;
    m.blend_linear = blend_linear_; m.layer_linear = layer_linear_; m.layer_full = layer_full_; m.layer_trust = layer_trust_;
    return m;
}

bool Renderer::show_intake() {
    // (pieces waiting for refreshes that do not come - not paced, hidden, paused: released after three periods, or 50 ms)
    if (gate_requested_ > warps_signaled_) {
        LARGE_INTEGER q, qf; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&qf);
        if (q.QuadPart - last_refresh_qpc_ > std::max<std::int64_t>(3 * gate_period_, qf.QuadPart / 20)) release_intake_gate();
    }
    if (!split_ || !pending_show_ || fences_[1]->GetCompletedValue() < pending_show_) return false;
    swap_shown(three_sets_);
    std::copy(std::begin(seam_fresh_), std::end(seam_fresh_), std::begin(shown_fresh_));
    // (the set the intake writes next holds the frame shown until now, whole, until the intake begins - if the frame shown from
    // now on is the one taken in right after it; three_sets_: back_ holds it, whole until the next show)
    back_valid_ = info_f_.consecutive && info_f_.serial == (three_sets_ ? info_b_ : info_p_).serial + 1;
    shown_ = made_meta();
    // Warps recorded so far may still read the set the intake writes next.
    release_wait_ = fence_values_[0];
    pending_show_ = 0;
    return true;
}

bool Renderer::update_memory(const IngestedSource& src, const float clip_to_prev_clip[16], bool depth_inverted, bool consecutive) {
    const UINT ow = private_[kPBackbuffer].width, oh = private_[kPBackbuffer].height;
    auto fail = [&]() { mem_last_ = mem_pending_ = -1; if (!split_) shown_.mem = -1; return false; };
    if (!src.valid || !src.has_depth || !private_[kPDepth].texture || !private_[kPMask].texture ||
        private_[kPMask].width != ow || private_[kPMask].height != oh) return fail();
    // (at the picture's own resolution, a memory pixel for each of its pixels - what it gives back meets the scenery
    // around it with no seam; at half of it, the HUD's surroundings filled from it were visibly softer, the user 2026-10-21)
    const float mem_scale = mem_res_ == 2 ? 0.25f : mem_res_ == 1 ? 0.5f : 1.0f;  // (the option - see set_mem_resolution)
    const UINT mw = static_cast<UINT>(std::ceil(ow * (1.0f + 2.0f * kMemMargin) * mem_scale));
    const UINT mh = static_cast<UINT>(std::ceil(oh * (1.0f + 2.0f * kMemMargin) * mem_scale));
    const int r = mem_last_, wi = r == 0 ? 1 : 0;
    const auto wc = static_cast<PrivateId>(kPMem0 + wi), wz = static_cast<PrivateId>(kPMemZ0 + wi);
    // (the depth alone unless the offsets are kept - flag 512, mem_pos_: see mem_off. ~13 MB less a texture at 4K and the default
    // 1/2, ~52 at full - twice, written and read in turn)
    const DXGI_FORMAT z_format = mem_pos_ ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R32_FLOAT;
    if (!ensure_private(wc, mw, mh, DXGI_FORMAT_R16G16B16A16_FLOAT) || !ensure_private(wz, mw, mh, z_format)) return fail();
    const bool prev = consecutive && r >= 0 && private_[kPMem0 + r].width == mw && private_[kPMem0 + r].height == mh &&
                      private_[kPMemZ0 + r].width == mw && private_[kPMemZ0 + r].format == z_format;
    XConstants c{};
    std::memcpy(c.clip_to_prev, clip_to_prev_clip, sizeof(c.clip_to_prev));
    c.out_size[0] = ow; c.out_size[1] = oh;
    c.grid[0] = mw; c.grid[1] = mh;
    const UINT dw = private_[kPDepth].width, dh = private_[kPDepth].height;
    const Rect2 dr = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, dw, dh};
    c.rect[0] = dr.x; c.rect[1] = dr.y; c.rect[2] = std::min(dr.w, dw - dr.x); c.rect[3] = std::min(dr.h, dh - dr.y);
    // (this frame's analysis: it runs only with motion)
    const bool objects = memory_scenery_ && src.has_motion && private_[kPObject].texture && private_[kPObject].width == private_[kPDepth].width &&
                         private_[kPObject].height == private_[kPDepth].height;
    c.flags = (prev ? 1u : 0u) | (depth_inverted ? 16u : 0u) | (memory_margin_ ? 2u : 0u) | (objects ? 4u : 0u) | (mem_age_old_ ? 8u : 0u) | (mem_fringe_ ? 32u : 0u) |
              (mem_pos_ ? 512u : mem_nearest_ ? 0u : 1024u) | (mem_front_ ? 8192u : 0u);
    // (set_mem_static: held but still in the world remembered - see mem_static_held; needs this frame's analysis)
    const bool mem_static = mem_static_ && src.has_motion && private_[kPObject].texture && private_[kPObject].width == private_[kPDepth].width &&
                            private_[kPObject].height == private_[kPDepth].height;
    // (the HUD-less picture when the game sends one: the memory is scenery)
    const PrivateId frame = (src.has_hudless || src.scene_derived) && private_[kPHudless].texture ? kPHudless : kPBackbuffer;
    if (frame == kPHudless && src.scene_derived) c.flags |= 2048u;
    const PrivateId seen = frame;
    // (set_motion_reference: the mask with what moves on its own - cs_mem_mask - for the memory's passes alone)
    PrivateId mem_mask = kPMask;
    // (on - FW_MEM_MASK_OFF, development: without it nothing that moves on its own is kept out of the memory under the motion
    // reference, the first-person gun included - copies of it came back in the strip a strafe uncovered beside it, Cyberpunk seq_6
    // in game, and along its edges looking up and down, seq_5. Off, on the next-frame score alone: Requiem seq_23's false edges on
    // the scenery +69%, on Leon +79% - not yet rechecked as shown)
    static const bool mem_mask_on = std::getenv("FW_MEM_MASK_OFF") == nullptr;
    if (motion_ref_ && ref_built_ && mem_mask_on && private_[kPAttached].width == dw && private_[kPAttached].height == dh &&
        ensure_private(kPMemMask, ow, oh, DXGI_FORMAT_R8_UNORM)) {
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXMemMaskSrv + i, kPMask);
        set_x_srv(kXMemMaskSrv + 1, kPAttached);
        set_x_uav(kXMemMaskUav + 0, kPMemMask); set_x_uav(kXMemMaskUav + 1, kPMemMask);
        transition(private_[kPMemMask], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_mem_mask_.Get(), &c, kXMemMaskSrv, kXMemMaskUav, (ow + 7) / 8, (oh + 7) / 8);
        transition(private_[kPMemMask], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        mem_mask = kPMemMask;
    }
    set_x_srv(kXMemSrv + 0, seen);
    set_x_srv(kXMemSrv + 1, mem_mask);
    set_x_srv(kXMemSrv + 2, kPDepth);
    set_x_srv(kXMemSrv + 3, prev ? static_cast<PrivateId>(kPMem0 + r) : seen);
    set_x_srv(kXMemSrv + 4, prev ? static_cast<PrivateId>(kPMemZ0 + r) : kPDepth);
    // (t5: the HUD layer's coverage, when the game gives one - see mem_under_hud; the objects only for the dev rule)
    const bool hud_layer = !objects && src.has_ui && !src.has_hudless && private_[kPUi].texture && private_[kPUi].width == ow && private_[kPUi].height == oh;
    if (hud_layer) c.flags |= 64u | (private_[kPUi].format == DXGI_FORMAT_R8_UNORM ? 128u : 0u);
    const PrivateId t5 = objects ? kPObject : hud_layer ? kPUi : kPDepth;
    // (the checks around each rendered pixel once, at the render grid - see cs_mem_vis; the memory then reads their result
    // in place of the depth, flag 256)
    if (!mem_vis_off_ && ensure_private(kPMemVis, c.rect[2], c.rect[3], DXGI_FORMAT_R32_FLOAT)) {
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXMemVisSrv + i, kPDepth);
        set_x_srv(kXMemVisSrv + 0, seen);
        set_x_srv(kXMemVisSrv + 1, mem_mask);
        set_x_srv(kXMemVisSrv + 5, t5);
        if (mem_static) { set_x_srv(kXMemVisSrv + 3, kPObject); c.flags |= 16384u; }
        set_x_uav(kXMemVisUav + 0, kPMemVis); set_x_uav(kXMemVisUav + 1, kPMemVis);
        transition(private_[kPMemVis], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_mem_vis_.Get(), &c, kXMemVisSrv, kXMemVisUav, (c.rect[2] + 7) / 8, (c.rect[3] + 7) / 8);
        transition(private_[kPMemVis], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        set_x_srv(kXMemSrv + 2, kPMemVis);
        c.flags |= 256u;
    }
    set_x_srv(kXMemSrv + 5, t5);
    set_x_uav(kXMemUav + 0, wc); set_x_uav(kXMemUav + 1, wz);
    transition(private_[wc], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(private_[wz], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    x_dispatch(cs_memory_.Get(), &c, kXMemSrv, kXMemUav, (mw + 7) / 8, (mh + 7) / 8);
    // (what it holds out of sight relit by the light's change seen around it - see cs_mem_ratio: measured on the previous
    // memory and this frame, then applied to the memory just written)
    const UINT rw = (mw + 7) / 8, rh = (mh + 7) / 8;  // (kMemRelightCell)
    if (prev && mem_relight_ && ensure_private(kPMemRatio, rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXMemRatioSrv + i, kPDepth);
        set_x_srv(kXMemRatioSrv + 0, seen);
        set_x_srv(kXMemRatioSrv + 1, mem_mask);
        set_x_srv(kXMemRatioSrv + 2, (c.flags & 256u) ? kPMemVis : kPDepth);
        set_x_srv(kXMemRatioSrv + 3, static_cast<PrivateId>(kPMem0 + r));
        set_x_srv(kXMemRatioSrv + 4, static_cast<PrivateId>(kPMemZ0 + r));
        set_x_uav(kXMemRatioUav + 0, kPMemRatio); set_x_uav(kXMemRatioUav + 1, kPMemRatio);
        transition(private_[kPMemRatio], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_mem_ratio_.Get(), &c, kXMemRatioSrv, kXMemRatioUav, (rw + 7) / 8, (rh + 7) / 8);
        transition(private_[kPMemRatio], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        D3D12_RESOURCE_BARRIER mb{}; mb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; mb.UAV.pResource = private_[wc].texture.Get();
        list_->ResourceBarrier(1, &mb);
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXMemRelightSrv + i, kPMemRatio);
        set_x_uav(kXMemRelightUav + 0, wc); set_x_uav(kXMemRelightUav + 1, wc);
        x_dispatch(cs_mem_relight_.Get(), &c, kXMemRelightSrv, kXMemRelightUav, (mw + 7) / 8, (mh + 7) / 8);
    }
    transition(private_[wc], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(private_[wz], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // (set_mem_two, development: the front layer - the same pass, what is visible always replacing what it keeps (flag
    // 8192), from its own previous one - see ow_mem_front)
    if (mem_two_ || mem_last_frame_) {
        const auto fc = static_cast<PrivateId>(kPMemF0 + wi), fz = static_cast<PrivateId>(kPMemFZ0 + wi);
        if (ensure_private(fc, mw, mh, DXGI_FORMAT_R16G16B16A16_FLOAT) && ensure_private(fz, mw, mh, z_format)) {
            const bool prev_f = prev && mem_front_valid_ && private_[kPMemF0 + r].width == mw && private_[kPMemF0 + r].height == mh &&
                                private_[kPMemFZ0 + r].width == mw && private_[kPMemFZ0 + r].format == z_format;
            XConstants f = c;
            f.flags = (f.flags & ~1u) | (prev_f ? 1u : 0u) | 8192u;
            // (set_mem_last: the frame before, its scenery by the mask and the HUD - what is around held things too, the very
            // strips a move opens beside them; checked here, not by cs_mem_vis)
            if (mem_last_frame_) {
                f.flags = (f.flags & ~(4u | 256u | 16384u)) | 65536u;
                if (mem_last_frame_ < 3) f.flags &= ~32u;
                if (mem_last_frame_ < 2) f.flags &= ~2u;
            }
            set_x_srv(kXMemFSrv + 0, seen);
            set_x_srv(kXMemFSrv + 1, mem_mask);
            set_x_srv(kXMemFSrv + 2, (f.flags & 256u) ? kPMemVis : kPDepth);
            set_x_srv(kXMemFSrv + 3, prev_f ? static_cast<PrivateId>(kPMemF0 + r) : seen);
            set_x_srv(kXMemFSrv + 4, prev_f ? static_cast<PrivateId>(kPMemFZ0 + r) : kPDepth);
            set_x_srv(kXMemFSrv + 5, t5);
            set_x_uav(kXMemFUav + 0, fc); set_x_uav(kXMemFUav + 1, fz);
            transition(private_[fc], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(private_[fz], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            x_dispatch(cs_memory_.Get(), &f, kXMemFSrv, kXMemFUav, (mw + 7) / 8, (mh + 7) / 8);
            transition(private_[fc], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[fz], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            mem_front_valid_ = true;
        } else {
            mem_front_valid_ = false;
        }
    } else {
        mem_front_valid_ = false;
    }
    mem_last_ = mem_pending_ = wi;
    if (!split_) shown_.mem = wi;
    return true;
}

void Renderer::copy_shown_to_output() {
    // An unwarped refresh: the shown frame as it is, copied by a compute shader (the shown textures stay in the
    // shader-read state both queues use, so they cannot be blitted or copied by the copy engine directly). A
    // plain copy: through the warp shader with the identity, this cost as much as a warp.
    const auto& bb = shown(kPBackbuffer);
    if (!bb.texture || !private_[kPOutput].texture || bb.width != private_[kPOutput].width || bb.height != private_[kPOutput].height) return;
    XConstants c{};
    c.grid[0] = bb.width; c.grid[1] = bb.height;
    const float wc[kWConstants] = {};
    for (UINT i = 0; i < kWSrvCount; ++i) set_x_srv(kWSrv(kWShown) + i, kPBackbuffer, true);
    set_x_uav(kWUav(kWShown) + 0, kPOutput); set_x_uav(kWUav(kWShown) + 1, kPOutput);
    transition(private_[kPOutput], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    w_dispatch(cs_copy4_.Get(), &c, wc, kWShown, (bb.width + 7) / 8, (bb.height + 7) / 8);
}

bool Renderer::take_motion_fit(MotionFit& fit) {
    if (!fit_ready_) return false;
    fit = fit_latest_;
    fit_ready_ = false;
    return true;
}


DXGI_FORMAT Renderer::colour_format(DXGI_FORMAT source) {
    DXGI_FORMAT compact = DXGI_FORMAT_UNKNOWN;
    switch (srv_format(source)) {
        case DXGI_FORMAT_R10G10B10A2_UNORM: compact = DXGI_FORMAT_R10G10B10A2_UNORM; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: compact = DXGI_FORMAT_R8G8B8A8_UNORM; break;
        case DXGI_FORMAT_R11G11B10_FLOAT: compact = DXGI_FORMAT_R11G11B10_FLOAT; break;
        default: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{compact};
    constexpr auto kNeed2 = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
        !(fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) || (fs.Support2 & kNeed2) != kNeed2)
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    return compact;
}

void Renderer::prepare_ret_layers(std::uint32_t w, std::uint32_t h) {
    ret_window_seen_ = true;
    ret_layers_ready(w, h);
    while (ret_create_ && !ret_create_->done.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

bool Renderer::ret_layers_ready(std::uint32_t w, std::uint32_t h) {
    auto& a = private_[kPRetA];
    if (a.texture && a.width == w && a.height == h && private_[kPRetB].texture) return true;
    if (a.texture) { retire(kPRetA); retire(kPRetB); }  // (another output size: made again, in the background)
    if (ret_create_ && ret_create_->done.load()) {
        // (taken out under the job's lock, the job let go of after it: its lock must not outlive it)
        ComPtr<ID3D12Resource> made[2];
        bool fits = false;
        {
            std::lock_guard lock(ret_create_->mutex);
            fits = !ret_create_->failed && ret_create_->w == w && ret_create_->h == h;
            made[0] = ret_create_->a; made[1] = ret_create_->b;
        }
        ret_create_.reset();
        if (fits) {
            const PrivateId ids[2] = {kPRetA, kPRetB};
            for (int i = 0; i < 2; ++i) {
                auto& p = private_[ids[i]];
                p = Private{};
                p.texture = made[i]; p.width = w; p.height = h; p.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                p.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                if (share_sets_) {  // (as ensure_private does for the set's textures)
                    HANDLE handle = nullptr;
                    const std::uint64_t gen = ++share_gen_;
                    const std::wstring name = share_pid_ ? object_name(share_pid_, share_session_, L"set", -1, int(ids[i]), std::uint32_t(gen)) : std::wstring();
                    if (SUCCEEDED(device_->CreateSharedHandle(p.texture.Get(), nullptr, GENERIC_ALL, name.empty() ? nullptr : name.c_str(), &handle)))
                        share_entries_[p.texture.Get()] = {handle, gen};
                }
                made_here_[ids[i]] = true;
                device_->CreateUnorderedAccessView(p.texture.Get(), nullptr, nullptr, cpu(note_desc(kPrivUav + ids[i], p.texture.Get())));
                device_->CreateShaderResourceView(p.texture.Get(), nullptr, cpu(note_desc(kPrivSrv + ids[i], p.texture.Get())));
            }
            return true;
        }
    }
    if (ret_window_seen_ && !ret_create_) {
        auto job = std::make_shared<RetCreate>();
        job->w = w; job->h = h;
        ret_create_ = job;
        ComPtr<ID3D12Device> device = device_;
        const D3D12_HEAP_FLAGS flags = share_sets_ ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE;  // (handed to the warp side - see export_shown)
        std::thread([job, device, flags]() {
            D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = job->w; d.Height = job->h; d.DepthOrArraySize = 1; d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; d.SampleDesc.Count = 1; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> a, b;
            const bool ok = SUCCEEDED(device->CreateCommittedResource(&heap, flags, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                                      nullptr, IID_PPV_ARGS(&a))) &&
                            SUCCEEDED(device->CreateCommittedResource(&heap, flags, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                                      nullptr, IID_PPV_ARGS(&b)));
            {
                std::lock_guard lock(job->mutex);
                job->a = a; job->b = b; job->failed = !ok;
            }
            job->done = true;
        }).detach();
    }
    return false;
}

bool Renderer::ensure_private(PrivateId id, std::uint32_t w, std::uint32_t h, DXGI_FORMAT format) {
    auto& p = private_[id];
    if (p.texture && p.width == w && p.height == h && p.format == format) return true;
    // (the old one kept until the GPU is past the next submission - see retire: what is being recorded may still use it.
    // Freed at once, a copy recorded before it in the same list read freed memory and the GPU hung - device removed -
    // when a texture changed format: the HUD-less picture's, a game's HUD-less frames and colour HUD layer in turn)
    if (p.texture) { wait_idle(); retire(id); }
    p = Private{};
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = format; d.SampleDesc.Count = 1; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const bool shared = share_sets_ && handed_id(id);
    if (FAILED(device_->CreateCommittedResource(&heap, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                nullptr, IID_PPV_ARGS(&p.texture)))) return false;
    if (shared) {  // (a handle for the warp side - see export_shown)
        HANDLE handle = nullptr;
        const std::uint64_t gen = ++share_gen_;
        const std::wstring name = share_pid_ ? object_name(share_pid_, share_session_, L"set", -1, int(id), std::uint32_t(gen)) : std::wstring();
        if (FAILED(device_->CreateSharedHandle(p.texture.Get(), nullptr, GENERIC_ALL, name.empty() ? nullptr : name.c_str(), &handle))) { p = Private{}; return false; }
        share_entries_[p.texture.Get()] = {handle, gen};
    }
    made_here_[id] = true;
    p.width = w; p.height = h; p.format = format; p.state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    device_->CreateUnorderedAccessView(p.texture.Get(), nullptr, nullptr, cpu(note_desc(kPrivUav + id, p.texture.Get())));
    device_->CreateShaderResourceView(p.texture.Get(), nullptr, cpu(note_desc(kPrivSrv + id, p.texture.Get())));
    return true;
}

static const char* const kPrivNames[] = {"Backbuffer", "Hudless", "Ui", "Depth", "Motion", "ZeroUi", "Output", "Object", "ObjKindA", "ObjKindB", "Gen0", "Gen1", "Gen2", "GenZ0", "GenZ1", "GenZ2", "Previous", "HudScore", "Mask", "Scene", "Attached", "World", "Fill", "Mem0", "Mem1", "MemZ0", "MemZ1", "RampRows", "Ramp", "WarpMask", "HudKind", "StashColor", "StashDepth", "StashMotion", "StashHudless", "Stash2Color", "Stash2Hudless", "Stash2Depth", "Stash2Motion", "LumaA", "LumaB", "Feat", "FlowA", "FlowB", "RetCells", "RetEncl", "RetA", "RetB", "RetLayer", "HudLearned", "HudTiles", "WarpClaims", "Still", "GrowA", "GrowB", "Probe", "ProbeTilesA", "ProbeTilesB", "ShareA", "ShareB", "ShareT", "Share", "RetDirtyA", "RetDirtyB", "ShareT2", "ShareHalf", "RecColour", "RecUi", "ShareResid", "OwnMove", "Paths", "ShareSeam", "AttHist", "MemVis", "UiTiles", "WarpBeside", "WarpHeld", "LowScene", "MaskRaw", "MemF0", "MemF1", "MemFZ0", "MemFZ1", "GunMove", "MemRatio", "MotionProbe", "MotionGame", "Stencil", "StenCellsA", "StenCellsB", "StenMask", "StenGrowA", "StenGrowB", "StenAge", "StenLumaA", "StenLumaB", "StenElig", "StenFringeA", "StenFringeB", "DepthVA", "DepthVB", "MemMask", "ShareSm", "ShareSmA", "RecOut", "TetherA", "TetherB", "TetherT", "TetherF", "TetherP", "GunFlag", "OwnT", "ToPrev", "PrevCol", "PrevTo", "FitPart", "Fit", "TetherRA", "TetherRB", "OwnTiles", "TetherN", "TetherS", "ProbeFoot", "LayerPrev", "FillPrev", "Push0", "Push1", "Push2", "Push3", "Push4", "Push5"};

UINT Renderer::note_desc(UINT index, ID3D12Resource* r) {
    if (seam_audit_) desc_res_[index] = r;
    return index;
}

void Renderer::audit_table(UINT index, UINT count) {
    // (a warp's table naming a texture of the set the intake writes - set this refresh or left from an earlier one)
    for (UINT i = index; i < index + count; ++i) {
        const auto it = desc_res_.find(i);
        if (it == desc_res_.end() || !it->second) continue;
        for (int id = 0; id < kPCount; ++id)
            if (shown_id(static_cast<PrivateId>(id)) && private_[id].texture.Get() == it->second) { ++seam_desc_w_[id]; break; }
    }
}

void Renderer::seam_read(PrivateId id, bool front) {
    if (!split_ || seam_tool_) return;
    if (front) { if (context_ == 1) ++seam_intake_front_[id]; else if (!shown_fresh_[id] && front_[id].texture) ++seam_warp_stale_[id]; return; }
    if (!private_[id].texture) return;
    // (the shown frame's background memory and sight layer: kept by index, two copies - the intake writes the other one)
    const bool own_copy = (shown_.mem >= 0 && (id == kPMem0 + shown_.mem || id == kPMemZ0 + shown_.mem || id == kPMemF0 + shown_.mem || id == kPMemFZ0 + shown_.mem)) ||
                          id == shown_.ret;
    if (context_ == 0 && (seam_written_[id] & 2) && !own_copy) ++seam_warp_reads_[id];
    if (context_ == 1 && (seam_written_[id] & 1)) ++seam_intake_warpmade_[id];
    if (context_ == 1 && shown_id(id) && !seam_fresh_[id]) ++seam_stale_[id];
}

bool Renderer::export_shown(SetExport& out) const {
    out = SetExport{};
    if (!split_) return false;
    auto add = [&](PrivateId id, const Private& p) {
        if (!p.texture || out.count >= kMaxSetTex) return;
        const auto it = share_entries_.find(p.texture.Get());
        if (it == share_entries_.end()) return;
        out.tex[out.count++] = {std::int32_t(id), it->second.gen, it->second.handle, p.width, p.height, std::int32_t(p.format)};
    };
    for (int i = 0; i < kPCount; ++i)
        if (shown_id(static_cast<PrivateId>(i))) add(static_cast<PrivateId>(i), front_[i]);
    if (shown_.mem >= 0)
        for (const int base : {int(kPMem0), int(kPMemZ0), int(kPMemF0), int(kPMemFZ0)}) add(static_cast<PrivateId>(base + shown_.mem), private_[base + shown_.mem]);
    add(shown_.ret, private_[shown_.ret]);
    static_assert(sizeof(FrameMeta) <= sizeof(out.meta) && sizeof(SetInfo) <= sizeof(out.info), "the set's metadata fits the export");
    static_assert(sizeof(FrameMeta) <= sizeof(HandoffSet::meta) && sizeof(SetInfo) <= sizeof(HandoffSet::info) && sizeof(IngestedSource) <= sizeof(HandoffSet::source) &&
                  int(kMaxSetTex) <= kHandoffTex, "the set's metadata fits the shared block");
    std::memcpy(out.meta, &shown_, sizeof(FrameMeta));
    std::memcpy(out.info, &info_f_, sizeof(SetInfo));
    out.serial = shown_serial_;
    return true;
}

bool Renderer::import_shown(const SetExport& in, DWORD pid, std::uint64_t session) {
    if (!warp_only_ || !split_) return false;
    Private got[kPCount] = {};
    for (int k = 0; k < in.count; ++k) {
        const auto& t = in.tex[k];
        if (t.id < 0 || t.id >= kPCount) return false;
        auto& opened = opened_sets_[t.gen];
        if (!opened) {
            HANDLE handle = t.handle, by_name = nullptr;
            if (pid) {  // (another process: by name - see set_share_names)
                const std::wstring name = object_name(pid, session, L"set", -1, t.id, std::uint32_t(t.gen));
                if (FAILED(device_->OpenSharedHandleByName(name.c_str(), GENERIC_ALL, &by_name))) { opened_sets_.erase(t.gen); return false; }
                handle = by_name;
            }
            const HRESULT hr = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
            if (by_name) CloseHandle(by_name);
            if (FAILED(hr)) { opened_sets_.erase(t.gen); return false; }
        }
        got[t.id] = Private{opened, t.w, t.h, static_cast<DXGI_FORMAT>(t.format), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    }
    // (textures of sets no longer handed over are kept until the GPU is past them: retired once it is idle - see wait_idle)
    for (int i = 0; i < kPCount; ++i) {
        const auto id = static_cast<PrivateId>(i);
        if (shown_id(id)) front_[i] = got[i];
        else if (handed_id(id) && got[i].texture) private_[i] = got[i];
    }
    std::memcpy(&shown_, in.meta, sizeof(FrameMeta));
    std::memcpy(&info_f_, in.info, sizeof(SetInfo));
    ++shown_serial_;
    // (what the metadata says is in use, handed over or not - a texture made outside ensure_private had no handle: the sight layers)
    if (shown_.layer && !private_[shown_.ret].texture) ++handoff_missing_[shown_.ret];
    if (shown_.mem >= 0 && !private_[kPMem0 + shown_.mem].texture) ++handoff_missing_[kPMem0 + shown_.mem];
    back_valid_ = false;  // (two sets: the frame before is not handed over - the blend needs three, see back_)
    const Private& bb = front_[kPBackbuffer];
    if (bb.texture && !ensure_private(kPOutput, bb.width, bb.height, bb.format)) return false;
    return true;
}

void Renderer::set_warp_only(bool on) {
    if (on == warp_only_) return;
    drop_sets();
    warp_only_ = on;
}

void Renderer::drop_sets() {
    release_reticle_layers();
    for (int i = 0; i < kPCount; ++i) {
        retire(static_cast<PrivateId>(i));
        retire_texture(front_[i].texture); front_[i] = Private{};
        retire_texture(back_[i].texture); back_[i] = Private{};
    }
    for (auto& [gen, opened] : opened_sets_) retire_texture(opened);
    opened_sets_.clear();
    pending_show_ = 0; release_wait_ = 0; shown_.mask = shown_.fill = shown_.layer = false;
    info_p_ = info_f_ = info_prev_ = info_b_ = SetInfo{}; back_valid_ = warp_read_back_ = false;
    mem_last_ = shown_.mem = mem_pending_ = -1;
    mem_front_valid_ = false;
}

std::string Renderer::handoff_report() const {
    std::string items;
    for (int i = 0; i < kPCount; ++i)
        if (handoff_missing_[i]) items += std::string(items.empty() ? "" : ", ") + kPrivNames[i] + " " + std::to_string(handoff_missing_[i]);
    return items;
}

std::uint32_t Renderer::seam_faults() const {
    std::uint32_t n = 0;
    for (int i = 0; i < kPCount; ++i) n += seam_warp_reads_[i] + seam_warp_stale_[i] + seam_desc_w_[i];
    return n;
}

std::string Renderer::seam_report() const {
    static_assert(sizeof(kPrivNames) / sizeof(kPrivNames[0]) == kPCount, "a name for every private texture");
    std::string out;
    auto list = [&](const char* what, const std::uint32_t* n) {
        std::string items;
        for (int i = 0; i < kPCount; ++i)
            if (n[i]) items += std::string(items.empty() ? "" : ", ") + kPrivNames[i] + " " + std::to_string(n[i]) + (seam_written_[i] == 3 ? " (both write it)" : "");
        if (!items.empty()) out += std::string(out.empty() ? "" : "\n") + what + ": " + items;
    };
    list("the warp reads what the intake writes, outside the shown set", seam_warp_reads_);
    list("the intake reads the shown set", seam_intake_front_);
    list("the intake reads what the warp writes", seam_intake_warpmade_);
    list("the intake reads a set texture before writing it (the content of an older frame)", seam_stale_);
    list("the warp reads a shown texture its frame's intake did not write (an older frame's)", seam_warp_stale_);
    list("a warp's descriptor table names a texture of the set the intake writes", seam_desc_w_);
    return out;
}

void Renderer::transition(Private& p, D3D12_RESOURCE_STATES to) {
    if (p.state == to) return;
    if (&p >= private_ && &p < private_ + kPCount) {
        const auto id = static_cast<PrivateId>(&p - private_);
        if (to == D3D12_RESOURCE_STATE_UNORDERED_ACCESS || to == D3D12_RESOURCE_STATE_COPY_DEST || to == D3D12_RESOURCE_STATE_RENDER_TARGET) seam_write(id);
        else if (to == D3D12_RESOURCE_STATE_COPY_SOURCE || to == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) seam_read(id, false);
    }
    const auto b = transition_barrier(p.texture.Get(), p.state, to);
    list_->ResourceBarrier(1, &b);
    p.state = to;
}

bool Renderer::open_session(DWORD pid, std::uint64_t session, std::string& error) {
    wait_idle();
    pending_show_ = 0; release_wait_ = 0; shown_.mask = shown_.fill = shown_.layer = false;
    info_p_ = info_f_ = info_prev_ = info_b_ = SetInfo{}; back_valid_ = warp_read_back_ = false;
    mem_last_ = shown_.mem = mem_pending_ = -1;
    fence_game_.Reset();
    for (auto& slot : shared_) for (auto& t : slot) t = SharedTex{};
    std::fill(std::begin(srv_resource_), std::end(srv_resource_), nullptr);
    pid_ = pid; session_ = session;
    HANDLE handle = nullptr;
    if (FAILED(device_->OpenSharedHandleByName(object_name(pid, session, L"fence").c_str(), GENERIC_ALL, &handle))) {
        error = "game fence not available yet"; return false;
    }
    const HRESULT hr = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&fence_game_));
    CloseHandle(handle);
    if (FAILED(hr)) { error = "open game fence"; return false; }
    return true;
}

ID3D12Resource* Renderer::shared_texture(int slot, int kind, std::uint32_t generation) {
    auto& t = shared_[slot][kind];
    if (t.resource && t.generation == generation) return t.resource.Get();
    if (t.resource) {
        // The game resized this texture (e.g. DLSS preset change). Frames in flight may still read the old
        // one, and the replacement can be allocated at the same address, so a pointer-keyed descriptor
        // cache would keep describing freed memory (GPU page fault -> DEVICE_HUNG). Drain, then forget it.
        wait_idle();
        srv_resource_[kSrcSrv + slot * kTexCount + kind] = nullptr;
    }
    t = SharedTex{};
    HANDLE handle = nullptr;
    const HRESULT named = device_->OpenSharedHandleByName(object_name(pid_, session_, L"tex", slot, kind, generation).c_str(), GENERIC_ALL, &handle);
    if (FAILED(named)) {
        char note[160];
        std::snprintf(note, sizeof(note), "could not open shared %s slot %d gen %u by name: 0x%08lX", tex_name(kind), slot, generation, static_cast<unsigned long>(named));
        notes_.push_back(note);
        return nullptr;
    }
    const HRESULT hr = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&t.resource));
    CloseHandle(handle);
    if (FAILED(hr)) {
        char note[160];
        std::snprintf(note, sizeof(note), "could not open shared %s slot %d gen %u: 0x%08lX", tex_name(kind), slot, generation, static_cast<unsigned long>(hr));
        notes_.push_back(note);
        return nullptr;
    }
    t.generation = generation;
    {
        const auto d = t.resource->GetDesc();
        char note[160];
        std::snprintf(note, sizeof(note), "opened shared %s slot %d gen %u: %llux%u fmt %d", tex_name(kind), slot, generation,
                      static_cast<unsigned long long>(d.Width), d.Height, int(d.Format));
        notes_.push_back(note);
    }
    return t.resource.Get();
}

ID3D12GraphicsCommandList* Renderer::begin_frame() { return begin(0); }

void Renderer::retire_texture(ComPtr<ID3D12Resource>& r) {
    if (r) retired_.push_back({std::move(r), fence_values_[0] + 1, fence_values_[1] + 1});
    r.Reset();
}
void Renderer::retire(PrivateId id) {
    if (const auto it = share_entries_.find(private_[id].texture.Get()); it != share_entries_.end()) { CloseHandle(it->second.handle); share_entries_.erase(it); }
    retire_texture(private_[id].texture);
    private_[id] = Private{};
}
void Renderer::reset_allocator(std::uint64_t needed) {
    auto& a = allocators_[frame_index_];
    const int ctx = frame_index_ >= 3 ? 1 : 0;
    // (a wait for the GPU that ran out - begin's 1 s, wait_idle's 2 s - and the work recorded with this allocator may still run:
    // resetting it then is undefined. A new allocator instead, the old one kept until its queue is past that work - see collect_retired)
    if (fences_[ctx] && fences_[ctx]->GetCompletedValue() < needed) {
        ComPtr<ID3D12CommandAllocator> fresh;
        if (SUCCEEDED(device_->CreateCommandAllocator(lists_[ctx]->GetType(), IID_PPV_ARGS(&fresh)))) {
            retired_allocators_.push_back({std::move(a), ctx, needed});
            a = std::move(fresh);
            ++allocators_replaced_;
            return;  // (new: nothing to reset)
        }
    }
    a->Reset();
}

void Renderer::collect_retired() {
    if (!retired_allocators_.empty())
        retired_allocators_.erase(std::remove_if(retired_allocators_.begin(), retired_allocators_.end(), [&](const RetiredAllocator& r) {
                                      return !fences_[r.context] || fences_[r.context]->GetCompletedValue() >= r.after;
                                  }), retired_allocators_.end());
    if (retired_.empty() || !fences_[0]) return;
    const std::uint64_t done0 = fences_[0]->GetCompletedValue(), done1 = fences_[1] ? fences_[1]->GetCompletedValue() : 0;
    // (past both queues' next submission after it was retired; the intake queue only counts with split queues - without,
    // everything runs on the first)
    retired_.erase(std::remove_if(retired_.begin(), retired_.end(), [&](const Retired& r) {
                       return done0 >= r.after0 && (!split_ || done1 >= r.after1);
                   }), retired_.end());
}

ID3D12GraphicsCommandList* Renderer::begin(int context) {
    if (context == 1 && outside_iqueue_) {  // (IntakeAtPresent: the intake's list is about to be reset - what is kept of it sent first)
        std::lock_guard<std::mutex> lock(deferred_mutex_);
        if (!deferred_.empty()) send_deferred_locked(outside_iqueue_.Get());
    }
    collect_retired();
    context_ = context;
    list_ = lists_[context];
    ring_pos_[context] = (ring_pos_[context] + 1) % 3;
    frame_index_ = static_cast<std::uint32_t>(context * 3 + ring_pos_[context]);
    const std::uint64_t timestamp_frequency_ = timestamp_frequencies_[context];  // (this slot's queue)
    if (fences_[context]->GetCompletedValue() < frame_values_[frame_index_]) {
        // (an intake piece still waiting for a refresh to come: released first - the CPU would wait here for a refresh only it can submit)
        if (context == 1) release_intake_gate();
        fences_[context]->SetEventOnCompletion(frame_values_[frame_index_], fence_event_);
        WaitForSingleObject(fence_event_, 1000);
    }
    // (this allocator's table copies free again once its frame is complete; still running - a wait that ran out - they stay, the
    // next copies after them)
    if (fences_[context]->GetCompletedValue() >= frame_values_[frame_index_]) bank_used_[frame_index_ % 6] = 0;
    // GPU time of the frame that last used this allocator (a skipped refresh has none).
    const bool skipped = skipped_slot_[frame_index_];
    skipped_slot_[frame_index_] = false;
    if (skipped) ++usage_.skipped;
    if (readback_ && frame_values_[frame_index_] && !skipped) {
        std::uint64_t* ts = nullptr;
        D3D12_RANGE range{frame_index_ * 16, frame_index_ * 16 + 16};
        if (SUCCEEDED(readback_->Map(0, &range, reinterpret_cast<void**>(&ts)))) {
            auto a = ts[frame_index_ * 2], b = ts[frame_index_ * 2 + 1];
            const float ms = b > a ? static_cast<float>(double(b - a) * 1000.0 / double(timestamp_frequency_)) : 0.0f;
            if (intake_slot_[frame_index_] && b > a) {  // (each piece's time, for the intake between the warps)
                double& e = piece_ema_[std::clamp(piece_of_slot_[frame_index_], 0, 3)];
                e = e > 0 ? 0.8 * e + 0.2 * ms : ms;
            } else if (!intake_slot_[frame_index_] && b > a) warp_ema_ = warp_ema_ > 0 ? 0.9 * warp_ema_ + 0.1 * ms : ms;
            if (intake_slot_[frame_index_]) {  // a new game frame taken in between refreshes
                if (b > a && continuation_slot_[frame_index_]) {
                    intake_gpu_ms_ += ms;  // same frame, second submission
                    usage_.intake_ms += ms; usage_.rest_ms += ms;
                } else if (b > a) {
                    intake_gpu_ms_ = ms;
                    ++usage_.intakes; usage_.intake_ms += ms;
                    std::uint64_t* st = nullptr;
                    D3D12_RANGE sr{frame_index_ * 24, frame_index_ * 24 + 24};
                    if (stage_valid_[frame_index_] && stage_readback_ && SUCCEEDED(stage_readback_->Map(0, &sr, reinterpret_cast<void**>(&st)))) {
                        const std::uint64_t sa = st[frame_index_ * 3], s0 = st[frame_index_ * 3 + 1], s1 = st[frame_index_ * 3 + 2];
                        if (a <= sa && sa <= s0 && s0 <= s1 && s1 <= b) {
                            const double k = 1000.0 / double(timestamp_frequency_);
                            ++usage_.split;
                            usage_.access_ms += double(sa - a) * k;
                            usage_.depth_ms += double(s0 - sa) * k; usage_.colour_ms += double(s1 - s0) * k; usage_.rest_ms += double(b - s1) * k;
                        }
                        D3D12_RANGE none0{0, 0};
                        stage_readback_->Unmap(0, &none0);
                    }
                }
                b = a;  // not a presented frame: no present timing from it
            } else if (b > a) { gpu_ms_ = ms; ++usage_.warps; usage_.warp_ms += ms; }
            // Convert GPU timestamps to CPU QPC with the calibration pair.
            LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
            auto to_qpc = [&](std::uint64_t gpu) {
                const double seconds = (double(gpu) - double(calib_gpu_)) / double(timestamp_frequency_);
                return static_cast<std::int64_t>(double(calib_cpu_) + seconds * double(qf.QuadPart));
            };
            if (b > a && a > 0) { timing_ = {submit_qpc_[frame_index_], to_qpc(a), to_qpc(b), true}; }
            D3D12_RANGE none{0, 0};
            readback_->Unmap(0, &none);
        }
    }
    // (this frame held back by the HUD detection's guard / learned from by it - see the probe scores below)
    bool repeated_picture = false, detection_learned = false, detection_telling = false;
    // Motion-vector fit sums recorded by analyze_motion in that frame.
    if (fit_pending_[frame_index_] && fit_readback_) {
        fit_pending_[frame_index_] = false;
        float* f = nullptr;
        D3D12_RANGE range{frame_index_ * 32, frame_index_ * 32 + 32};
        if (SUCCEEDED(fit_readback_->Map(0, &range, reinterpret_cast<void**>(&f)))) {
            const float* v = f + frame_index_ * 8;
            fit_latest_.gc[0] = v[0]; fit_latest_.gg[0] = v[1]; fit_latest_.cc[0] = v[2]; fit_latest_.samples = v[3];
            fit_latest_.gc[1] = v[4]; fit_latest_.gg[1] = v[5]; fit_latest_.cc[1] = v[6]; fit_latest_.moving = v[7];
            fit_latest_.frame = fit_frame_[frame_index_];
            fit_ready_ = true;
            D3D12_RANGE none{0, 0};
            fit_readback_->Unmap(0, &none);
        }
    }
    if (sten_pending_[frame_index_] && sten_readback_) {
        sten_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{frame_index_ * 2080, frame_index_ * 2080 + 2080};
        if (SUCCEEDED(sten_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            sten_learn(v + frame_index_ * 520);
            D3D12_RANGE none{0, 0};
            sten_readback_->Unmap(0, &none);
        }
    }
    if (hud_scene_pending_[frame_index_] && hud_readback_) {
        hud_scene_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{frame_index_ * 16 + 8, frame_index_ * 16 + 12};
        if (SUCCEEDED(hud_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            ++hud_stats_.scene_frames;
            hud_stats_.scene_share_sum += double(v[frame_index_ * 4 + 2]) / std::max(1.0, hud_scene_pixels_);
            D3D12_RANGE none{0, 0};
            hud_readback_->Unmap(0, &none);
        }
        std::uint64_t* ts = nullptr;
        D3D12_RANGE tr{frame_index_ * kSceneStamps * 8, (frame_index_ + 1) * kSceneStamps * 8};
        if (scene_stamps_readback_ && SUCCEEDED(scene_stamps_readback_->Map(0, &tr, reinterpret_cast<void**>(&ts)))) {
            const std::uint64_t* t = ts + frame_index_ * kSceneStamps;
            for (UINT i = 0; i + 1 < kSceneStamps; ++i)
                if (t[i + 1] >= t[i]) hud_stats_.scene_pass_ms[i] += double(t[i + 1] - t[i]) * 1000.0 / double(timestamp_frequency_);
            D3D12_RANGE none{0, 0};
            scene_stamps_readback_->Unmap(0, &none);
        }
    }
    if (grow_pending_[frame_index_] && grow_readback_) {
        grow_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{frame_index_ * 4, frame_index_ * 4 + 4};
        if (SUCCEEDED(grow_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            grow_cells_ = v[frame_index_];
            D3D12_RANGE none{0, 0};
            grow_readback_->Unmap(0, &none);
        }
    }
    // (the blend space: each way's misfit along the layer's faint edges, summed over the frames with a decay - see
    // cs_layer_unblend; the better fit taken, nothing to tune)
    if (seam_pending_[frame_index_] && seam_readback_) {
        seam_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{frame_index_ * 32, frame_index_ * 32 + 32};
        if (SUCCEEDED(seam_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            const std::uint32_t* s = v + frame_index_ * 8;
            if (s[2]) {
                seam_stored_ = seam_stored_ * 0.98 + double(s[0]) / 1024.0;
                seam_linear_ = seam_linear_ * 0.98 + double(s[1]) / 1024.0;
                blend_linear_ = seam_linear_ < seam_stored_;
            }
            if (s[5]) {
                layer_raw_ = layer_raw_ * 0.98 + double(s[3]) / 1024.0;
                layer_enc_ = layer_enc_ * 0.98 + double(s[4]) / 1024.0;
                layer_opaque_ = layer_opaque_ * 0.98 + double(s[5]);
                layer_linear_ = layer_enc_ < layer_raw_;
                // (the colour path only where the layer's colour is what the game lays: where opaque, the frame within an
                // 8-bit step a channel of the layer, one way or the other - see layer_fits_. Each frame votes and most frames
                // decide, counted over the session: from the faded misfit, a few frames that did not fit - a menu, a
                // screen effect - turned Armored Core VI's colour path off for seconds at a time, its crosshair sliding
                // and snapping back until it came on again)
                const bool frame_fits = std::min(double(s[3]), double(s[4])) / 1024.0 <= double(s[5]) * 3.0 / 255.0;
                (frame_fits ? layer_fit_frames_ : layer_misfit_frames_) += 1;
                layer_fits_ = layer_fit_frames_ > layer_misfit_frames_;
            }
            D3D12_RANGE none{0, 0};
            seam_readback_->Unmap(0, &none);
        }
    }
    if (layer_pending_[frame_index_] && layer_readback_) {
        layer_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{frame_index_ * 16, frame_index_ * 16 + 16};
        if (SUCCEEDED(layer_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            const double frame = std::max(1.0, layer_frame_samples_);
            const UINT q = frame_index_ * 4;  // ([0] covered, [1] drawn over / stays, [2] decided by the motion - see cs_layer_check)
            // Trusted: at least 30 frames with some of it, as much of it seen as a tenth of a frame, and most of it drawn
            // over the picture. Not a HUD: 60 frames, a quarter of a frame's worth seen, little of it drawn over (a
            // texture of the 3D picture). In between: more frames.
            auto judge = [&](std::uint32_t seen, std::uint32_t over) {
                layer_covered_ += seen; layer_drawn_over_ += over;
                ++layer_frames_;
                if (layer_frames_ >= 30 && double(layer_covered_) >= 0.1 * frame && layer_drawn_over_ >= 0.6 * double(layer_covered_))
                    layer_trust_ = 1;
                else if (layer_frames_ >= 60 && double(layer_covered_) >= 0.25 * frame && layer_drawn_over_ < 0.25 * double(layer_covered_))
                    layer_trust_ = 2;
            };
            // (a frame where the layer covers most of the screen - a menu, a full-screen overlay - leaves no 3D picture to
            // compare it with: it counts neither way. Requiem's pause menu: a darkened copy of the scene, which the
            // upscaler-output model predicts - taken for "not drawn over", the layer was rejected from menu frames alone)
            if (layer_cover_only_[frame_index_]) {
                // (coverage alone - a layer that can not be checked: see build_no_warp_mask)
                layer_full_ = double(v[q]) >= 0.9 * frame;
                if (v[q] && !layer_full_) layer_taken_ = true;
                // (development, set_layer_check_motion: checked by the scenery's motion instead - what it decided, stays counted as
                // drawn over: the same rule)
                if (layer_motion_[frame_index_] && layer_trust_ == 0 && v[q + 2] && double(v[q]) < 0.5 * frame) judge(v[q + 2], v[q + 1]);
                layer_cover_only_[frame_index_] = false;
                layer_motion_[frame_index_] = false;
            } else if (layer_trust_ == 0 && v[q] && double(v[q]) < 0.5 * frame) {
                judge(v[q], v[q + 1]);
            }
            D3D12_RANGE none{0, 0};
            layer_readback_->Unmap(0, &none);
        }
    }
    if (hud_pending_[frame_index_] && hud_readback_) {
        hud_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{frame_index_ * 16, frame_index_ * 16 + 8};
        if (SUCCEEDED(hud_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            // (the camera check at half the size counts a quarter of the pixels: scaled, as cs_hud_apply does)
            const std::uint32_t scale = std::max<std::uint32_t>(1, hud_count_scale_[frame_index_]);
            const std::uint32_t evidence = v[frame_index_ * 4] * scale, changed = v[frame_index_ * 4 + 1] * scale;
            ++hud_stats_.frames;
            hud_stats_.evidence_sum += evidence; hud_stats_.changed_sum += changed;
            // Same rule as cs_hud.
            detection_telling = evidence + changed >= 256;
            if (evidence + changed < 256) ++hud_stats_.too_little;
            else if (evidence > kHudRepeatShareCpu * (evidence + changed)) { ++hud_stats_.guarded; repeated_picture = true; }
            else { ++hud_stats_.learned; hud_stats_.share_sum += double(evidence) / double(evidence + changed); detection_learned = true; }
            // (is it learning here: at least a tenth of every 300 frames learned from)
            ++learn_frames_;
            if (evidence + changed >= 256 && evidence <= kHudRepeatShareCpu * (evidence + changed)) ++learn_learned_;
            if (learn_frames_ >= 300) {
                learning_stalled_ = learn_learned_ < 30;
                learn_frames_ = learn_learned_ = 0;
            }
            // (kept by its game frame, for that frame's probe - see drain_probes)
            const std::uint64_t seq = hud_pending_seq_[frame_index_];
            probe_pairing_.verdict(seq, detection_learned, detection_telling, repeated_picture);
            D3D12_RANGE none{0, 0};
            hud_readback_->Unmap(0, &none);
        }
    }
    // (probed frames wait for the HUD detection's verdict on the same game frame - see drain_probes)
    if (probe_pending_[frame_index_] && probe_readback_) {
        probe_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{frame_index_ * 64, frame_index_ * 64 + 64};
        if (SUCCEEDED(probe_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            const std::uint32_t* u = v + frame_index_ * 16;
            fw::hudlearn::Pairing::Wait w;
            w.seq = probe_pending_seq_[frame_index_];
            fw::hudlearn::ProbeFrame& f = w.f;
            f.cand = probe_pending_cand_[frame_index_];
            f.locked = probe_pending_locked_[frame_index_];
            f.area = double(u[0]) / 256.0 / std::max(1u, probe_pending_tiles_[frame_index_]);
            f.same_min = u[1] / 256.0; f.same_max = u[2] / 256.0; f.world_min = u[3] / 256.0; f.world_max = u[4] / 256.0;
            f.ref_possible = probe_pending_ref_[frame_index_];
            f.hud_tiles = u[5]; f.covered = u[6]; f.beyond = u[7];
            if (f.locked && u[8] > 0) f.kept = double(u[9]) / double(u[8]);
            f.cut = probe_pending_cut_[frame_index_];
            f.tiles = double(std::max(1u, probe_pending_tiles_[frame_index_]));
            for (int k = 0; k < 10; ++k) w.raw[k] = u[k];
            LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
            w.qpc = now.QuadPart;
            probe_pairing_.probe(w);
            D3D12_RANGE none{0, 0};
            probe_readback_->Unmap(0, &none);
        }
    }
    drain_probes();
    if (ret_args_pending_[frame_index_] && ret_args_readback_) {
        ret_args_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{SIZE_T(frame_index_) * 32, SIZE_T(frame_index_ + 1) * 32};
        if (SUCCEEDED(ret_args_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            const std::uint32_t* a = v + frame_index_ * 8;
            // (a sight's window this frame - 4 cells or more, nothing smaller than a speck left out: see ret_seen_bits_)
            ret_seen_bits_ = (ret_seen_bits_ << 1) | (a[7] >= 4 ? 1u : 0u);
            int steady = 0;
            for (std::uint64_t b = ret_seen_bits_ & 0xFFFFull; b; b &= b - 1) ++steady;
            if (steady >= 12) ret_window_seen_ = true;
            D3D12_RANGE none{0, 0};
            ret_args_readback_->Unmap(0, &none);
        }
    }
    if (share_diag_pending_[frame_index_] && share_readback_) {
        share_diag_pending_[frame_index_] = false;
        std::uint32_t* v = nullptr;
        D3D12_RANGE range{SIZE_T(frame_index_) * kShareDiagBytes, SIZE_T(frame_index_ + 1) * kShareDiagBytes};
        if (SUCCEEDED(share_readback_->Map(0, &range, reinterpret_cast<void**>(&v)))) {
            const std::uint32_t* p = v + frame_index_ * (kShareDiagBytes / 4);
            ShareDiag d = share_diag_meta_[frame_index_];
            for (int b = 0; b < 12; ++b) { std::memcpy(&d.band_a[b], &p[12 + b], 4); std::memcpy(&d.band_b[b], &p[36 + b], 4); }
            for (int k = 0; k < 12; ++k) d.v[k] = static_cast<std::int32_t>(p[48 + k]);
            if (share_diags_.size() < 600) share_diags_.push_back(d);
            D3D12_RANGE none{0, 0};
            share_readback_->Unmap(0, &none);
        }
    }
    // The game frame's passes recorded in this slot last time (see pass_stamp).
    if (pass_count_[frame_index_] > 1 && pass_readback_ && frame_values_[frame_index_]) {
        std::uint64_t* t = nullptr;
        D3D12_RANGE pr{SIZE_T(frame_index_) * kPassStamps * 8, SIZE_T(frame_index_ + 1) * kPassStamps * 8};
        if (SUCCEEDED(pass_readback_->Map(0, &pr, reinterpret_cast<void**>(&t)))) {
            const std::uint64_t* s = t + frame_index_ * kPassStamps;
            bool ordered = true;
            for (int k = 1; k < pass_count_[frame_index_]; ++k) ordered = ordered && s[k] >= s[k - 1];
            if (ordered) {
                // (a warp's time counted only from its own start: kPassWarpStart's is the gap before it)
                for (int k = 1; k < pass_count_[frame_index_]; ++k)
                    if (pass_ids_[frame_index_][k] != kPassWarpStart && pass_ids_[frame_index_][k] != kPassPiece)
                        pass_times_.ms[pass_ids_[frame_index_][k]] += double(s[k] - s[k - 1]) * 1000.0 / double(timestamp_frequency_);
                for (int k = 0; k < pass_count_[frame_index_]; ++k) {
                    pass_times_.frames += pass_ids_[frame_index_][k] == kPassStart;
                    pass_times_.warps += pass_ids_[frame_index_][k] == kPassWarpStart;
                }
            }
            D3D12_RANGE none{0, 0};
            pass_readback_->Unmap(0, &none);
        }
    }
    pass_count_[frame_index_] = 0;
    reset_allocator(frame_values_[frame_index_]);
    list_->Reset(allocators_[frame_index_].Get(), nullptr);
    if (timestamps_) list_->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * 2);
    stages_marked_ = 0;
    stage_valid_[frame_index_] = false;
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    reading_.clear();
    return list_.Get();
}

void Renderer::convert(ID3D12Resource* source, DXGI_FORMAT source_format, int slot, int kind, PrivateId target,
                       std::uint32_t w, std::uint32_t h, std::uint32_t source_w, std::uint32_t source_h) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = srv_format(source_format);
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    // (a one-channel UI layer is the coverage of the game's HUD layer, as the add-on hands it over: read as (0, 0, 0, a) -
    // unless it is kept one-channel, see set_x_srv)
    if (kind == kUi && source_format == DXGI_FORMAT_R8_UNORM && private_[target].format != DXGI_FORMAT_R8_UNORM)
        sv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0);
    // (kNoMotion: the motion search's target not drawn this frame - a menu: any picture, read as none)
    if (kind == kMotion && motion_channels_ == kNoMotion)
        sv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);
    // (motion the search found in other channels than the first two - RE2's G-buffer target, its second and third: read as an ordinary pair)
    else if (kind == kMotion && motion_channels_)
        sv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
            (motion_channels_ & 255) - 1, ((motion_channels_ >> 8) & 255) - 1,
            D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);
    sv.Texture2D.MipLevels = 1;
    const UINT index = kSrcSrv + slot * kTexCount + kind;
    if (srv_resource_[index] != source || (kind == kMotion && motion_channels_ != srv_motion_channels_)) {
        // A frame still in flight may read this descriptor: only rewrite it once the GPU is idle.
        if (srv_resource_[index]) wait_idle();
        device_->CreateShaderResourceView(source, &sv, cpu(note_desc(index, source)));
        srv_resource_[index] = source;
        if (kind == kMotion) srv_motion_channels_ = motion_channels_;
    }
    auto& p = private_[target];
    seam_write(target);
    transition(p, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list_->SetPipelineState(target == kPDepth ? cs_depth_.Get() : cs_color_.Get());
    list_->SetComputeRootSignature(root_.Get());
    const bool resample = target != kPDepth && source_w && source_h && (source_w != w || source_h != h);
    const std::uint32_t constants[4] = {w, h, resample ? source_w : 0u, resample ? source_h : 0u};
    list_->SetComputeRoot32BitConstants(0, 4, constants, 0);
    list_->SetComputeRootDescriptorTable(1, table(index, 1));
    list_->SetComputeRootDescriptorTable(2, table(kPrivUav + target, 1));
    g_profile.before(device_.Get(), list_.Get());
    list_->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    g_profile.after(list_.Get(), target == kPDepth ? cs_depth_.Get() : cs_color_.Get());
    transition(p, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

int Renderer::estimate_motion(DXGI_FORMAT colour, bool write_motion, const PartialMotion* game, PrivateId from) {
    const UINT W = private_[kPDepth].width, H = private_[kPDepth].height;
    const UINT w0 = std::max(1u, W / 2), h0 = std::max(1u, H / 2);  // level 0: half the render grid
    constexpr UINT kLevels = 5;
    auto level_w = [&](UINT k) { return std::max(1u, w0 >> k); };
    auto level_h = [&](UINT k) { return std::max(1u, h0 >> k); };
    const UINT aw = w0 + level_w(1), ah = h0;  // the pyramid in one texture (see cs_flow_luma)
    const bool same = private_[kPLumaA].texture && private_[kPLumaA].width == aw && private_[kPLumaA].height == ah;
    if (!ensure_private(kPLumaA, aw, ah, DXGI_FORMAT_R16_FLOAT) || !ensure_private(kPLumaB, aw, ah, DXGI_FORMAT_R16_FLOAT) ||
        !ensure_private(kPFeat, aw, ah, DXGI_FORMAT_R16G16B16A16_FLOAT) || !ensure_private(kPFlowA, aw, ah + 8, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !ensure_private(kPFlowB, aw, ah + 8, DXGI_FORMAT_R16G16B16A16_FLOAT)) return -1;  // (+8: room for the fill's smallest levels)
    if (!same) flow_previous_ = false;
    // (the picture read changed - the HUD-less one came or went: the frame before in the other is no previous picture, a grade or
    // post-processing step between the two would read as motion)
    if (from != flow_from_) { flow_previous_ = false; flow_from_ = from; }
    const bool had_previous = flow_previous_;
    const PrivateId now = flow_luma_ ? kPLumaA : kPLumaB, before = flow_luma_ ? kPLumaB : kPLumaA;  // (flow_luma_: which one holds the previous frame)
    XConstants c{};
    c.grid[0] = w0; c.grid[1] = h0;
    c.out_size[0] = private_[kPBackbuffer].width; c.out_size[1] = private_[kPBackbuffer].height;
    c.mv_size[0] = W; c.mv_size[1] = H;
    c.threshold = 1.5f;
    const std::uint32_t tone = colour == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1u : 0u;
    auto table = [&](FlowTable t, PrivateId s0, PrivateId s1, PrivateId s2, PrivateId out) {
        const UINT base = kXFlow + t * 8;
        set_x_srv(base + 0, s0); set_x_srv(base + 1, s1); set_x_srv(base + 2, s2);
        for (UINT i = 3; i < kXSrvCount; ++i) set_x_srv(base + i, s0);
        set_x_uav(base + 6, out); set_x_uav(base + 7, out);
        return base;
    };
    auto run = [&](ID3D12PipelineState* pso, UINT base, PrivateId out, UINT w, UINT h) {
        transition(private_[out], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(pso, &c, base, base + 6, (w + 7) / 8, (h + 7) / 8);
        transition(private_[out], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    };
    // This frame's brightness pyramid and gradients.
    c.flags = tone;
    if (flow_stamps_) pass_stamp(kPassFlowStart);
    {  // (one 16x16 group per pixel of level 4, see cs_flow_luma)
        const UINT base = table(kFlowLuma, from, from, from, now);
        transition(private_[now], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_flow_luma_.Get(), &c, base, base + 6, (w0 + 15) / 16, (h0 + 15) / 16);
        transition(private_[now], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    c.flags = 0;
    run(cs_flow_feat_.Get(), table(kFlowFeat, now, now, now, kPFeat), kPFeat, aw, ah);
    if (flow_stamps_) pass_stamp(kPassFlowPyramid);
    const UINT motion = table(kFlowMotion, kPFeat, before, kPFlowA, kPMotion);  // (the filled displacements end in A)
    if (flow_previous_) {
        const UINT lk_ab = table(kFlowLkAB, kPFeat, before, kPFlowA, kPFlowB), lk_ba = table(kFlowLkBA, kPFeat, before, kPFlowB, kPFlowA);
        const UINT med_ab = table(kFlowMedianAB, kPFeat, before, kPFlowA, kPFlowB), med_ba = table(kFlowMedianBA, kPFeat, before, kPFlowB, kPFlowA);
        bool in_a = true;  // which texture holds the displacements so far
        auto step = [&](ID3D12PipelineState* pso, UINT k) {
            run(pso, pso == cs_flow_median_.Get() ? (in_a ? med_ab : med_ba) : (in_a ? lk_ab : lk_ba), in_a ? kPFlowB : kPFlowA, level_w(k), level_h(k));
            in_a = !in_a;
        };
        // Coarsest level: whole-pixel search, then the refinements; every level ends with a median.
        c.rect[0] = kLevels - 1; c.rect[1] = 0; c.rect[2] = 12;
        {  // (a group per pixel - see cs_flow_search_par)
            const UINT base = table(kFlowSearch, kPFeat, before, kPFeat, kPFlowA);
            transition(private_[kPFlowA], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            x_dispatch(cs_flow_search_par_.Get(), &c, base, base + 6, level_w(kLevels - 1), level_h(kLevels - 1));
            transition(private_[kPFlowA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        step(cs_flow_median_.Get(), kLevels - 1);
        static constexpr int kRefinements[kLevels] = {1, 2, 3, 3, 4};
        // (development: FW_FLOW_REFINE=a,b,c,d,e - the refinements per level, finest first)
        static const std::array<int, kLevels> refine = [] {
            std::array<int, kLevels> r{};
            for (UINT i = 0; i < kLevels; ++i) r[i] = kRefinements[i];
            if (const char* e = std::getenv("FW_FLOW_REFINE")) {
                UINT i = 0;
                for (const char* q = e; *q && i < kLevels; ++i) { r[i] = std::atoi(q); while (*q && *q != ',') ++q; if (*q) ++q; }
            }
            return r;
        }();
        // (set_flow_light - the "Progressive work" box: one refinement a level and none after the coarsest level's search -
        // 4 instead of 13: EDF6 seq_1 error 0.02068 -> 0.02072, false edges 0.00253 -> 0.00252, the estimate 0.953 -> 0.836 ms a
        // game frame. Every level keeps at least one: a level left out passes the frame before's values on to the next -
        // 1,0,1,0,1 scored better on the clip, by accident)
        static constexpr int kLightRefinements[kLevels] = {1, 1, 1, 1, 0};
        for (int k = kLevels - 1; k >= 0; --k) {
            c.rect[0] = static_cast<std::uint32_t>(k);
            if (k < flow_stop_) {  // (development, set_flow_stop: taken up from the coarser level, not refined)
                c.rect[1] = 1u; c.flags = 32u;
                step(cs_flow_lk_.Get(), static_cast<UINT>(k));
                c.rect[1] = 0; c.flags = 0;
                continue;
            }
            const int count = std::getenv("FW_FLOW_REFINE") || !flow_light_ ? refine[k] : kLightRefinements[k];
            for (int i = 0; i < count; ++i) {
                c.rect[1] = (i == 0 && k != int(kLevels) - 1) ? 1u : 0u;  // from the coarser level
                step(cs_flow_lk_.Get(), static_cast<UINT>(k));
            }
            c.rect[1] = 0;
            step(cs_flow_median_.Get(), static_cast<UINT>(k));
        }
        // Which displacements are known (always ends in A: 1 + 13 refinements + 5 medians + this = 20 passes) - not under the
        // game's HUD layer when it gives one this frame (flag 4, see fl_under_hud).
        c.rect[0] = 0; c.rect[1] = 0; c.flags = 2;
        flow_ui_masked_ = flow_ui_ && !flow_ui_off_ && private_[kPUi].texture && private_[kPUi].width == private_[kPBackbuffer].width &&
                          private_[kPUi].height == private_[kPBackbuffer].height;
        if (flow_ui_masked_) {
            c.flags |= 4u | (private_[kPUi].format == DXGI_FORMAT_R8_UNORM ? 8u : 0u);
            set_x_srv(lk_ab + 3, kPUi); set_x_srv(lk_ba + 3, kPUi);
        }
        // (other refinement counts - FW_FLOW_REFINE: an even number of them leaves the displacements in A; this step and the
        // fills after it expect them in B - copied over. The default's 13 never needs it)
        if (in_a) {
            transition(private_[kPFlowA], D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(private_[kPFlowB], D3D12_RESOURCE_STATE_COPY_DEST);
            list_->CopyResource(private_[kPFlowB].texture.Get(), private_[kPFlowA].texture.Get());
            transition(private_[kPFlowA], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[kPFlowB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            in_a = false;
        }
        step(cs_flow_lk_.Get(), 0);
        c.flags = 0;
        if (flow_stamps_) pass_stamp(kPassFlowSolve);
        // Filling in what is not known (see cs_flow_fill). A level's own displacements are in one texture
        // for even levels and in the other for odd ones; the filled level j is written into the texture
        // level j is not in, where the filled level j + 1 it needs also went. So every pass reads one
        // texture and writes the other, and level 0 ends own and confident in B, for the camera estimate,
        // and filled in A, for the motion texture.
        const UINT fill_ab = table(kFlowFillAB, kPFeat, before, kPFlowA, kPFlowB), fill_ba = table(kFlowFillBA, kPFeat, before, kPFlowB, kPFlowA);
        auto fill = [&](UINT level, UINT mode, bool from_a) {
            c.rect[0] = level; c.rect[1] = mode;
            run(cs_flow_fill_.Get(), from_a ? fill_ab : fill_ba, from_a ? kPFlowB : kPFlowA, level_w(level), level_h(level));
        };
        constexpr UINT kTop = 8;  // (an even level, a few pixels large: it ends in the texture level 0 is in)
        for (UINT j = 1; j <= kTop; ++j) fill(j, 0, (j - 1) % 2 == 0);
        // Level 0 again, in B, without what would have come from outside the previous picture; from here on
        // B holds the even levels and the confident displacements the camera is estimated from.
        c.rect[2] = kTop;
        fill(0, 3, true);
        for (UINT j = 1; j <= kTop; ++j) fill(j, 0, (j - 1) % 2 == 1);
        fill(kTop, 1, false);
        for (int j = int(kTop) - 1; j >= 0; --j) fill(static_cast<UINT>(j), 2, j % 2 == 1);
        if (flow_stamps_) pass_stamp(kPassFlowFill);
        c.rect[0] = 0; c.rect[1] = 0;
    } else {
        // No previous frame: no motion, nothing known (a search that reaches nowhere writes zeros).
        c.rect[0] = 0; c.rect[1] = 0; c.rect[2] = 0;
        run(cs_flow_search_.Get(), table(kFlowSearch, kPFeat, before, kPFeat, kPFlowA), kPFlowA, w0, h0);
        run(cs_flow_search_.Get(), table(kFlowFillAB, kPFeat, before, kPFeat, kPFlowB), kPFlowB, w0, h0);
        c.flags = 4;
    }
    if (write_motion && game) {
        // (the game's vectors where it drew them, this where it did not - see cs_flow_motion's flag 16)
        c.flags |= 16;
        c.clip_to_prev[0] = game->clear[0]; c.clip_to_prev[1] = game->clear[1];
        c.mv_scale[0] = game->scale[0]; c.mv_scale[1] = game->scale[1];
        set_x_srv(motion + 3, kPMotionGame);
        set_x_uav(motion + 7, kPFlowB);
        transition(private_[kPFlowB], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        run(cs_flow_motion_.Get(), motion, kPMotion, W, H);
        transition(private_[kPFlowB], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    } else if (write_motion) run(cs_flow_motion_.Get(), motion, kPMotion, W, H);
    if (flow_stamps_) pass_stamp(kPassFlowOut);
    flow_luma_ ^= 1;
    flow_previous_ = true;
    return had_previous ? 1 : 0;
}

void Renderer::score_hud_probe(const IngestedSource& src, const float clip_to_prev_clip[16], bool camera_cut) {
    const std::uint32_t cand = src.has_probe ? src.hud_candidate : 0;
    const auto& depth = private_[kPDepth];
    if (!cand || !private_[kPProbe].texture || !depth.texture || !probe_sums_) { probe_prev_ = 0; return; }
    const UINT ow = private_[kPProbe].width, oh = private_[kPProbe].height, tw = (ow + 15) / 16, th = (oh + 15) / 16;
    if (!ensure_private(kPProbeTilesA, tw, th, DXGI_FORMAT_R16_FLOAT) || !ensure_private(kPProbeTilesB, tw, th, DXGI_FORMAT_R16_FLOAT)) {
        probe_prev_ = 0;
        return;
    }
    const PrivateId now = probe_flip_ ? kPProbeTilesA : kPProbeTilesB, prev = probe_flip_ ? kPProbeTilesB : kPProbeTilesA;
    XConstants c{};
    std::memcpy(c.clip_to_prev, clip_to_prev_clip, sizeof(c.clip_to_prev));
    const UINT w = depth.width, h = depth.height;
    const Rect2 r = src.depth_rect.w ? src.depth_rect : Rect2{0, 0, w, h};
    c.rect[0] = r.x; c.rect[1] = r.y; c.rect[2] = std::min(r.w, w - r.x); c.rect[3] = std::min(r.h, h - r.y);
    c.grid[0] = w; c.grid[1] = h;
    c.mv_size[0] = tw; c.mv_size[1] = th;
    c.out_size[0] = ow; c.out_size[1] = oh;
    for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXProbeTilesSrv + i, kPProbe);
    set_x_uav(kXProbeTilesUav + 0, now); set_x_uav(kXProbeTilesUav + 1, now);
    transition(private_[now], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    x_dispatch(cs_probe_tiles_.Get(), &c, kXProbeTilesSrv, kXProbeTilesUav, (tw + 7) / 8, (th + 7) / 8);
    transition(private_[now], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (probe_prev_ == cand && private_[prev].texture) {
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXProbeScoreSrv + i, kPDepth);
        set_x_srv(kXProbeScoreSrv + 0, now);
        set_x_srv(kXProbeScoreSrv + 1, prev);
        set_x_srv(kXProbeScoreSrv + 2, kPDepth);
        // (the HUD the detection has confirmed - the map it learned itself, the combined detection's or, in a game without the
        // upscaler's output, the plain detection's (EDF6); never a HUD map taken from elsewhere - to see how much of it the
        // candidate holds; see cs_probe_score and hud_ref_)
        const PrivateId ref_map = hud_ref_ == 1 ? kPHudLearned : kPHudScore;
        const bool ref = hud_ref_ != 0 && private_[ref_map].texture != nullptr;
        if (ref && hud_ref_ != probe_ref_kind_) {  // (the other detection's map now: its size measured afresh)
            if (probe_ref_kind_) hud_rules_.reference_reset();
            probe_ref_kind_ = hud_ref_;
        }
        if (ref) {
            transition(private_[ref_map], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            set_x_srv(kXProbeScoreSrv + 3, ref_map);
            c.flags |= 1u;
        }
        // (the point in use: its usual tiles - started over for a new point)
        const bool locked = src.hud_learned == 1;
        const bool foot_new = !private_[kPProbeFoot].texture || private_[kPProbeFoot].width != tw || private_[kPProbeFoot].height != th;
        const bool foot = locked && ensure_private(kPProbeFoot, tw, th, DXGI_FORMAT_R32_FLOAT);
        if (foot) {
            c.flags |= 2u;
            if (probe_foot_cand_ != cand || foot_new) { c.flags |= 4u; probe_foot_cand_ = cand; }
            set_x_uav(kXProbeScoreUav + 0, kPProbeFoot);
            transition(private_[kPProbeFoot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.Buffer.NumElements = 16; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        if (!foot) {  // (u0 is a texture in the shader: a null one when no point is in use)
            D3D12_UNORDERED_ACCESS_VIEW_DESC none{};
            none.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; none.Format = DXGI_FORMAT_R32_FLOAT;
            device_->CreateUnorderedAccessView(nullptr, nullptr, &none, cpu(note_desc(kXProbeScoreUav + 0, nullptr)));
        }
        device_->CreateUnorderedAccessView(probe_sums_.Get(), nullptr, &raw, cpu(note_desc(kXProbeScoreUav + 1, probe_sums_.Get())));
        D3D12_RESOURCE_BARRIER sums{}; sums.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; sums.UAV.pResource = probe_sums_.Get();
        x_dispatch(cs_probe_clear_.Get(), &c, kXProbeScoreSrv, kXProbeScoreUav, 1, 1);
        list_->ResourceBarrier(1, &sums);
        x_dispatch(cs_probe_score_.Get(), &c, kXProbeScoreSrv, kXProbeScoreUav, (tw + 7) / 8, (th + 7) / 8);
        auto to_copy = transition_barrier(probe_sums_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list_->ResourceBarrier(1, &to_copy);
        list_->CopyBufferRegion(probe_readback_.Get(), UINT64(frame_index_) * 64, probe_sums_.Get(), 0, 64);
        if (foot) transition(private_[kPProbeFoot], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
        list_->ResourceBarrier(1, &to_copy);
        probe_pending_[frame_index_] = true;
        probe_pending_cand_[frame_index_] = cand;
        probe_pending_locked_[frame_index_] = locked;
        probe_pending_ref_[frame_index_] = ref;
        probe_pending_cut_[frame_index_] = camera_cut;
        probe_pending_tiles_[frame_index_] = tw * th;
        probe_pending_seq_[frame_index_] = intake_seq_;
    }
    probe_prev_ = cand;
    probe_flip_ = !probe_flip_;
}

// The pick, the checks of the point in use and the points set aside: hud_learn_rules.hpp.
// HUD learning: each probed frame goes to the rules (hud_learn_rules.hpp) with the HUD detection's verdict on the same
// game frame - whether it learned from it (then its map is the reference), had enough telling pixels, or held it back as a
// repeated picture. The verdict is read back from its own slot, possibly later than the probe: the probe waits for it, and
// goes without one (nothing learned, nothing repeated) once a later frame's verdict is in or 8 game frames have passed (the
// detection did not run on it).
void Renderer::drain_probes() {
    probe_pairing_.drain(intake_seq_, [&](const fw::hudlearn::Pairing::Wait& w) {
        const fw::hudlearn::ProbeFrame& f = w.f;
        hud_rules_.add(f);
        if (probe_csv_)
            std::fprintf(probe_csv_, "%llu,%08x,%d,%.5f,%.2f,%.2f,%.2f,%.2f,%d,%d,%u,%u,%u,%.3f,%d,%08x,%08x,%lld,%u,%u,%.0f,%d,%d\n",
                         static_cast<unsigned long long>(probe_csv_row_), f.cand, f.locked ? 1 : 0, f.area, f.same_min, f.same_max,
                         f.world_min, f.world_max, f.ref_possible ? 1 : 0, f.ref ? 1 : 0, w.raw[5], w.raw[6], w.raw[7], f.kept,
                         f.repeated ? 1 : 0, hud_rules_.fail(), hud_rules_.pick(), static_cast<long long>(w.qpc), w.raw[8], w.raw[9], f.tiles,
                         f.cut ? 1 : 0, f.detect_telling ? 1 : 0);
        ++probe_csv_row_;
    });
}

void Renderer::hud_learn_forget() {
    hud_rules_ = fw::hudlearn::Rules{};
    probe_pairing_.clear();
    probe_foot_cand_ = 0;
    probe_prev_ = 0;
    // (the game's HUD layer: its check and trust, what was measured of its colour and blend space - readbacks still on their way
    // ignored, they hold frames from before)
    reset_layer_trust();
    for (int i = 0; i < kRing; ++i) layer_pending_[i] = seam_pending_[i] = false;
    seam_stored_ = seam_linear_ = 0; layer_raw_ = layer_enc_ = 0; layer_opaque_ = 0;
    layer_fit_frames_ = layer_misfit_frames_ = 0; layer_fits_ = false; blend_linear_ = layer_linear_ = false;
    layer_full_ = false; layer_learned_ = false;
    // (the detected HUD: score and learned map cleared at the next frame)
    reset_hud_detection();
}

std::uint32_t Renderer::hud_learn_pick() const { return hud_rules_.pick(); }

std::string Renderer::hud_learn_report() const {
    std::string out;
    char item[256];
    if (const std::uint32_t pick = hud_rules_.pick()) { std::snprintf(item, sizeof(item), "pick %08x | ", pick); out += item; }
    else out += "no pick yet | ";
    if (!hud_rules_.unstable().empty()) {
        out += "set aside (their HUD changes from frame to frame):";
        for (const std::uint32_t id : hud_rules_.unstable()) { std::snprintf(item, sizeof(item), " %08x", id); out += item; }
        out += " | ";
    }
    if (const std::uint32_t locked = hud_rules_.locked()) {
        const auto& in = hud_rules_.in_use();
        std::snprintf(item, sizeof(item), "in use %08x: stays on the screen %.2f, moves with the scenery %.2f (%u) | ", locked, in.same, in.world, in.n);
        out += item;
    }
    for (const auto& [cand, sc] : hud_rules_.scores()) {
        bool by_ref = false;
        const bool holds = hud_rules_.holds_hud(sc, by_ref);
        std::snprintf(item, sizeof(item), "%s%08x: %u frames, differs on %.1f%%, stays on the screen %.2f, moves with the scenery %.2f (%u scored), "
                      "holds %.0f%% of the confirmed HUD (%.0f%% of it beyond, %u frames compared)%s",
                      out.empty() ? "" : " | ", cand, sc.frames, sc.frames ? 100.0 * sc.area / sc.frames : 0.0,
                      sc.same_max > 0 ? sc.same_min / sc.same_max : 0.0, sc.world_max > 0 ? sc.world_min / sc.world_max : 0.0, sc.scored,
                      sc.hud_tiles > 0 ? 100.0 * sc.covered / sc.hud_tiles : 0.0, 100.0 * fw::hudlearn::Rules::tightness(sc), sc.ref_frames,
                      holds ? "" : by_ref ? " - holds too little of it" : " - waiting for the detection");
        out += item;
    }
    return out;
}

bool Renderer::picture_motion() {
    if (!private_[kPDepth].texture || !private_[kPBackbuffer].texture) return false;
    return estimate_motion(private_[kPBackbuffer].format, false) > 0;
}

// The two frames blended, one queue: the frame about to be replaced kept - its picture, as the warp read it, and its cs_to_prev -
// before this frame's intake writes over them. (With split queues the other set holds it: read in place, see own_warp.)
void Renderer::keep_previous_frame() {
    info_prev_ = SetInfo{};
    prev_colour_ = kPCount;
    if (split_ || !objects_blend_ || info_p_.serial == 0 || info_p_.to_prev != info_p_.serial) return;
    const PrivateId ids[2][2] = {{warp_colour_, kPPrevCol}, {kPToPrev, kPPrevTo}};
    for (const auto& k : ids)
        if (!private_[k[0]].texture || !ensure_private(k[1], private_[k[0]].width, private_[k[0]].height, private_[k[0]].format)) return;
    for (const auto& k : ids) {
        transition(private_[k[0]], D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(private_[k[1]], D3D12_RESOURCE_STATE_COPY_DEST);
        list_->CopyResource(private_[k[1]].texture.Get(), private_[k[0]].texture.Get());
        transition(private_[k[0]], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[k[1]], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    info_prev_ = info_p_;
    prev_colour_ = warp_colour_;
}

IngestedSource Renderer::ingest(const Shared& shared, int slot, const std::function<void(const IngestedSource&)>& after_depth) {
    // (see swap_shown. With split queues the intake writes the other set and the shown frame stays as it is until the swap, which
    // counts it: counted here too, each refresh before the swap rebuilt the continuous warp's picks and reaches - eight passes -
    // from the same depth)
    if (!split_) ++shown_serial_;
    ++intake_seq_;  // (a game frame: its probe and its HUD detection paired by this - see drain_probes)
    if (!(split_ && three_sets_)) back_valid_ = false;  // (three_sets_: the frame before is in back_, which the intake does not write)  // (the set written from here on no longer holds the frame before whole - see own_warp)
    IngestedSource out;
    const auto& m = shared.slots[slot];
    const auto& bb = m.tex[kBackbuffer];
    if (!bb.valid || !fence_game_) return out;
    ID3D12Resource* sources[kTexCount]{};
    for (int k = 0; k < kTexCount; ++k)
        if (m.tex[k].valid) sources[k] = shared_texture(slot, k, m.tex[k].generation);
    if (!sources[kBackbuffer]) return out;
    {  // (the textures every frame is written into made first: one that could not be - the GPU's memory full - leaves this frame out,
       // the last one stays shown. Found missing halfway, its barriers and passes went to a texture that was not there)
        const DXGI_FORMAT c0 = colour_format(static_cast<DXGI_FORMAT>(bb.format));
        const auto& d0 = m.tex[kDepth];
        const ID3D12Resource* colour_before = private_[kPBackbuffer].texture.Get();
        if (!ensure_private(kPBackbuffer, bb.width, bb.height, c0) || !ensure_private(kPOutput, bb.width, bb.height, c0) ||
            (sources[kDepth] && (!ensure_private(kPDepth, d0.width, d0.height, DXGI_FORMAT_R32_FLOAT) ||
                                 !ensure_private(kPMotion, d0.width, d0.height, DXGI_FORMAT_R16G16_FLOAT)))) {
            ++intakes_unallocated_;
            return out;
        }
        // (made anew - a new size or format: the frame before's copy - keep_previous_frame, next - would be of the empty new one)
        colour_remade_ = private_[kPBackbuffer].texture.Get() != colour_before;
    }
    pending_game_waits_[context_] = std::max(pending_game_waits_[context_], m.fence_value);

    // Shared textures live in COMMON between the two devices' queues.
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    for (auto* r : sources)
        if (r) { barriers.push_back(transition_barrier(r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)); reading_.push_back(r); }
    list_->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
    mark_stage();  // shared textures made readable
    keep_previous_frame();
    info_p_.serial = ++ingest_serial_;
    {  // (the two frames blended only over the same rendered area and without a camera cut between them: the frame before's
       // map is read at this frame's area - a dynamic resolution change inside the same textures read it a third off)
        const auto& d = m.tex[kDepth];
        const std::array<std::uint32_t, 6> area = {d.ext_x, d.ext_y, d.ext_w, d.ext_h, d.width, d.height};
        info_p_.consecutive = frames_consecutive_ && !m.camera.reset && area == consecutive_area_ && !colour_remade_;
        consecutive_area_ = area;
    }

    const DXGI_FORMAT colour = colour_format(static_cast<DXGI_FORMAT>(bb.format));
    // The game's picture (and the copy of the previous one the HUD detection compares it with).
    // The HUD-less picture, once a frame: taken before the motion estimate where there is one, which then reads it - with no HUD in it
    // a still subtitle or crosshair does not vote for no motion over the scenery moving behind it
    bool hudless_taken = false, hudless_tried = false;
    auto take_hudless = [&]() {
        if (hudless_tried) return hudless_taken;
        hudless_tried = true;
        const auto& h = m.tex[kHudless];
        if (sources[kHudless] && h.width == bb.width && h.height == bb.height &&
            ensure_private(kPHudless, bb.width, bb.height, colour_format(static_cast<DXGI_FORMAT>(h.format)))) {
            convert(sources[kHudless], static_cast<DXGI_FORMAT>(h.format), slot, kHudless, kPHudless, bb.width, bb.height);
            hudless_taken = true;
        }
        return hudless_taken;
    };
    bool colour_taken = false;  // (once: the estimate takes it first, and may then fail - see estimate_motion's -1)
    auto take_colour = [&]() {
    if (colour_taken) return;
    colour_taken = true;
    ensure_private(kPBackbuffer, bb.width, bb.height, colour);
    ensure_private(kPOutput, bb.width, bb.height, colour);  // the warped frame: the same values as the game's
    if (keep_previous_ && ingested_ && split_) {
        // Split queues: the previous frame is the shown one - read in place (both queues only read it).
        const PrivateId from = last_had_hudless_ ? kPHudless : kPBackbuffer;
        if (front_[from].texture) {
            private_[kPPrevious] = front_[from];
            previous_valid_ = true;
            previous_from_hudless_ = last_had_hudless_;
        }
    } else if (keep_previous_ && ingested_) {
        const PrivateId from = last_had_hudless_ ? kPHudless : kPBackbuffer;
        if (private_[from].texture && ensure_private(kPPrevious, private_[from].width, private_[from].height, private_[from].format)) {
            transition(private_[from], D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(private_[kPPrevious], D3D12_RESOURCE_STATE_COPY_DEST);
            list_->CopyResource(private_[kPPrevious].texture.Get(), private_[from].texture.Get());
            transition(private_[from], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(private_[kPPrevious], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            previous_valid_ = true;
            previous_from_hudless_ = last_had_hudless_;
        }
    }
    convert(sources[kBackbuffer], static_cast<DXGI_FORMAT>(bb.format), slot, kBackbuffer, kPBackbuffer, bb.width, bb.height);
    };

    const auto& dp = m.tex[kDepth];
    // Depth without motion vectors, and no camera from the game (ReShade's depth, no DLSS or FSR): the
    // motion is estimated from the picture, which is then taken first.
    const bool estimate = sources[kDepth] && !sources[kMotion] && m.camera.estimated != 0;
    own_motion_ = false;
    partial_motion_ = false;
    // (the coverage of the game's HUD layer, as the add-on hands it over, stays one channel: 8 MB at 4K instead of 64. Before
    // the motion estimate, which leaves out what it covers - see fl_under_hud)
    const auto& ui = m.tex[kUi];
    // (a coverage alone kept one channel, a colour layer in 8 bits as it comes - the add-on's - else half floats)
    const DXGI_FORMAT ui_source = static_cast<DXGI_FORMAT>(ui.format);
    const DXGI_FORMAT ui_format = ui_source == DXGI_FORMAT_R8_UNORM ? DXGI_FORMAT_R8_UNORM
                                  : ui_source == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
    // (set_ui_tag_hdr_skip, on by default since 2026-11-29: an 8-bit UI layer on an HDR picture - RE Requiem with DLSS frame generation in HDR tags
    // its UI in SDR values (white 0.72 stored) while it lays it at 0.54 in PQ: laid as stored, the menu came out far too bright,
    // capture 5. With a HUD-less picture beside it the layer is taken from that one and the frame instead - cs_hudless_ui,
    // exact in the frame's own encoding)
    const DXGI_FORMAT bb_srv = srv_format(static_cast<DXGI_FORMAT>(bb.format)), ui_srv = srv_format(ui_source);
    const bool hdr_picture = bb_srv == DXGI_FORMAT_R10G10B10A2_UNORM || bb_srv == DXGI_FORMAT_R16G16B16A16_FLOAT;
    const bool ui_8bit = ui_srv == DXGI_FORMAT_R8G8B8A8_UNORM || ui_srv == DXGI_FORMAT_B8G8R8A8_UNORM;
    const bool hudless_beside = sources[kHudless] && m.tex[kHudless].width == bb.width && m.tex[kHudless].height == bb.height;
    const bool ui_skipped = ui_tag_hdr_skip_ && hdr_picture && ui_8bit && hudless_beside;
    if (sources[kUi] && !ui_skipped && ui.width == bb.width && ui.height == bb.height && ensure_private(kPUi, bb.width, bb.height, ui_format)) {
        convert(sources[kUi], static_cast<DXGI_FORMAT>(ui.format), slot, kUi, kPUi, bb.width, bb.height);
        out.has_ui = true;
    }
    flow_ui_ = out.has_ui && !(sources[kHudless] && m.tex[kHudless].width == bb.width && m.tex[kHudless].height == bb.height);  // (with a HUD-less picture the estimate reads that one: no HUD in it - see take_hudless)
    flow_ui_masked_ = false;
    if (sources[kDepth]) {
        ensure_private(kPDepth, dp.width, dp.height, DXGI_FORMAT_R32_FLOAT);
        ensure_private(kPMotion, dp.width, dp.height, DXGI_FORMAT_R16G16_FLOAT);
        convert(sources[kDepth], static_cast<DXGI_FORMAT>(dp.format), slot, kDepth, kPDepth, dp.width, dp.height);
        // (StencilMask=1, development: the game's stencil, on the depth's grid - see stencil_character)
        const auto& st = m.tex[kStencil];
        sten_ingested_ = false;
        if (sources[kStencil] && st.width == dp.width && st.height == dp.height && ensure_private(kPStencil, dp.width, dp.height, DXGI_FORMAT_R8_UNORM)) {
            convert(sources[kStencil], static_cast<DXGI_FORMAT>(st.format), slot, kStencil, kPStencil, dp.width, dp.height);
            out.has_stencil = true;
            sten_ingested_ = true;
        }
        const auto& mv = m.tex[kMotion];
        motion_channels_ = m.motion_channels;
        if (sources[kMotion] && shared.motion_partial && ensure_private(kPMotionGame, dp.width, dp.height, DXGI_FORMAT_R16G16_FLOAT)) {
            // The game's vectors only on what moves on its own (motion_search.hpp): the rest, the scenery, from the picture - XPAR's own estimate, as
            // for a game without any. (Its TAA takes the scenery's motion from depth and its camera)
            convert(sources[kMotion], static_cast<DXGI_FORMAT>(mv.format), slot, kMotion, kPMotionGame, dp.width, dp.height, mv.width, mv.height);
            take_colour();
            const PartialMotion game{{shared.motion_clear_x, shared.motion_clear_y}, {shared.motion_scale_x, shared.motion_scale_y}};
            const bool clean = take_hudless();
            if (estimate_motion(clean ? private_[kPHudless].format : colour, true, &game, clean ? kPHudless : kPBackbuffer) >= 0) {
                out.has_motion = true;
                own_motion_ = true;  // (its confidence: what XPAR's own is trusted on, and what the game drew)
                partial_motion_ = true;
                partial_clear_[0] = shared.motion_clear_x; partial_clear_[1] = shared.motion_clear_y;
                last_depth_rect_ = {dp.ext_x, dp.ext_y, dp.ext_w, dp.ext_h};
            }
        } else if (sources[kMotion]) {
            // (motion vectors at another resolution than the depth - output resolution: sampled at the matching
            // positions over the depth's grid, not cropped to its corner)
            if (mv.width != dp.width || mv.height != dp.height)
                convert(sources[kMotion], static_cast<DXGI_FORMAT>(mv.format), slot, kMotion, kPMotion, dp.width, dp.height, mv.width, mv.height);
            else
                convert(sources[kMotion], static_cast<DXGI_FORMAT>(mv.format), slot, kMotion, kPMotion,
                        std::min(mv.width, dp.width), std::min(mv.height, dp.height));
            out.has_motion = true;
        } else if (shared.motion_found) {
            // (found, and not drawn this frame - a menu, a pause: no motion, as the game's own would say, not back to the estimate and everything
            // learned for it: each pause switched the source there and back)
            motion_channels_ = kNoMotion;
            convert(sources[kBackbuffer], static_cast<DXGI_FORMAT>(bb.format), slot, kMotion, kPMotion, dp.width, dp.height);
            out.has_motion = true;
        } else if (estimate) {
            take_colour();
            // (-1: its textures could not be made, nothing written - the frame without motion, not with what was there before)
            const bool clean = take_hudless();
            if (estimate_motion(clean ? private_[kPHudless].format : colour, true, nullptr, clean ? kPHudless : kPBackbuffer) >= 0) {
                out.has_motion = true;
                out.motion_estimated = true;
                own_motion_ = true;
                last_depth_rect_ = {dp.ext_x, dp.ext_y, dp.ext_w, dp.ext_h};
            }
        }
        out.depth_rect = {dp.ext_x, dp.ext_y, dp.ext_w, dp.ext_h};
        out.has_depth = true;
        // (the motion search's candidate, over the depth's grid as the motion: every channel kept - see cs_sample)
        const auto& mp = m.tex[kMotionProbe];
        if (sources[kMotionProbe] && m.motion_candidate && ensure_private(kPMotionProbe, dp.width, dp.height, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
            convert(sources[kMotionProbe], static_cast<DXGI_FORMAT>(mp.format), slot, kMotionProbe, kPMotionProbe, dp.width, dp.height, mp.width, mp.height);
            out.motion_candidate = m.motion_candidate;
        }
    }
    // Depth and motion vectors are recorded first: a caller that needs them on the CPU (camera
    // estimation) can flush here and wait for this small amount of work, before the 4K colour work.
    if (after_depth) after_depth(out);
    mark_stage();

    out.color_w = bb.width; out.color_h = bb.height;
    out.color_rect = {0, 0, bb.width, bb.height};
    take_colour();

    // The HUD-less picture in its own format where that holds its values exactly (colour_format: 8-bit, 10-bit HDR10, R11G11B10
    // as they are; half-float - scRGB - as it is): only its colour is read (cs_hudless_*, the warp, cs_gen_unui, the
    // history). Half-float for every game before 2026-10-20: 64 MB at 4K for an 8-bit picture, twice with split queues.
    if (take_hudless()) out.has_hudless = true;
    // A HUD-less picture without a UI layer: the layer taken from the two (see cs_hudless_ui) - split as a game that sends both
    // A UI layer with its colour and no HUD-less picture: the scenery under it taken out of the frame (cs_layer_unblend), into
    // the HUD-less picture's texture - not reported as one (the HUD stays the layer's, held where it lets too little through)
    // (in the picture's own format where that is 8 or 10 bits: the scenery comes out within range there - cs_layer_unblend's
    // saturate - and in the picture's encoding, so it loses only its rounding, laid back under the layer within a step of
    // the half-float result; half the memory at 4K, 32 MB for the set and as much for the shown one. Half floats for scRGB
    // and the rest)
    const DXGI_FORMAT bf = private_[kPBackbuffer].format;
    const DXGI_FORMAT scene_format = bf == DXGI_FORMAT_R8G8B8A8_UNORM || bf == DXGI_FORMAT_R10G10B10A2_UNORM ? bf : DXGI_FORMAT_R16G16B16A16_FLOAT;  // (colour_format's)
    if (out.has_ui && !out.has_hudless && colour_unblend_ && private_[kPUi].format != DXGI_FORMAT_R8_UNORM && private_[kPBackbuffer].texture &&
        ensure_private(kPHudless, bb.width, bb.height, scene_format)) {
        XConstants u{};
        u.out_size[0] = bb.width; u.out_size[1] = bb.height;
        u.flags = (blend_linear_ ? 1u : 0u) | (layer_linear_ ? 2u : 0u) | (unblend_exact_ ? 4u : 0u);
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXUnblendSrv + i, kPUi);
        set_x_srv(kXUnblendSrv + 0, kPBackbuffer);
        set_x_uav(kXUnblendUav + 0, kPHudless);
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.Buffer.NumElements = 8; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(seam_counts_.Get(), nullptr, &raw, cpu(note_desc(kXUnblendUav + 1, seam_counts_.Get())));
        D3D12_RESOURCE_BARRIER counts{}; counts.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; counts.UAV.pResource = seam_counts_.Get();
        const bool sum = !seam_pending_[frame_index_];
        if (sum) {
            x_dispatch(cs_layer_seam_clear_.Get(), &u, kXUnblendSrv, kXUnblendUav, 1, 1);
            list_->ResourceBarrier(1, &counts);
        }
        transition(private_[kPHudless], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_layer_unblend_.Get(), &u, kXUnblendSrv, kXUnblendUav, (bb.width + 7) / 8, (bb.height + 7) / 8);
        transition(private_[kPHudless], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (sum) {
            auto to_copy = transition_barrier(seam_counts_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list_->ResourceBarrier(1, &to_copy);
            list_->CopyBufferRegion(seam_readback_.Get(), UINT64(frame_index_) * 32, seam_counts_.Get(), 0, 32);
            std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
            list_->ResourceBarrier(1, &to_copy);
            seam_pending_[frame_index_] = true;
        }
        out.scene_derived = layer_fits_;  // (measured above in any case - see layer_fits_)
    }
    // (its coverage kept from the frame before - cs_hudless_ui's flag 1 - only when that one made it, at this size)
    // (in 8 bits when the picture is kept in 8 bits - SDR: its colour, premultiplied, is at most the frame's own value, and
    // laid back over the HUD-less picture it is the frame again within a step of it - half the memory and the warp's reads.
    // HDR - 10-bit PQ, scRGB - in half floats)
    const DXGI_FORMAT synth_format = private_[kPBackbuffer].format == DXGI_FORMAT_R8G8B8A8_UNORM || ui8_force_ ? DXGI_FORMAT_R8G8B8A8_UNORM
                                                                                                             : DXGI_FORMAT_R16G16B16A16_FLOAT;
    // (split queues: the frame before is the shown one - its layer in the shown set; the set written here holds the frame
    // before that one's, so the layer kept from it was two frames old - 2026-11-25, the HUD-less synthetic scene's HUD differed)
    const Private& ui_prev = split_ ? front_[kPUi] : private_[kPUi];
    const bool ui_before = ui_synth_last_ && ui_prev.texture && ui_prev.width == bb.width && ui_prev.height == bb.height &&
                           ui_prev.format == synth_format;
    ui_synth_last_ = false;
    if (out.has_hudless && !out.has_ui && ui_from_hudless_ && private_[kPBackbuffer].texture &&
        ensure_private(kPUi, bb.width, bb.height, synth_format)) {
        XConstants h{};
        h.out_size[0] = bb.width; h.out_size[1] = bb.height;
        // (flag 8: the HUD-less picture in R11G11B10_FLOAT - Cyberpunk in HDR, dev/PLAN_hdr_hudless.md: differences within its
        // rounding are none - see cs_hudless_ui)
        const bool hudless_float = static_cast<DXGI_FORMAT>(m.tex[kHudless].format) == DXGI_FORMAT_R11G11B10_FLOAT;
        h.flags = (ui_before ? 1u : 0u) | (hud_keep_check_ ? 2u : 0u) | (ui_before && split_ ? 4u : 0u) | (hudless_float ? 8u : 0u);
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.Buffer.NumElements = 4; raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        for (UINT i = 0; i < kXSrvCount; ++i) { set_x_srv(kXHudUiSrv + i, kPHudless); set_x_srv(kXHudKeepSrv + i, kPHudless); }
        set_x_srv(kXHudUiSrv + 0, kPBackbuffer); set_x_srv(kXHudKeepSrv + 0, kPBackbuffer);
        if (ui_before && split_) set_x_srv(kXHudUiSrv + 2, kPUi, true);
        set_x_uav(kXHudUiUav + 0, kPUi); set_x_uav(kXHudKeepUav + 0, kPHudless);
        device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, &raw, cpu(note_desc(kXHudUiUav + 1, hud_counts_.Get())));
        device_->CreateUnorderedAccessView(hud_counts_.Get(), nullptr, &raw, cpu(note_desc(kXHudKeepUav + 1, hud_counts_.Get())));
        D3D12_RESOURCE_BARRIER counts{}; counts.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; counts.UAV.pResource = hud_counts_.Get();
        h.threshold = 3.0f / 255.0f;  // (the count: as cs_hudless_score's)
        x_dispatch(cs_hudless_clear_.Get(), &h, kXHudUiSrv, kXHudUiUav, 1, 1);
        list_->ResourceBarrier(1, &counts);
        x_dispatch(cs_hudless_count_.Get(), &h, kXHudUiSrv, kXHudUiUav, (bb.width + 7) / 8, (bb.height + 7) / 8);
        list_->ResourceBarrier(1, &counts);
        h.threshold = 1.5f / 255.0f;
        transition(private_[kPUi], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_hudless_ui_.Get(), &h, kXHudUiSrv, kXHudUiUav, (bb.width + 7) / 8, (bb.height + 7) / 8);
        transition(private_[kPUi], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[kPHudless], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_hudless_keep_.Get(), &h, kXHudKeepSrv, kXHudKeepUav, (bb.width + 7) / 8, (bb.height + 7) / 8);
        transition(private_[kPHudless], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        out.has_ui = true;
        out.ui_from_hudless = true;
        ui_synth_last_ = true;
    }
    const auto& pb = m.tex[kHudProbe];
    if (sources[kHudProbe] && m.hud_candidate && pb.width == bb.width && pb.height == bb.height &&
        ensure_private(kPProbe, bb.width, bb.height, DXGI_FORMAT_R8_UNORM)) {
        convert(sources[kHudProbe], static_cast<DXGI_FORMAT>(pb.format), slot, kHudProbe, kPProbe, bb.width, bb.height);
        out.has_probe = true;
        out.hud_candidate = m.hud_candidate;
    }
    out.hud_learned = out.has_ui ? m.hud_learned : 0;
    const auto& sc = m.tex[kScene];
    if (sources[kScene] && sc.width == bb.width && sc.height == bb.height &&
        ensure_private(kPScene, bb.width, bb.height, colour_format(static_cast<DXGI_FORMAT>(sc.format)))) {
        convert(sources[kScene], static_cast<DXGI_FORMAT>(sc.format), slot, kScene, kPScene, bb.width, bb.height);
        out.has_scene = true;
        scene_idle_ = 0;
    } else if (++scene_idle_ == 300) {
        // (the upscaler's output no longer comes - the add-on leaves it out while the game hands its HUD over: released
        // once the GPU is past it, no waiting)
        retire(kPScene);
        for (int s = 0; s < kSlots; ++s) {  // (and the add-on's slot textures it had open: theirs are released too)
            retire_texture(shared_[s][kScene].resource);
            shared_[s][kScene] = SharedTex{};
            srv_resource_[kSrcSrv + s * kTexCount + kScene] = nullptr;
        }
    }
    // Frame generation: the images generated before this frame, in order (with its depth only).
    for (int i = 0; i < std::min<int>(int(m.generated), kMaxGenerated) && out.has_depth; ++i) {
        const auto& g = m.tex[kGen0 + i];
        const auto id = static_cast<PrivateId>(kPGen0 + i);
        if (!sources[kGen0 + i] || g.width != bb.width || g.height != bb.height ||
            !ensure_private(id, bb.width, bb.height, colour_format(static_cast<DXGI_FORMAT>(g.format)))) break;
        convert(sources[kGen0 + i], static_cast<DXGI_FORMAT>(g.format), slot, kGen0 + i, id, bb.width, bb.height);
        out.gen_index[i] = int(m.gen_index[i]) >= 1 && m.gen_index[i] <= m.per_frame ? int(m.gen_index[i]) : i + 1;
        out.generated = i + 1;
    }
    if (out.generated) out.per_frame = std::max<int>(int(m.per_frame), out.gen_index[out.generated - 1]);
    ingested_ = true;
    // (the layer's tiles with anything in them, for the warp - see cs_ui_tiles; none - a stale map - where it could not be made)
    if (out.has_ui && private_[kPUi].texture && private_[kPUi].width == bb.width && private_[kPUi].height == bb.height &&
        ensure_private(kPUiTiles, (bb.width + 7) / 8, (bb.height + 7) / 8, DXGI_FORMAT_R8_UINT)) {
        XConstants u{};
        u.out_size[0] = bb.width; u.out_size[1] = bb.height;
        for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(kXUiTilesSrv + i, kPUi);
        set_x_uav(kXUiTilesUav + 0, kPUiTiles); set_x_uav(kXUiTilesUav + 1, kPUiTiles);
        transition(private_[kPUi], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(private_[kPUiTiles], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        x_dispatch(cs_ui_tiles_.Get(), &u, kXUiTilesSrv, kXUiTilesUav, (bb.width + 7) / 8, (bb.height + 7) / 8);
        transition(private_[kPUiTiles], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    } else if (out.has_ui && private_[kPUiTiles].texture) {
        retire(kPUiTiles);
    }
    last_had_hudless_ = out.has_hudless;
    mark_stage();
    barriers.clear();
    for (auto* r : reading_) barriers.push_back(transition_barrier(r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON));
    list_->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
    reading_.clear();
    out.valid = true;
    return out;
}

LatewarpInputs Renderer::latewarp_inputs(const IngestedSource& src, bool use_ui_tags, bool for_latewarp) {
    LatewarpInputs in;
    const bool split = use_ui_tags && src.has_hudless && src.has_ui;
    in.backbuffer = private_[kPBackbuffer].texture.Get();
    in.hudless = split ? private_[kPHudless].texture.Get() : in.backbuffer;
    // Latewarp always takes a UI layer: an empty one (zero-initialised, 8-bit, screen size) for games without - only
    // while Latewarp is the engine (32 MB at 4K).
    if (for_latewarp && !split && private_[kPBackbuffer].texture)
        ensure_private(kPZeroUi, private_[kPBackbuffer].width, private_[kPBackbuffer].height, DXGI_FORMAT_R8G8B8A8_UNORM);
    else if (!for_latewarp && private_[kPZeroUi].texture) {
        retire(kPZeroUi);
    }
    in.ui = split ? private_[kPUi].texture.Get() : private_[kPZeroUi].texture.Get();
    in.depth = private_[kPDepth].texture.Get();
    in.motion = private_[kPMotion].texture.Get();
    in.output = private_[kPOutput].texture.Get();
    in.color_rect = src.color_rect;
    in.depth_rect = src.depth_rect;
    if (in.output) transition(private_[kPOutput], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return in;
}

void Renderer::submit_work(bool continuation) {
    if (timestamps_) {
        list_->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * 2 + 1);
        list_->ResolveQueryData(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * 2, 2, readback_.Get(), frame_index_ * 16);
    }
    if (stages_marked_ == 3) {
        list_->ResolveQueryData(stage_stamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * 3, 3, stage_readback_.Get(), frame_index_ * 24);
        stage_valid_[frame_index_] = true;
    }
    piece_of_slot_[frame_index_] = gate_piece_;
    execute();
    signal();
    intake_slot_[frame_index_] = true;
    continuation_slot_[frame_index_] = continuation;
}

void Renderer::skip_frame(bool may_quiet) {
    intake_slot_[frame_index_] = false;
    skipped_slot_[frame_index_] = true;
    // (quiet: nothing sent - the list holds only begin's own commands (its start time stamp, the heaps): no pass stamped, no
    // descriptors copied, nothing read, and no intake piece waits for this refresh's signal (one does: sent as before, so the
    // gate's count of refreshes stays right where it is used). The list is closed and dropped; this slot's fence value stays the
    // one of its last use, already complete. See set_quiet_skips.)
    if (may_quiet && quiet_skips_ && split_ && context_ == 0 && pass_count_[frame_index_] == 0 && bank_used_[frame_index_ % 6] == 0 &&
        reading_.empty() && gate_requested_ <= warps_signaled_) {
        list_->Close();
        ++quiet_skipped_;
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        last_refresh_qpc_ = q.QuadPart;  // (a refresh came: no piece is released by hand for want of one)
        return;
    }
    execute();
    signal_refresh();
    signal();
}

void Renderer::signal_refresh() {
    if (!warp_fence_ || context_ != 0) return;
    ++warps_signaled_;
    queue_->Signal(warp_fence_.Get(), warps_signaled_);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    last_refresh_qpc_ = q.QuadPart;
}

void Renderer::release_intake_gate() {
    if (!warp_fence_ || gate_requested_ <= warps_signaled_) return;
    warps_signaled_ = gate_requested_;
    queue_->Signal(warp_fence_.Get(), warps_signaled_);
    ++gate_released_;
}

void Renderer::intake_break(int next_piece) {
    if (one_piece_) return;  // (one piece: analysis and HUD/mask/memory in one submission - see set_one_piece)
    if (!split_ || !gate_on_ || !warp_fence_ || context_ != 1) return;
    submit_work(true);
    begin(1);
    gate_piece_ = std::clamp(next_piece, 0, 3);
    pass_stamp(kPassPiece);
}

std::string Renderer::intake_gate_report() {
    char text[256];
    std::snprintf(text, sizeof(text), "pieces started after the next warp %u, 1 later %u, 2 later %u, 3 later %u; released by hand %u | measured (ms): start %.2f, analysis %.2f, HUD/mask/memory %.2f, warp %.2f",
                  gate_gaps_[1], gate_gaps_[2], gate_gaps_[3], gate_gaps_[4], gate_released_, piece_ema_[0], piece_ema_[1], piece_ema_[2], warp_ema_);
    for (auto& g : gate_gaps_) g = 0;
    gate_released_ = 0;
    return text;
}

void Renderer::finish_frame(bool warped, int marker, bool newest) {
    intake_slot_[frame_index_] = false;
    // With split queues the unwarped frame is the shown one, copied (the warp never changes the state of
    // the textures the intake queue may read at the same time).
    if (split_ && !warped && private_[kPOutput].texture) { copy_shown_to_output(); warped = true; }
    ComPtr<ID3D12Resource> back;
    const UINT index = swapchain_->GetCurrentBackBufferIndex();
    swapchain_->GetBuffer(index, IID_PPV_ARGS(&back));
    const auto to_rt = transition_barrier(back.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list_->ResourceBarrier(1, &to_rt);
    auto rtv = rtv_heap_->GetCPUDescriptorHandleForHeapStart(); rtv.ptr += SIZE_T(index) * rtv_size_;
    const PrivateId source = warped ? kPOutput : kPBackbuffer;
    if (private_[source].texture) {
        transition(private_[source], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
        list_->SetDescriptorHeaps(1, heaps);  // NGX may have bound its own heap
        list_->SetPipelineState(blit_.Get());
        list_->SetGraphicsRootSignature(root_.Get());
        std::uint32_t constants[4] = {width_, height_, static_cast<std::uint32_t>(marker), static_cast<std::uint32_t>(present_counter_++)};
        list_->SetGraphicsRoot32BitConstants(0, 4, constants, 0);
        list_->SetGraphicsRootDescriptorTable(1, table(kPrivSrv + source, 1));
        const D3D12_VIEWPORT vp{0, 0, float(width_), float(height_), 0, 1};
        const D3D12_RECT sr{0, 0, LONG(width_), LONG(height_)};
        list_->RSSetViewports(1, &vp);
        list_->RSSetScissorRects(1, &sr);
        list_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list_->DrawInstanced(3, 1, 0, 0);
        // The frame counter (see set_fps_counter): the same pass again, its counter bits on, only over the counter's own
        // rectangle (the scissor) - the full-screen draw above never draws it (its bits off: one bit test a pixel), the
        // counter's pixels are drawn twice. Its place as the shader works it out (fps_counter): 48 (72 with the frame
        // generation row) x (9 rows - 1) units of height / 2160 px times its size, 6 units from the corner. Bits 7-8 how
        // bright its text is: 1 HDR10 PQ, 2 scRGB, 0 SDR.
        fps_word_drawn_ = fps_word_;
        fps_extra_drawn_ = fps_extra_;
        fps_extra2_drawn_ = fps_extra2_;
        if (fps_word_) {
            const LONG rows = 2 + LONG(fps_extra2_ & 1u) + ((fps_extra_ & 4u) ? 2 : 0);
            const LONG unit = LONG(std::max(1u, height_ / 2160u) * ((fps_extra_ & 3u) + 1u)), bw = ((fps_extra2_ & 1u) ? 72 : 48) * unit,
                       bh = (rows * 9 - 1) * unit, m = 6 * unit;
            const std::uint32_t corner = (fps_word_ >> 4) & 7u;
            const LONG x = (corner == 2 || corner == 4) ? LONG(width_) - m - bw : m, y = corner >= 3 ? LONG(height_) - m - bh : m;
            const D3D12_RECT box{std::max(0L, x), std::max(0L, y), std::min(LONG(width_), x + bw), std::min(LONG(height_), y + bh)};
            if (box.right > box.left && box.bottom > box.top) {
                constants[2] |= fps_word_ | ((color_space_ == 12 ? 1u : color_space_ == 1 ? 2u : 0u) << 7);
                const std::uint32_t extra[2] = {fps_extra_, fps_extra2_};
                list_->SetGraphicsRoot32BitConstants(0, 4, constants, 0);
                list_->SetGraphicsRoot32BitConstants(0, 2, extra, 4);
                list_->RSSetScissorRects(1, &box);
                list_->DrawInstanced(3, 1, 0, 0);
            }
        }
        transition(private_[source], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    } else {
        const float black[4] = {0, 0, 0, 1};
        list_->ClearRenderTargetView(rtv, black, 0, nullptr);
    }
    // (development, TestBench: the picture as presented copied for the test game's scorer - set_bench_copy)
    ID3D12Fence* const bench_fence = bench_dest_ ? bench_fence_ : nullptr;
    const UINT64 bench_value = bench_value_;
    if (bench_dest_) {
        const D3D12_RESOURCE_BARRIER to_copy[2] = {transition_barrier(back.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                                   transition_barrier(bench_dest_, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
        list_->ResourceBarrier(2, to_copy);
        list_->CopyResource(bench_dest_, back.Get());
        const D3D12_RESOURCE_BARRIER back_again[2] = {transition_barrier(back.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT),
                                                      transition_barrier(bench_dest_, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)};
        list_->ResourceBarrier(2, back_again);
        bench_dest_ = nullptr;
    } else {
        const auto to_present = transition_barrier(back.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        list_->ResourceBarrier(1, &to_present);
    }
    if (timestamps_) {
        list_->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * 2 + 1);
        list_->ResolveQueryData(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame_index_ * 2, 2, readback_.Get(), frame_index_ * 16);
    }
    // The game's ReShade effects (output_effects.hpp): its own work for the picture first - on the queue before this list, so what it
    // draws on the back buffer (its splash) is covered by the final pass - then the effects on the finished picture.
    if (fx_) fx_->before_final_pass();
    execute();
    if (bench_fence) queue_->Signal(bench_fence, bench_value);
    if (fx_) fx_->after_final_pass(back.Get(), index, swap_format_);
    signal_refresh();  // (the intake pieces waiting for this refresh go once its warp is done)
    {
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        submit_qpc_[frame_index_] = q.QuadPart;
        last_submit_qpc_ = q.QuadPart;
    }
    {
        LARGE_INTEGER a, b, f;
        QueryPerformanceCounter(&a);
        g_present_entered.store(a.QuadPart ? a.QuadPart : 1, std::memory_order_relaxed);
        swapchain_->Present(newest ? 0 : 1, 0);
        g_present_entered.store(0, std::memory_order_relaxed);
        QueryPerformanceCounter(&b); QueryPerformanceFrequency(&f);
        last_present_call_ms_ = float(double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart));
    }
    {
        DXGI_FRAME_STATISTICS st{};
        present_stats_.hr = swapchain_->GetFrameStatistics(&st);
        swapchain_->GetLastPresentCount(&present_stats_.last_present_count);
        present_stats_.present_count = st.PresentCount; present_stats_.present_refresh = st.PresentRefreshCount;
        present_stats_.sync_refresh = st.SyncRefreshCount; present_stats_.sync_qpc = st.SyncQPCTime.QuadPart;
        static int recalibrate = 0;
        if (++recalibrate % 240 == 0) queue_->GetClockCalibration(&calib_gpu_, &calib_cpu_);
    }
    signal();
}

void Renderer::stash_source(int set, bool hudless) {
    const SeamTool seam_tool(seam_tool_);  // (not the warp's reads - see seam_report)
    static const PrivateId kFrom[] = {kPBackbuffer, kPDepth, kPMotion, kPHudless};
    static const PrivateId kTo[2][4] = {{kPStashColor, kPStashDepth, kPStashMotion, kPStashHudless},
                                        {kPStash2Color, kPStash2Depth, kPStash2Motion, kPStash2Hudless}};
    const PrivateId* to_set = kTo[set ? 1 : 0];
    wait_idle();
    context_ = 0; list_ = lists_[0]; frame_index_ = static_cast<std::uint32_t>(ring_pos_[0]);
    for (int i = 0; i < 4; ++i) {
        const auto& from = split_ && shown_id(kFrom[i]) ? front_[kFrom[i]] : private_[kFrom[i]];
        if (from.texture && (i < 3 || hudless)) ensure_private(to_set[i], from.width, from.height, from.format);
        else private_[to_set[i]] = Private{};
    }
    reset_allocator(fence_values_[0]);
    list_->Reset(allocators_[frame_index_].Get(), nullptr);
    for (int i = 0; i < 4; ++i) {
        auto& from = split_ && shown_id(kFrom[i]) ? front_[kFrom[i]] : private_[kFrom[i]];
        auto& to = private_[to_set[i]];
        if (!from.texture || !to.texture) continue;
        const auto before = from.state;
        transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(to, D3D12_RESOURCE_STATE_COPY_DEST);
        list_->CopyResource(to.texture.Get(), from.texture.Get());
        transition(from, before);
        transition(to, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    list_->Close();
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    wait_idle();
}

void Renderer::release_stash() {
    wait_idle();
    for (const PrivateId id : {kPStashColor, kPStashDepth, kPStashMotion, kPStashHudless, kPStash2Color, kPStash2Hudless, kPStash2Depth, kPStash2Motion})
        private_[id] = Private{};
}

std::string Renderer::memory_report() {
    const char* const* kNames = kPrivNames;
    struct Item { std::string name; double mb; };
    std::vector<Item> items;
    double total = 0;
    // (each texture once: with split queues the previous frame is the shown one, read in place - kPPrevious names
    // front_'s texture - and was counted twice)
    std::vector<ID3D12Resource*> counted;
    auto add = [&](const std::string& name, ID3D12Resource* r) {
        if (!r || std::find(counted.begin(), counted.end(), r) != counted.end()) return;
        counted.push_back(r);
        const auto desc = r->GetDesc();
        const double mb = double(device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes) / 1048576.0;
        char text[96];
        std::snprintf(text, sizeof(text), "%s %llux%u f%d", name.c_str(), static_cast<unsigned long long>(desc.Width), desc.Height, int(desc.Format));
        items.push_back({text, mb});
        total += mb;
    };
    for (int i = 0; i < kPCount; ++i) {
        add(kNames[i], private_[i].texture.Get());
        add(std::string(kNames[i]) + " (shown)", front_[i].texture.Get());
        add(std::string(kNames[i]) + " (shown before)", back_[i].texture.Get());
    }
    double shared = 0;
    for (int s = 0; s < kSlots; ++s)
        for (int t = 0; t < kTexCount; ++t)
            if (ID3D12Resource* r = shared_[s][t].resource.Get()) {
                const auto desc = r->GetDesc();
                shared += double(device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes) / 1048576.0;
            }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.mb > b.mb; });
    std::string out;
    char text[160];
    std::snprintf(text, sizeof(text), "own textures %.0f MB (%zu), game frame slots %.0f MB; each (format, MB):", total, items.size(), shared);
    out = text;
    for (std::size_t i = 0; i < items.size(); ++i) {
        std::snprintf(text, sizeof(text), " %s %.0f,", items[i].name.c_str(), items[i].mb);
        out += text;
    }
    if (!out.empty() && out.back() == ',') out.pop_back();
    return out;
}

std::uint32_t Renderer::warp_rest_blocks() {
    if (!warp_list_) return 0;
    wait_idle();
    context_ = 0; list_ = lists_[0]; frame_index_ = static_cast<std::uint32_t>(ring_pos_[0]);
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 256; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) return 0;
    reset_allocator(fence_values_[0]);
    list_->Reset(allocators_[frame_index_].Get(), nullptr);
    list_->CopyBufferRegion(buffer.Get(), 0, warp_list_.Get(), 0, 4);
    list_->Close();
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    wait_idle();
    std::uint32_t* mapped = nullptr, n = 0;
    if (SUCCEEDED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) { n = mapped[0]; buffer->Unmap(0, nullptr); }
    return n;
}

bool Renderer::read_back(int which, std::vector<std::uint16_t>& pixels, std::uint32_t& w, std::uint32_t& h) {
    const SeamTool seam_tool(seam_tool_);  // (not the warp's reads - see seam_report)
    static const PrivateId kWhich[] = {kPBackbuffer, kPOutput, kPScene, kPDepth, kPMotion, kPObject, kPMask, kPHudScore, kPWorld, kPFill,
                                       kPStashColor, kPStashDepth, kPStashMotion, kPFlowB, kPStashHudless, kPStash2Color, kPStash2Hudless,
                                       kPStash2Depth, kPStash2Motion, kPHudless, kPGen0, kPGen1, kPGen2, kPGenZ0, kPGenZ1, kPGenZ2, kPUi, kPWarpMask, kPRetLayer, kPDepth, kPDepth, kPDepth, kPHudLearned, kPHudTiles, kPHudKind, kPShare, kPRetEncl, kPAttached, kPMem0, kPPaths, kPStenCellsA, kPStenMask, kPShareSm, kPRamp, kPGunMove, kPTetherF, kPTetherA, kPRetCells, kPOwnMove, kPToPrev, kPTetherT, kPFit};
    if (which < 0 || which >= int(std::size(kWhich))) return false;
    // (the sight reticles' layer: the history texture written last)
    // (the background memory: the one written last)
    auto& p = kWhich[which] == kPRetLayer ? private_[ret_latest_] : kWhich[which] == kPMem0 ? private_[kPMem0 + std::max(shown_.mem, 0)]
            : split_ && shown_id(kWhich[which]) ? front_[kWhich[which]] : private_[kWhich[which]];
    if (!p.texture) return false;
    wait_idle();
    context_ = 0; list_ = lists_[0]; frame_index_ = static_cast<std::uint32_t>(ring_pos_[0]);
    const auto desc = p.texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) return false;
    reset_allocator(fence_values_[0]);
    list_->Reset(allocators_[frame_index_].Get(), nullptr);
    const auto before = p.state;
    transition(p, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{p.texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(p, before);
    list_->Close();
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    wait_idle();
    w = static_cast<std::uint32_t>(desc.Width); h = desc.Height;
    pixels.resize(std::size_t(w) * h * 4);
    std::uint8_t* mapped = nullptr;
    if (FAILED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
    // Always handed out as half-float RGBA, whatever the private format.
    auto to_half = [](float v) -> std::uint16_t {
        std::uint32_t x; std::memcpy(&x, &v, 4);
        const std::uint32_t sign = (x >> 16) & 0x8000u;
        const int e = int((x >> 23) & 0xFF) - 127 + 15;
        const std::uint32_t mant = x & 0x7FFFFFu;
        // (small values - distant reversed depth - as subnormal halves instead of zero)
        if (e <= 0) return e < -10 ? std::uint16_t(sign) : std::uint16_t(sign | (((mant | 0x800000u) >> (1 - e)) + 0x1000u) >> 13);
        if (e >= 31) return std::uint16_t(sign | 0x7C00u);
        return std::uint16_t(sign | (std::uint32_t(e) << 10) | ((mant + 0x1000u) >> 13));
    };
    auto small_float = [](std::uint32_t bits, int mant_bits) {  // R11G11B10: 5-bit exponent, no sign
        const std::uint32_t e = bits >> mant_bits, m = bits & ((1u << mant_bits) - 1);
        if (e == 0) return std::ldexp(float(m), -14 - mant_bits);
        return std::ldexp(1.0f + float(m) / float(1u << mant_bits), int(e) - 15);
    };
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint8_t* row = mapped + fp.Offset + std::size_t(y) * fp.Footprint.RowPitch;
        std::uint16_t* out = &pixels[std::size_t(y) * w * 4];
        if (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) { std::memcpy(out, row, std::size_t(w) * 8); continue; }
        if (desc.Format == DXGI_FORMAT_R16G16B16A16_UNORM) {
            for (std::uint32_t x = 0; x < w * 4; ++x) {
                std::uint16_t v16; std::memcpy(&v16, row + std::size_t(x) * 2, 2);
                out[x] = to_half(float(v16) / 65535.0f);
            }
            continue;
        }
        if (desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT) {
            for (std::uint32_t x = 0; x < w * 4; ++x) {
                float v32; std::memcpy(&v32, row + std::size_t(x) * 4, 4);
                out[x] = to_half(v32);
            }
            continue;
        }
        if (desc.Format == DXGI_FORMAT_R32G32_FLOAT) {
            for (std::uint32_t x = 0; x < w; ++x) {
                float v2[2]; std::memcpy(v2, row + std::size_t(x) * 8, 8);
                out[std::size_t(x) * 4] = to_half(v2[0]); out[std::size_t(x) * 4 + 1] = to_half(v2[1]);
                out[std::size_t(x) * 4 + 2] = 0; out[std::size_t(x) * 4 + 3] = 0x3C00;
            }
            continue;
        }
        if (desc.Format == DXGI_FORMAT_R16G16_FLOAT) {
            for (std::uint32_t x = 0; x < w; ++x) {
                std::memcpy(out + std::size_t(x) * 4, row + std::size_t(x) * 4, 4);
                out[std::size_t(x) * 4 + 2] = 0; out[std::size_t(x) * 4 + 3] = 0x3C00;
            }
            continue;
        }
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint32_t v = 0;
            if (desc.Format == DXGI_FORMAT_R8_UNORM) v = row[x];
            else if (desc.Format == DXGI_FORMAT_R16_UNORM || desc.Format == DXGI_FORMAT_R16_FLOAT) { std::uint16_t h16; std::memcpy(&h16, row + std::size_t(x) * 2, 2); v = h16; }
            else if (desc.Format == DXGI_FORMAT_R16G16_UNORM) std::memcpy(&v, row + std::size_t(x) * 4, 4);
            else std::memcpy(&v, row + std::size_t(x) * 4, 4);
            float c[4] = {0, 0, 0, 1};
            if (desc.Format == DXGI_FORMAT_R32_FLOAT) std::memcpy(&c[0], &v, 4);
            else if (desc.Format == DXGI_FORMAT_R16_FLOAT) { out[std::size_t(x) * 4] = std::uint16_t(v); out[std::size_t(x) * 4 + 1] = 0; out[std::size_t(x) * 4 + 2] = 0; out[std::size_t(x) * 4 + 3] = 0x3C00; continue; }
            // (R32_UINT - the HUD detection's kinds: the raw value, low half then high half, in the first two)
            else if (desc.Format == DXGI_FORMAT_R32_UINT) { out[std::size_t(x) * 4] = std::uint16_t(v); out[std::size_t(x) * 4 + 1] = std::uint16_t(v >> 16); out[std::size_t(x) * 4 + 2] = 0; out[std::size_t(x) * 4 + 3] = 0; continue; }
            else if (desc.Format == DXGI_FORMAT_R8_UNORM) c[0] = float(v) / 255.0f;
            else if (desc.Format == DXGI_FORMAT_R16_UNORM) c[0] = float(v) / 65535.0f;
            else if (desc.Format == DXGI_FORMAT_R16G16_UNORM) { c[0] = float(v & 0xFFFFu) / 65535.0f; c[1] = float(v >> 16) / 65535.0f; }
            else if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                for (int k = 0; k < 4; ++k) c[k] = float((v >> (8 * k)) & 0xFF) / 255.0f;
                if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) std::swap(c[0], c[2]);
            } else if (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                for (int k = 0; k < 3; ++k) c[k] = float((v >> (10 * k)) & 0x3FF) / 1023.0f;
                c[3] = float(v >> 30) / 3.0f;
            } else if (desc.Format == DXGI_FORMAT_R11G11B10_FLOAT) {
                c[0] = small_float(v & 0x7FF, 6); c[1] = small_float((v >> 11) & 0x7FF, 6); c[2] = small_float(v >> 22, 5);
            }
            for (int k = 0; k < 4; ++k) out[std::size_t(x) * 4 + k] = to_half(c[k]);
        }
    }
    buffer->Unmap(0, nullptr);
    return true;
}

bool Renderer::write_back(int which, const std::vector<std::uint16_t>& pixels, std::uint32_t w, std::uint32_t h) {
    const SeamTool seam_tool(seam_tool_);  // (not the warp's reads - see seam_report)
    static const PrivateId kWhich[] = {kPBackbuffer, kPOutput, kPScene, kPDepth, kPMotion, kPObject, kPMask, kPHudScore, kPWorld, kPFill,
                                       kPStashColor, kPStashDepth, kPStashMotion, kPFlowB, kPStashHudless, kPStash2Color, kPStash2Hudless,
                                       kPStash2Depth, kPStash2Motion, kPHudless, kPGen0, kPGen1, kPGen2, kPGenZ0, kPGenZ1, kPGenZ2, kPUi, kPWarpMask, kPRetLayer, kPDepth, kPDepth, kPDepth, kPHudLearned, kPHudTiles, kPHudKind, kPShare, kPRetEncl, kPAttached, kPMem0, kPPaths, kPStenCellsA, kPStenMask, kPShareSm, kPRamp, kPGunMove, kPTetherF, kPTetherA, kPRetCells, kPOwnMove, kPToPrev, kPTetherT, kPFit};
    if (which < 0 || which >= int(std::size(kWhich)) || pixels.size() < std::size_t(w) * h * 4) return false;
    auto& p = kWhich[which] == kPMem0 ? private_[kPMem0 + std::max(shown_.mem, 0)]
            : split_ && shown_id(kWhich[which]) ? front_[kWhich[which]] : private_[kWhich[which]];
    if (!p.texture) return false;
    const auto desc = p.texture->GetDesc();
    if (desc.Width != w || desc.Height != h) return false;
    auto from_half = [](std::uint16_t v) {
        const std::uint32_t sign = (v & 0x8000u) << 16, e = (v >> 10) & 0x1F, m = v & 0x3FF;
        float f;
        if (e == 0) f = std::ldexp(float(m), -24);
        else if (e == 31) f = 65504.0f;
        else f = std::ldexp(1.0f + float(m) / 1024.0f, int(e) - 15);
        return sign ? -f : f;
    };
    auto unorm = [](float f, float scale) { return std::uint32_t(std::clamp(f, 0.0f, 1.0f) * scale + 0.5f); };
    UINT bpp = 0;
    switch (desc.Format) {
        case DXGI_FORMAT_R8_UNORM: bpp = 1; break;
        case DXGI_FORMAT_R16_UNORM: bpp = 2; break;
        case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: bpp = 8; break;
        default: return false;
    }
    // (recorded on the frame's list, between begin_frame and finish_frame - the upload buffer kept to the end, development only)
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer)))) return false;
    std::uint8_t* mapped = nullptr;
    if (FAILED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
    for (std::uint32_t y = 0; y < h; ++y) {
        std::uint8_t* row = mapped + fp.Offset + std::size_t(y) * fp.Footprint.RowPitch;
        const std::uint16_t* in = &pixels[std::size_t(y) * w * 4];
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint16_t* px = in + std::size_t(x) * 4;
            if (desc.Format == DXGI_FORMAT_R8_UNORM) row[x] = std::uint8_t(unorm(from_half(px[0]), 255.0f));
            else if (desc.Format == DXGI_FORMAT_R16_UNORM) { const std::uint16_t v = std::uint16_t(unorm(from_half(px[0]), 65535.0f)); std::memcpy(row + std::size_t(x) * 2, &v, 2); }
            else if (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) std::memcpy(row + std::size_t(x) * 8, px, 8);
            else for (int k = 0; k < 4; ++k) { const std::uint16_t v = std::uint16_t(unorm(from_half(px[k]), 65535.0f)); std::memcpy(row + std::size_t(x) * 8 + k * 2, &v, 2); }
        }
    }
    buffer->Unmap(0, nullptr);
    const auto before = p.state;
    transition(p, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION src{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION dst{p.texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(p, before);
    static std::vector<ComPtr<ID3D12Resource>> kept;
    kept.push_back(buffer);
    return true;
}

// Sequence recording (development): the frame just taken in - its picture shrunk to about 1080 lines (R11G11B10), its depth
// and motion vectors as they are, the HUD layer's coverage if asked - copied into read-back buffers on the list being
// built (after the intake's own work), never waited for: take_recorded hands them over once the GPU is done. False: all
// slots still in flight (the frame is not recorded).
bool Renderer::record_frame(std::uint64_t tag, bool ui) {
    const SeamTool seam_tool(seam_tool_);  // (not the warp's reads - see seam_report)
    const auto& c0 = private_[kPBackbuffer];
    if (!c0.texture || !private_[kPDepth].texture || !private_[kPMotion].texture || !cs_rec_down_) return false;
    int idx = -1;
    for (int k = 0; k < kRecSlots && idx < 0; ++k) {
        const int i = (rec_next_ + k) % kRecSlots;
        if (rec_[i].state.load(std::memory_order_acquire) == 0) idx = i;
    }
    if (idx < 0) return false;
    rec_next_ = (idx + 1) % kRecSlots;
    RecSlot& r = rec_[idx];
    const UINT f = std::max(1u, static_cast<UINT>(std::lround(double(c0.height) / 1080.0)));
    const UINT cw = (c0.width + f - 1) / f, ch = (c0.height + f - 1) / f;
    ui = ui && private_[kPUi].texture && private_[kPUi].width == c0.width && private_[kPUi].height == c0.height;
    // (the layer with its colour when it has one - RGBA 8 bits, as the add-on hands it over: see cs_layer_unblend)
    const bool ui_colour = ui && private_[kPUi].format != DXGI_FORMAT_R8_UNORM;
    if (!ensure_private(kPRecColour, cw, ch, DXGI_FORMAT_R11G11B10_FLOAT) ||
        !ensure_private(kPRecUi, cw, ch, ui_colour ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8_UNORM)) return false;
    // (the read-back buffers, made again when a size changes; the stencil only when taken in this frame)
    const PrivateId ids[5] = {kPRecColour, kPDepth, kPMotion, kPRecUi, kPStencil};
    const int planes = sten_ingested_ && private_[kPStencil].texture ? 5 : 4;
    for (int k = 0; k < planes; ++k) {
        const auto desc = private_[ids[k]].texture->GetDesc();
        UINT64 total = 0;
        device_->GetCopyableFootprints(&desc, 0, 1, 0, &r.foot[k], nullptr, nullptr, &total);
        if (!r.buffer[k] || r.buffer[k]->GetDesc().Width < total) {
            r.buffer[k].Reset();
            D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r.buffer[k]))))
                return false;
        }
        r.width[k] = static_cast<std::uint32_t>(desc.Width); r.height[k] = desc.Height;
    }
    const UINT t = kXRec + UINT(idx) * 8;
    for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(t + i, kPBackbuffer);
    if (ui) set_x_srv(t + 1, kPUi);
    set_x_uav(t + kXSrvCount, kPRecColour);
    set_x_uav(t + kXSrvCount + 1, kPRecUi);
    transition(private_[kPRecColour], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(private_[kPRecUi], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    XConstants c{};
    c.grid[0] = cw; c.grid[1] = ch; c.out_size[0] = c0.width; c.out_size[1] = c0.height; c.groups_x = f; c.flags = (ui ? 1u : 0u) | (ui_colour ? 2u : 0u);
    x_dispatch(cs_rec_down_.Get(), &c, t, t + kXSrvCount, (cw + 7) / 8, (ch + 7) / 8);
    for (int k = 0; k < planes; ++k) {
        auto& src = private_[ids[k]];
        const auto before = src.state;
        transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{r.buffer[k].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint = r.foot[k];
        D3D12_TEXTURE_COPY_LOCATION from{src.texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        list_->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
        transition(src, k == 0 || k == 3 ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : before);
    }
    r.has_stencil = planes == 5;
    r.output = false; r.gen = -1;
    r.tag = tag; r.has_ui = ui; r.context = context_; r.fence = 0;
    r.state.store(1, std::memory_order_release);
    return true;
}

// Sequence recording (development): what the warp just drew (kPOutput) shrunk by the factor the frame's picture is (record_frame) -
// the same grid, pixel for pixel, as the picture seq_replay warps - into a read-back slot on this refresh's list; tag: the game
// frame it showed. seq_replay FW_MATCH redraws the same refresh from the clip and compares the two: a recording whose replay
// does not match what was on the screen is not to be trusted.
bool Renderer::record_output(std::uint64_t tag) { return record_crop(tag, false, 0, 0, 0, 0); }
bool Renderer::record_crop(std::uint64_t tag, bool source, std::uint32_t x0, std::uint32_t y0, std::uint32_t w, std::uint32_t h) {
    const SeamTool seam_tool(seam_tool_);  // (not the warp's reads - see seam_report)
    const bool crop = w > 0 && h > 0;
    const PrivateId src_id = source ? warp_colour_ : kPOutput;
    Private& o = source && split_ && shown_id(src_id) ? front_[src_id] : private_[src_id];
    const auto& c0 = private_[kPBackbuffer];
    if (!o.texture || !c0.texture || !cs_rec_down_) return false;
    int idx = -1;
    for (int k = 0; k < kRecSlots && idx < 0; ++k) {
        const int i = (rec_next_ + k) % kRecSlots;
        if (rec_[i].state.load(std::memory_order_acquire) == 0) idx = i;
    }
    if (idx < 0) return false;
    rec_next_ = (idx + 1) % kRecSlots;
    RecSlot& r = rec_[idx];
    if (crop && (x0 + w > o.width || y0 + h > o.height)) return false;
    const UINT f = crop ? 1u : std::max(1u, static_cast<UINT>(std::lround(double(c0.height) / 1080.0)));
    const UINT cw = crop ? w : (o.width + f - 1) / f, ch = crop ? h : (o.height + f - 1) / f;
    if (!ensure_private(kPRecOut, cw, ch, DXGI_FORMAT_R11G11B10_FLOAT)) return false;
    const auto desc = private_[kPRecOut].texture->GetDesc();
    UINT64 total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &r.foot[0], nullptr, nullptr, &total);
    if (!r.buffer[0] || r.buffer[0]->GetDesc().Width < total) {
        r.buffer[0].Reset();
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r.buffer[0]))))
            return false;
    }
    r.width[0] = static_cast<std::uint32_t>(desc.Width); r.height[0] = desc.Height;
    const UINT t = kXRec + UINT(idx) * 8;
    for (UINT i = 0; i < kXSrvCount; ++i) set_x_srv(t + i, src_id, source);
    set_x_uav(t + kXSrvCount, kPRecOut);
    set_x_uav(t + kXSrvCount + 1, kPRecOut);
    const auto out_before = o.state;
    transition(o, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(private_[kPRecOut], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    XConstants c{};
    c.grid[0] = cw; c.grid[1] = ch; c.out_size[0] = o.width; c.out_size[1] = o.height; c.groups_x = f; c.flags = 4u | (crop ? 8u : 0u); c.rect[0] = x0; c.rect[1] = y0;
    x_dispatch(cs_rec_down_.Get(), &c, t, t + kXSrvCount, (cw + 7) / 8, (ch + 7) / 8);
    transition(private_[kPRecOut], D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{r.buffer[0].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = r.foot[0];
    D3D12_TEXTURE_COPY_LOCATION from{private_[kPRecOut].texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list_->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
    transition(private_[kPRecOut], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(o, out_before);
    r.has_stencil = false; r.has_ui = false; r.output = true; r.gen = -1; r.source = source;
    r.tag = tag; r.context = context_; r.fence = 0;
    r.state.store(1, std::memory_order_release);
    return true;
}

// Sequence recording (development): the game's generated image i of the frame just taken in (kPGen0 + i, as the game made it:
// called before prepare_generated takes the UI out), shrunk by the factor the frame's picture is (record_frame) - through
// kPRecColour on the intake's own list, before record_frame uses it - into a read-back slot, colour alone (as record_output).
bool Renderer::record_generated(std::uint64_t tag, int i) {
    const SeamTool seam_tool(seam_tool_);  // (not the warp's reads - see seam_report)
    if (i < 0 || i >= kMaxGenerated) return false;
    const PrivateId gid = static_cast<PrivateId>(kPGen0 + i);
    const auto& g = private_[gid];
    const auto& c0 = private_[kPBackbuffer];
    if (!g.texture || !c0.texture || g.width != c0.width || g.height != c0.height || !cs_rec_down_) return false;
    int idx = -1;
    for (int k = 0; k < kRecSlots && idx < 0; ++k) {
        const int s = (rec_next_ + k) % kRecSlots;
        if (rec_[s].state.load(std::memory_order_acquire) == 0) idx = s;
    }
    if (idx < 0) return false;
    rec_next_ = (idx + 1) % kRecSlots;
    RecSlot& r = rec_[idx];
    const UINT f = std::max(1u, static_cast<UINT>(std::lround(double(c0.height) / 1080.0)));
    const UINT cw = (c0.width + f - 1) / f, ch = (c0.height + f - 1) / f;
    if (!ensure_private(kPRecColour, cw, ch, DXGI_FORMAT_R11G11B10_FLOAT)) return false;
    const auto desc = private_[kPRecColour].texture->GetDesc();
    UINT64 total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &r.foot[0], nullptr, nullptr, &total);
    if (!r.buffer[0] || r.buffer[0]->GetDesc().Width < total) {
        r.buffer[0].Reset();
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r.buffer[0]))))
            return false;
    }
    r.width[0] = static_cast<std::uint32_t>(desc.Width); r.height[0] = desc.Height;
    const UINT t = kXRec + UINT(idx) * 8;
    for (UINT k = 0; k < kXSrvCount; ++k) set_x_srv(t + k, gid);
    set_x_uav(t + kXSrvCount, kPRecColour);
    set_x_uav(t + kXSrvCount + 1, kPRecColour);
    const auto gen_before = private_[gid].state;
    transition(private_[gid], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(private_[kPRecColour], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    XConstants c{};
    c.grid[0] = cw; c.grid[1] = ch; c.out_size[0] = g.width; c.out_size[1] = g.height; c.groups_x = f; c.flags = 4u;
    x_dispatch(cs_rec_down_.Get(), &c, t, t + kXSrvCount, (cw + 7) / 8, (ch + 7) / 8);
    transition(private_[kPRecColour], D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{r.buffer[0].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = r.foot[0];
    D3D12_TEXTURE_COPY_LOCATION from{private_[kPRecColour].texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list_->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
    transition(private_[kPRecColour], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(private_[gid], gen_before);
    r.has_stencil = false; r.has_ui = false; r.output = true; r.gen = i;
    r.tag = tag; r.context = context_; r.fence = 0;
    r.state.store(1, std::memory_order_release);
    return true;
}

// The oldest recorded frame the GPU has finished, in tight rows (colour R11G11B10, depth R32F, motion R16G16F, the layer's
// coverage R8 - or with its colour, RGBA8).
// (one other thread may call it - the presenter's collector - while the render thread records: the slots' states are
// atomic, 0 free, 1 queued, 2 submitted)
bool Renderer::take_recorded(RecordedFrame& out) {
    int idx = -1;
    for (int i = 0; i < kRecSlots; ++i)
        if (rec_[i].state.load(std::memory_order_acquire) == 2 && (idx < 0 || rec_[i].tag < rec_[idx].tag)) idx = i;
    if (idx < 0) return false;
    RecSlot& r = rec_[idx];
    if (fences_[r.context]->GetCompletedValue() < r.fence) return false;
    static const std::uint32_t kBytes[5] = {4, 4, 4, 1, 1};
    std::vector<std::uint8_t>* dst[5] = {&out.colour, &out.depth, &out.motion, &out.ui, &out.stencil};
    for (int k = 0; k < 5; ++k) {
        dst[k]->clear();
        if ((k == 3 && !r.has_ui) || (k == 4 && !r.has_stencil) || (r.output && k > 0)) continue;
        std::uint8_t* mapped = nullptr;
        if (FAILED(r.buffer[k]->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) { r.state.store(0, std::memory_order_release); return false; }
        const std::uint32_t bytes = k == 3 && r.foot[k].Footprint.Format == DXGI_FORMAT_R8G8B8A8_UNORM ? 4u : kBytes[k];
        const std::size_t row = std::size_t(r.width[k]) * bytes;
        dst[k]->resize(row * r.height[k]);
        for (std::uint32_t y = 0; y < r.height[k]; ++y)
            std::memcpy(dst[k]->data() + y * row, mapped + r.foot[k].Offset + std::size_t(y) * r.foot[k].Footprint.RowPitch, row);
        const D3D12_RANGE none{0, 0};
        r.buffer[k]->Unmap(0, &none);
    }
    out.tag = r.tag;
    out.cw = r.width[0]; out.ch = r.height[0]; out.dw = r.output ? 0 : r.width[1]; out.dh = r.output ? 0 : r.height[1];
    out.output = r.output;
    out.gen = r.gen;
    out.source = r.source; r.source = false;
    r.state.store(0, std::memory_order_release);
    return true;
}

void Renderer::send_deferred_locked(ID3D12CommandQueue* q) {
    LARGE_INTEGER qn, qf; QueryPerformanceCounter(&qn); QueryPerformanceFrequency(&qf);
    for (auto& d : deferred_) {
        if (d.game_wait) q->Wait(fence_game_.Get(), d.game_wait);
        if (d.release_wait) q->Wait(fences_[0].Get(), d.release_wait);
        if (d.list) { ID3D12CommandList* lists[] = {d.list.Get()}; q->ExecuteCommandLists(1, lists); }
        if (d.signal) q->Signal(fences_[1].Get(), d.signal);
        ++deferred_sent_;
        deferred_wait_ms_ += double(qn.QuadPart - d.recorded_qpc) * 1000.0 / double(qf.QuadPart);
    }
    deferred_.clear();
}

void Renderer::flush_at_present() {
    std::lock_guard<std::mutex> lock(deferred_mutex_);
    // (only whole submissions - a list whose signal is not added yet waits for the next present)
    if (deferred_.empty() || !deferred_.back().signal || !outside_iqueue_) return;
    send_deferred_locked(outside_iqueue_.Get());
}

std::pair<std::uint32_t, double> Renderer::take_deferred_stats() {
    std::lock_guard<std::mutex> lock(deferred_mutex_);
    const std::pair<std::uint32_t, double> out{deferred_sent_, deferred_sent_ ? deferred_wait_ms_ / deferred_sent_ : 0.0};
    deferred_sent_ = 0; deferred_wait_ms_ = 0;
    return out;
}

bool Renderer::wait_idle() {
    if (!queue_ || !fences_[0]) return true;
    if (outside_iqueue_) {  // (IntakeAtPresent: what is kept for the present sent now - its fence is waited for below)
        std::lock_guard<std::mutex> lock(deferred_mutex_);
        if (!deferred_.empty()) send_deferred_locked(outside_iqueue_.Get());
    }
    release_intake_gate();  // (pieces waiting for refreshes that will not come while we wait)
    if (intake_queue() && fences_[1]) {
        intake_queue()->Signal(fences_[1].Get(), ++fence_values_[1]);
        if (fences_[1]->GetCompletedValue() < fence_values_[1]) {
            fences_[1]->SetEventOnCompletion(fence_values_[1], fence_event_);
            WaitForSingleObject(fence_event_, 2000);
        }
    }
    queue_->Signal(fences_[0].Get(), ++fence_values_[0]);
    if (fences_[0]->GetCompletedValue() < fence_values_[0]) {
        fences_[0]->SetEventOnCompletion(fence_values_[0], fence_event_);
        WaitForSingleObject(fence_event_, 2000);
    }
    // (whether it all completed: a wait that ran out leaves work running - see set_split)
    return fences_[0]->GetCompletedValue() >= fence_values_[0] && (!iqueue_ || !fences_[1] || fences_[1]->GetCompletedValue() >= fence_values_[1]);
}

}  // namespace fw
