#pragma once
// The development keys of ReShade.ini's [FrameWarp], each with the environment variable it reaches the presenter by. One table,
// read by the add-on (launch_presenter) and by dev/seq_replay, so a replay runs with what the game runs with: the replays were
// written by hand and fell behind the game's keys more than once, and a day of results went with them.
namespace fw {

struct DevKey {
    const char* ini;      // the key
    const char* env;      // its variable
    const wchar_t* wenv;  // ...for SetEnvironmentVariableW
    char highest;         // the values it takes: '1' to this digit, passed on as they are; anything else leaves the variable unset
    bool passes_zero;     // ...'0' passed on too, not left unset (a key whose variable tells on from off by its value)
};

inline constexpr DevKey kDevKeys[] = {
    {"ClaimsReuse", "FW_CLAIMS_REUSE", L"FW_CLAIMS_REUSE", '1', true},
    {"BesideMoved", "FW_BESIDE_MOVED", L"FW_BESIDE_MOVED", '4', false},
    {"MemoryTwoLayers", "FW_MEM_TWO", L"FW_MEM_TWO", '1', false},
    {"CarriedFree", "FW_CARRIED_FREE", L"FW_CARRIED_FREE", '1', false},
    {"MemoryPositions", "FW_MEM_POS", L"FW_MEM_POS", '1', false},
    {"AttachedEstimated", "FW_ATT_EST", L"FW_ATT_EST", '1', false},
    {"ClaimsBesideHeld", "FW_CLAIMS_BESIDE", L"FW_CLAIMS_BESIDE", '1', false},
    {"AttachedAbsolute", "FW_ATT_ABS", L"FW_ATT_ABS", '1', false},
    {"EdgeDitherNoBand", "FW_DITHER_NO_BAND", L"FW_DITHER_NO_BAND", '1', false},
    {"AlwaysWarp", "FW_ALWAYS_WARP", L"FW_ALWAYS_WARP", '1', false},
    {"FeedGridKey", "FW_FEED_KEY", L"FW_FEED_KEY", '1', false},
    {"MaskSmooth", "FW_MASK_SMOOTH", L"FW_MASK_SMOOTH", '1', false},
    {"DitherHoles", "FW_DITHER_HOLES", L"FW_DITHER_HOLES", '1', false},
    {"CameraUse", "FW_CAMERA_USE", L"FW_CAMERA_USE", '1', true},
    {"IntakeBetweenWarps", "FW_INTAKE_GATE", L"FW_INTAKE_GATE", '1', true},  // (on by default: IntakeBetweenWarps=0 lets the intake run alongside the warps, as before - Renderer::set_intake_gate)  // (on by default since 2.2: CameraUse=0 turns it off)
    {"CameraDump", "FW_CAMERA_DUMP", L"FW_CAMERA_DUMP", '2', false},  // (2: object matrices too, every frame searched - see camera_search.cpp g_dump)
    {"StencilDump", "FW_STENCIL_DUMP", L"FW_STENCIL_DUMP", '1', false},
    {"MotionReference", "FW_MOTION_REF", L"FW_MOTION_REF", '1', false},  // (what moves with the screen by the game's vectors - Renderer::set_motion_reference)
    {"StencilMask", "FW_STENCIL_MASK", L"FW_STENCIL_MASK", '1', false},
    // (2026-11-25, split out of the Feature test's "Progressive work": FieldBlocksBySpeed on by default - =0: the field's blocks by
    // the render size alone; FlowLight off by default - =1: XPAR's own motion estimate with fewer refinements, which moved edges in
    // the synthetic scenes without game vectors (orbit_est, 30 fps: a pillar's edge ~25 px off). Both still need "Progressive work" ticked)
    {"FieldBlocksBySpeed", "FW_TETHER_SPEED", L"FW_TETHER_SPEED", '1', true},
    {"FlowLight", "FW_FLOW_LIGHT", L"FW_FLOW_LIGHT", '1', false},
    // (2026-11-27, dev/PLAN_tether_band.md: the continuous warp's stretch limit in quarter px a px - 2 = 0.5, the default, through
    // the run-time path - and the band's width cap in 16 px at 1080p; unset: as always)
    {"TetherLimit", "FW_TETHER_L", L"FW_TETHER_L", '9', false},
    {"TetherWidth", "FW_TETHER_W", L"FW_TETHER_W", '9', false},
    {"TetherDetail", "FW_TETHER_D", L"FW_TETHER_D", '9', false},
    // (2026-11-28, dev/PLAN_fill_visibility.md: the no-stretch test's gap fill 0-7 and outline 0-3 - the Feature test panel picks over them)
    {"TetherFill", "FW_TETHER_FILL", L"FW_TETHER_FILL", '8', true},
    // (2026-11-29, dev/PLAN_hdr_hudless.md step 1: the Streamline HUD-less picture in R11G11B10_FLOAT taken - Cyberpunk with HDR on;
    // on by default since 2026-11-29 (Cyberpunk HDR + FG: the HUD held) - HudlessFloat=0 refuses it as before. Add-on side,
    // streamline_hooks.cpp tag_kind)
    {"HudlessFloat", "FW_HUDLESS_FLOAT", L"FW_HUDLESS_FLOAT", '1', true},
    // (2026-11-29, dev/PLAN_hdr_hudless.md: an 8-bit UI layer from the game's tags on an HDR picture left out, the HUD layer taken
    // from the HUD-less picture beside it instead - RE Requiem, DLSS FG + HDR, its menu laid far too bright. Presenter:
    // Renderer::set_ui_tag_hdr_skip. On by default since 2026-11-29 (Requiem fixed in game) - UiTagHdr=0 lays it as stored, as before)
    {"UiTagHdr", "FW_UI_TAG_HDR", L"FW_UI_TAG_HDR", '1', true},
    // (2026-11-29, dev/PLAN_vram_retry.md: reprojection off and on again while the video memory guard holds something back brings
    // everything back at once and checks again - still short: back in one step. Presenter: MemoryGuard::retry, panel hint in
    // addon.cpp. On by default since 2026-11-29 - VramRetryOnToggle=0: the guard's own timer only, as before)
    {"VramRetryOnToggle", "FW_VRAM_RETRY", L"FW_VRAM_RETRY", '1', true},
    // (2026-11-29, dev/PLAN_hdr_hudless.md "The latch": a final picture drawn whole - no picture copied in - then copied onto the
    // back buffer ends a first-pattern frame (Cyberpunk after its frame generation was on). Add-on: ui_layer.cpp target(). On by
    // default since 2026-11-29 - FinalUnarmedEnd=0 turns it off)
    {"FinalUnarmedEnd", "FW_FINAL_UNARMED", L"FW_FINAL_UNARMED", '1', true},
    {"TetherOutline", "FW_TETHER_OUTLINE", L"FW_TETHER_OUTLINE", '3', true},  // (flat areas' limit up to 1 + n times)
    // (2026-11-25, dev/PLAN_exact_camera_motion.md step 1: with XPAR's own motion estimate and the game's camera found, the scenery's
    // motion from that camera and depth - the estimate kept where it is 2 render px or more off it. On by default since 2026-11-25 (fine in
    // EDF6): CameraScenery=0 turns it off)
    {"CameraScenery", "FW_CAMERA_SCENERY", L"FW_CAMERA_SCENERY", '1', true},
    // (2026-11-25: the game's HUD layer checked by the scenery's motion where there is no upscaler output - Renderer::set_layer_check_motion)
    {"LayerCheckMotion", "FW_LAYER_MOTION", L"FW_LAYER_MOTION", '1', false},
    // (2026-11-25: the fourth HUD pattern on Direct3D 11 - the HUD drawn straight onto the back buffer after the picture, a HUD-less copy
    // before it; ui_layer.cpp, dev/PLAN_d3d11_fourth_pattern.md. On by default since 2026-11-25 (Metro: its HUD 3.7 -> 0.1 ms):
    // D3D11BackBufferHud=0 turns it off)
    {"D3D11BackBufferHud", "FW_D3D11_BB_HUD", L"FW_D3D11_BB_HUD", '1', true},
    // (2026-11-25: every refresh handed to the XPAR test game's scorer - BenchDoor in main.cpp, src/shared/test_bench.hpp, dev/testgame)
    {"TestBench", "FW_TESTBENCH", L"FW_TESTBENCH", '1', false},
    {"ContinuousWarp", "FW_TETHER", L"FW_TETHER", '1', true},  // (on by default since 2026-11-07: ContinuousWarp=0 brings back the old holding - Renderer::set_tether)  // (the character from the game's stencil - Renderer::stencil_character)  // (the depth's stencil, every 60th frame - see Producer::stencil_dump)
};

// The variable's value for a key's first character (0: not set).
inline char dev_key_value(const DevKey& k, char c) {
    if (c == '0' && k.passes_zero) return '0';
    return c >= '1' && c <= k.highest ? c : 0;
}

}  // namespace fw
