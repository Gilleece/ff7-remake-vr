#include "ui_align.h"

#include "player.h"
#include "stereo_device.h"
#include "ue_math.h"

#include "ff7vr/core/hook.h"
#include "ff7vr/core/log.h"
#include "ff7vr/core/pattern.h"

#if FF7VR_ENGINE_WITH_RENDER
#include "ff7vr/render/render.h"
#endif

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <intrin.h>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>

namespace ff7vr::engine::ui_align {
namespace {

using namespace ue;

// bool ULocalPlayer::GetProjectionData(FViewport*, EStereoscopicPass, FSceneViewProjectionData&) const
// (tools/re/signatures.json; docs/re/engine.md section 5).
constexpr const char* kPattern = "40 55 53 56 57 41 54 41 56 48 8D AC 24 38 F8 FF FF";
constexpr std::uintptr_t kExpectRva = 0x3019240;
// FSceneViewProjectionData in this build: ViewOrigin +0, ViewRotationMatrix +0x10,
// ProjectionMatrix +0x50 (docs/re/engine.md section 5).
constexpr std::size_t kViewOrigin = 0x00, kViewRotation = 0x10, kProjection = 0x50;

using GetProjectionDataFn = bool (*)(const void*, void*, std::int32_t, std::uint8_t*);
hook::InlineHook g_hook;
std::atomic<bool> g_ready{false};

struct Base {
    bool valid = false;
    FRotator game_rot{};
    FVector game_loc{};
    float game_fov = 0;
    FRotator base_level{};
    FVector base_loc{};
    FVector interaction_third{};
    int interaction_mode = 0;
    HostPose head{};
    double upm = 100.0;
    bool positional = true;
};
std::mutex g_mutex;
Base g_base;

// For `uihook align`.
std::atomic<std::uint64_t> g_full{0}, g_aligned{0}, g_skipped{0}, g_excluded{0};

// Callers of the full pass (`uihook callers`): return addresses of the call, as offsets in
// the game's exe. A chain that contains an offset of [ui] align_skip is passed through
// unchanged (the game's own view), for callers that need it.
constexpr int kChainFrames = 6;
using Chain = std::array<std::uint32_t, kChainFrames>;
std::atomic<bool> g_capture{false};
std::atomic<bool> g_have_skip{false};
std::mutex g_chain_mutex;
std::map<Chain, std::uint64_t> g_chains;
std::set<std::uint32_t> g_skip;
std::uintptr_t g_exe_base = 0, g_exe_end = 0;

// The field-target (interaction prompt) selection test of this build, 0x1017ad0: it calls
// GetProjectionData for the full pass directly (`call [rax+0x290]` at 0x1017c5a) and keeps
// only targets inside the view's rectangle (or an ellipse around its centre). With the
// panel's view the test runs from the head through the panel's narrow frustum, so targets
// low and close in front of the character fail it. [ui] align_target_test = 0 leaves this
// one call on the game camera's view (docs/engine-module.md, "Interaction prompts").
constexpr std::uintptr_t kTargetTestReturn = 0x1017c60;
std::uintptr_t g_target_test_ret = 0;      // absolute return address (0: not found)
// [ui] align_target_test: 0 = original game camera, 1 = panel (existing),
// 2 = RE8-inspired experimental camera: real HMD pose with the game's ORIGINAL FOV.
// Mode 2 changes only the projection data returned to the field-target classifier,
// and only in first person; it does not move the game camera or its render view.
// Mode 4 extends mode 3's rescue to a narrow horizontal band reaching from
// slightly above eye level down to floor height; mode 3 stays unchanged as control.
std::atomic<int> g_target_test_mode{0};
std::atomic<std::uint64_t> g_target_tests{0};
std::atomic<std::uint64_t> g_target_head_applied{0};
std::atomic<std::uint64_t> g_target_head_fallback{0};
// Experimental mode 3: permit a nearby candidate rejected by the game's classifier
// if it lies inside the HMD-centred cone.  All original occlusion/interaction actions
// remain with the game's field-target manager; this changes only the classifier result.
std::atomic<std::uint64_t> g_head_facing_checks{0}, g_head_facing_rescues{0};
constexpr std::uintptr_t kTargetReturnFromClassifier = 0x190;

// Markers outside the panel ([ui] align_clamp). The panel's view spans only the panel
// (about 18 degrees above and below the eye line), so an object close to the player lies
// outside it and projects outside the view rectangle: the game then places its marker off
// the panel or hides it. FSceneView::ProjectWorldToScreen (0x320bf70, static: world
// location, view rectangle, view-projection matrix, screen position out; true when the
// point is in front of the view, with no test against the rectangle) is hooked, and for
// the two callers that place widgets, UGameplayStatics::ProjectWorldToScreen (return
// address 0x2f5a4ae; Square Enix's widget code calls it through 0x1348940) and UMG's
// UWidgetLayoutLibrary::ProjectWorldLocationToWidgetPositionWithDistance (0x28fc647), a
// point projected with the panel's view (the full pass that call just asked for was
// aligned) that lands outside the rectangle is moved onto its edge, inset by
// kClampInset of its height, along the line from the rectangle's centre. Points behind the
// head (the function returns false) stay hidden. Other callers (game logic such as the
// usable-object test) keep the unclamped result.
constexpr const char* kProjectPattern = "48 83 EC 28 F3 0F 10 01 0F 57 E4 F3 0F 10 49 04 4C 8B D2 F3 0F 10 51 08";
constexpr std::uintptr_t kProjectRva = 0x320bf70;
constexpr std::uintptr_t kStaticsReturn = 0x2f5a4ae;       // UGameplayStatics::ProjectWorldToScreen
constexpr std::uintptr_t kWidgetLayoutReturn = 0x28fc647;  // UWidgetLayoutLibrary
constexpr double kClampInset = 0.03;
using ProjectFn = bool (*)(const float*, const std::int32_t*, const float*, float*);
hook::InlineHook g_project_hook;
std::uintptr_t g_ret_statics = 0, g_ret_layout = 0;
std::atomic<bool> g_clamp{true};  // [ui] align_clamp
std::atomic<std::uint64_t> g_marker_calls{0}, g_clamped{0}, g_behind{0};
// The last full-pass projection on this thread was replaced with the panel's view.
thread_local bool t_panel_view = false;
struct LastClamp {
    float in_x = 0, in_y = 0, out_x = 0, out_y = 0;
    std::int32_t rect[4]{};
};
LastClamp g_last_clamp;

// The interaction prompt at a fixed place ([ui] prompt_fixed). Square Enix's placer of the
// field target icon (0x142b500: out position, player controller, icon widget, world
// location) projects the target with 0x1348940 (UGameplayStatics::ProjectWorldToScreen
// inside), converts the point to the widget's viewport units, subtracts half the widget's
// size, writes the widget's viewport anchors (+0x1b0, zero) and offsets (+0x1c0 left, +0x1c4
// top) and sets its visibility to HitTestInvisible when the projection succeeded and
// Collapsed when not; its callers copy the returned position to a companion widget. The
// placer is hooked, and while it runs, the projection it reaches (FSceneView::
// ProjectWorldToScreen called from UGameplayStatics, return address 0x2f5a4ae) returns the
// fixed point of the view rectangle and "in front". The game's own code then does the rest:
// size, scale, companion and visibility, and its own hiding (the manager's flag, the
// destroy on leaving) still applies.
constexpr const char* kPlacePattern =
    "4C 8B DC 53 55 56 48 83 EC 60 F3 0F 10 05 ?? ?? ?? ?? 48 8B F1 F3 0F 10 0D ?? ?? ?? ?? 33 C9 40 32 ED F3 41 0F 11 43 08 "
    "F3 41 0F 11 4B 0C 49 8B D8 48 89 0E 48 8B C2 48 85 D2 0F 84 ?? ?? ?? ?? 4D 8D 43 08 49 8B D1 48 8B C8 E8";
constexpr std::uintptr_t kPlaceRva = 0x142b500;
// The placer's call of 0x1348940 (+0x4a) returns at +0x4f: the projection is the placer's
// own when this return address is in its call chain.
constexpr std::uintptr_t kPlaceCallReturn = kPlaceRva + 0x4f;
// Checked byte for byte in the known build: the stores of the viewport offsets and anchors
// and the virtual SetVisibility call (vtable +0x248).
constexpr std::size_t kPlaceStoreLeft = 0x11d, kPlaceStoreTop = 0x125, kPlaceStoreAnchors = 0x12d, kPlaceSetVisibility = 0x22f;
constexpr std::uint8_t kStoreLeft[] = {0xF3, 0x0F, 0x11, 0x83, 0xC0, 0x01, 0x00, 0x00};
constexpr std::uint8_t kStoreTop[] = {0xF3, 0x0F, 0x11, 0x9B, 0xC4, 0x01, 0x00, 0x00};
constexpr std::uint8_t kStoreAnchors[] = {0x0F, 0x11, 0x8B, 0xB0, 0x01, 0x00, 0x00};
constexpr std::uint8_t kCallSetVisibility[] = {0xFF, 0x90, 0x48, 0x02, 0x00, 0x00};
using PlaceFn = float* (*)(float*, void*, std::uint8_t*, const float*);
hook::InlineHook g_place_hook;
std::atomic<int> g_prompt_mode{kPromptAlways};  // [ui] prompt_fixed
std::atomic<float> g_prompt_x{0.5f}, g_prompt_y{0.72f};
std::atomic<std::uint64_t> g_place_calls{0}, g_place_pinned{0}, g_place_behind{0}, g_place_noproj{0};
std::atomic<std::uint64_t> g_place_foreign{0};  // projections inside the placer that were not its own
std::atomic<int> g_prompt_state{-1};  // last placement: 1 pinned, 0 the game's (-1 none yet)
std::atomic<int> g_icons_max{0};      // most icons placed within 0.25 s of each other
thread_local bool t_pin = false;      // inside the placer, the fixed point applies
thread_local bool t_pin_hit = false;  // ... and the projection was replaced
std::mutex g_icons_mutex;
std::vector<std::pair<const void*, double>> g_icons;  // icon widgets placed recently, last time
struct LastPin {
    float x = 0, y = 0;
    std::int32_t rect[4]{};
    bool behind = false;
};
LastPin g_last_pin;

// `uihook targetprobe on`: a probe on the field-target classifier (0x1017ad0; it returns
// 1 = out, 2 = in range, 3 = near; its third argument is the target's location) that logs,
// for each target it tests, where the target lands on the game camera's view and on the
// panel's view (normalised to the view rectangle, as the classifier measures it), whether
// that is inside the classifier's ellipse ((y-0.5)/0.37)^2 + ((x-0.5)/0.28)^2 < 1, and the
// classifier's result. Diagnostic; off by default.
constexpr std::uintptr_t kClassifier = 0x1017ad0;
using ClassifierFn = std::uint64_t (*)(void*, float, const float*, std::uint64_t, std::uint8_t*, std::uint64_t, std::uint64_t,
                                       std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
hook::InlineHook g_probe_hook;
std::atomic<bool> g_probe_on{false};
thread_local const float* t_probe_loc = nullptr;
struct ProbeView {
    bool valid = false;
    float x = 0, y = 0, w = 0;
};
thread_local ProbeView t_probe_game, t_probe_panel, t_probe_head;
// Forward declaration: the probe can compare all three modes without applying one.
bool align_target_head(std::uint8_t* data);
const char* target_view_name(int mode) {
    return mode == 4 ? "HMD tall vertical interaction band (experimental)" :
           mode == 3 ? "HMD cone + facing rescue (experimental)" :
           mode == 2 ? "HMD pose with game FOV" : mode == 1 ? "panel" : "game camera";
}
std::mutex g_probe_mutex;
std::string g_probe_last, g_probe_key;
std::uint64_t g_probe_lines = 0;
double g_probe_next = 0;

// The point's position on the view, normalised to its rectangle (0..1, y down), as
// FSceneView::ProjectWorldToScreen and the classifier compute it.
ProbeView project(const std::uint8_t* data, const float* p) {
    ProbeView r;
    const float* o = reinterpret_cast<const float*>(data + kViewOrigin);
    const float* rm = reinterpret_cast<const float*>(data + kViewRotation);
    const float* pm = reinterpret_cast<const float*>(data + kProjection);
    const double v[4] = {p[0] - o[0], p[1] - o[1], p[2] - o[2], 0.0};
    double vr[4] = {0, 0, 0, 1};
    for (int j = 0; j < 3; ++j) vr[j] = v[0] * rm[0 * 4 + j] + v[1] * rm[1 * 4 + j] + v[2] * rm[2 * 4 + j];
    double c[4];
    for (int j = 0; j < 4; ++j) c[j] = vr[0] * pm[0 * 4 + j] + vr[1] * pm[1 * 4 + j] + vr[2] * pm[2 * 4 + j] + vr[3] * pm[3 * 4 + j];
    r.w = static_cast<float>(c[3]);
    if (!(c[3] > 0.0)) return r;
    r.x = static_cast<float>(c[0] / c[3] * 0.5 + 0.5);
    r.y = static_cast<float>(0.5 - c[1] / c[3] * 0.5);
    r.valid = true;
    return r;
}
bool in_rect(const ProbeView& v) { return v.valid && v.x >= 0 && v.x <= 1 && v.y >= 0 && v.y <= 1; }
const char* verdict(const ProbeView& v, bool ellipse);
bool in_ellipse(const ProbeView& v) {
    const double dx = (v.x - 0.5) / 0.28, dy = (v.y - 0.5) / 0.37;
    return v.valid && dx * dx + dy * dy < 1.0;
}

// "on screen" / "off screen" by the rectangle test, or the ellipse test when the target uses it.
const char* verdict(const ProbeView& v, bool ellipse) {
    if (!v.valid) return "behind";
    return (ellipse ? in_ellipse(v) : in_rect(v)) ? "passes" : "fails";
}

math::Vec vec(const FVector& v);  // existing helper is defined below

// When the classifier never reaches GetProjectionData (e.g. due to the facing
// check), a camera-only projection hook cannot fix that failure. Use the same
// world HMD pose as align_target_head, then test the original cone (mode 3)
// or a narrow horizontal / tall vertical region (mode 4).
// We do NOT change candidate enumeration, distance calculation or wall traces.
bool hmd_cone_contains(const float* loc, float player_d2, const std::uint8_t* param, bool tall_vertical_band) {
    if (!loc || !param || !device::presenting() || !player::first_person_shown()) return false;
    float max_d2 = 0;
    std::memcpy(&max_d2, param + 0x10, sizeof(max_d2));
    if (!(max_d2 > 0.0f) || !std::isfinite(max_d2) || !std::isfinite(player_d2) ||
        player_d2 < 0.0f || player_d2 > max_d2) return false;
    // Only rescue objects for which the original classifier requested a screen test.
    if (param[0x1d] != 1) return false;
    Base b;
    { std::lock_guard lk(g_mutex); b = g_base; }
    if (!b.valid || !(b.upm > 0.0) || !std::isfinite(b.upm)) return false;
    const math::Quat level = math::quat_from_rotator(b.base_level);
    const math::Quat pose = math::normalize(math::mul(level, math::xr_to_ue_quat(b.head.orientation)));
    math::Vec eye = vec(b.base_loc);
    if (b.positional) eye = math::add(eye, math::rotate(level, math::scale(math::xr_to_ue_position(b.head.position), b.upm)));
    const math::Vec f = math::rotate(pose, math::Vec{1, 0, 0});
    const math::Vec v{static_cast<double>(loc[0]) - eye.x, static_cast<double>(loc[1]) - eye.y,
                      static_cast<double>(loc[2]) - eye.z};
    const double dot = f.x*v.x + f.y*v.y + f.z*v.z;
    const double ff = f.x*f.x + f.y*f.y + f.z*f.z;
    const double vv = v.x*v.x + v.y*v.y + v.z*v.z;
    constexpr double cos25sq = 0.8213938048432696; // cos(25 deg)^2
    if (!tall_vertical_band) {
        // Original mode 3: symmetrical 25-degree cone around the HMD look vector.
        return std::isfinite(dot) && std::isfinite(ff) && std::isfinite(vv) &&
               dot > 0.0 && ff > 0.0 && vv > 1.0 && dot*dot >= cos25sq * ff * vv;
    }
    // Mode 4: retain the HMD's horizontal heading but ignore its vertical tilt.
    // Give downward targets their own wide pitch range without widening sideways
    // or moving the underlying game camera, HUD, selection radius or wall tests.
    // UE world axes: Z is vertical; X/Y is the floor plane.
    const double forward_xy2 = f.x*f.x + f.y*f.y;
    const double to_xy2 = v.x*v.x + v.y*v.y;
    if (!std::isfinite(forward_xy2) || !std::isfinite(to_xy2) ||
        !std::isfinite(v.z) || forward_xy2 <= 0.01 || vv <= 1.0) return false;
    const double forward_dot = f.x*v.x + f.y*v.y;
    constexpr double kUnderfootRadiusCm = 20.0;
    if (to_xy2 > kUnderfootRadiusCm*kUnderfootRadiusCm) {
        if (!(forward_dot > 0.0 &&
              forward_dot*forward_dot >= cos25sq * forward_xy2 * to_xy2)) return false;
    } else if (v.z >= 0.0) {
        return false; // a target almost directly beneath the headset, not above
    }
    constexpr double kDeg = 3.14159265358979323846 / 180.0;
    const double pitch = std::atan2(v.z, std::sqrt(to_xy2));
    // The 20-cm underfoot exception covers the last few degrees toward -90.
    return pitch <= 15.0*kDeg &&
           (pitch >= -85.0*kDeg || to_xy2 <= kUnderfootRadiusCm*kUnderfootRadiusCm);
}

std::uint64_t classifier_detour(void* out, float d, const float* loc, std::uint64_t a4, std::uint8_t* param, std::uint64_t a6, std::uint64_t a7,
                                std::uint64_t a8, std::uint64_t a9, std::uint64_t a10, std::uint64_t a11) {
    t_probe_loc = loc;
    t_probe_game = ProbeView{};
    t_probe_panel = ProbeView{};
    t_probe_head = ProbeView{};
    const std::uint64_t r = g_probe_hook.original<ClassifierFn>()(out, d, loc, a4, param, a6, a7, a8, a9, a10, a11);
    t_probe_loc = nullptr;
    if (g_probe_on.load(std::memory_order_relaxed) && loc) {
        float l[3] = {0, 0, 0}, maxd = 0, margins[4] = {0, 0, 0, 0};
        std::uint8_t ellipse = 0, screen = 0;
        std::memcpy(l, loc, sizeof(l));
        if (param) {
            std::memcpy(&maxd, param + 0x10, sizeof(float));
            std::memcpy(margins, param + 0x20, sizeof(margins));
            ellipse = param[0x39];
            screen = param[0x1d];
        }
        const std::string line = std::format(
            "target ({:.0f},{:.0f},{:.0f}) d {:.0f} (max {:.0f}) screen test {} ellipse {} margins {:.2f} {:.2f} {:.2f} {:.2f} | game ({:.2f},{:.2f}) {} | panel ({:.2f},{:.2f}) {} | HMD+gameFOV ({:.2f},{:.2f}) {} | "
            "result {} on {}",
            l[0], l[1], l[2], std::sqrt(std::max(0.0f, d)), std::sqrt(std::max(0.0f, maxd)), screen, ellipse, margins[0], margins[1], margins[2], margins[3], t_probe_game.x, t_probe_game.y,
            verdict(t_probe_game, ellipse == 1), t_probe_panel.x, t_probe_panel.y, verdict(t_probe_panel, ellipse == 1), t_probe_head.x, t_probe_head.y,
            verdict(t_probe_head, ellipse == 1), static_cast<int>(r & 0xff), target_view_name(g_target_test_mode.load()));
        const double now = GetTickCount64() / 1000.0;
        // one line per change of the verdicts (inside/outside, result, view), at most every
        // 0.5 s, and every 2 s otherwise
        const std::string key = std::format("{:.0f},{:.0f} {} {} {} {} {}", l[0], l[1], verdict(t_probe_game, ellipse == 1),
                                            verdict(t_probe_panel, ellipse == 1), verdict(t_probe_head, ellipse == 1), static_cast<int>(r & 0xff),
                                            g_target_test_mode.load());
        std::lock_guard lk(g_probe_mutex);
        g_probe_last = line;
        if (now >= g_probe_next || (key != g_probe_key && now >= g_probe_next - 1.5)) {
            g_probe_next = now + 2.0;
            g_probe_key = key;
            ++g_probe_lines;
            log::info("ui: field-target probe: {}", line);
        }
    }
    // A return value of 1 indicates a rejected candidate in the analysed build.
    // Only try to rescue it when it is within the game's own distance limit.
    // Mode 3 uses the original HMD cone; mode 4 widens DOWN, not sideways.
    // The caller still runs its normal occlusion tests.
    const int test_mode = g_target_test_mode.load(std::memory_order_relaxed);
    if ((test_mode == 3 || test_mode == 4) &&
        player::first_person_shown() && loc && param && (r & 0xff) == 1) {
        ++g_head_facing_checks;
        if (hmd_cone_contains(loc, d, param, test_mode == 4)) {
            ++g_head_facing_rescues;
            return (r & ~std::uint64_t{0xff}) | 2;
        }
    }
    return r;
}

// Locate the classifier strictly relative to the *verified* interaction
// GetProjectionData call. Never hook a guessed absolute address on Epic.
std::uintptr_t validated_classifier() {
    if (!g_target_test_ret || !g_exe_base ||
        g_target_test_ret < g_exe_base + kTargetReturnFromClassifier) return 0;
    const std::uintptr_t candidate = g_target_test_ret - kTargetReturnFromClassifier;
    static constexpr std::uint8_t prologue[] =
        {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x70, 0x10};
    if (candidate < g_exe_base || candidate + sizeof(prologue) > g_exe_end) return 0;
    if (std::memcmp(reinterpret_cast<const void*>(candidate), prologue, sizeof(prologue)) != 0) return 0;
    return candidate;
}
bool ensure_classifier_hook() {
    if (g_probe_hook.installed()) return true;
    const auto address = validated_classifier();
    return address && g_probe_hook.create(reinterpret_cast<void*>(address), &classifier_detour);
}

Chain capture_chain() {
    void* frames[kChainFrames + 1]{};
    const USHORT n = RtlCaptureStackBackTrace(1, kChainFrames, frames, nullptr);
    Chain c{};
    for (USHORT i = 0; i < n && i < kChainFrames; ++i) {
        const auto a = reinterpret_cast<std::uintptr_t>(frames[i]);
        c[i] = a >= g_exe_base && a < g_exe_end ? static_cast<std::uint32_t>(a - g_exe_base) : 0xffffffffu;
    }
    return c;
}
struct Last {
    float l = 0, r = 0, t = 0, b = 0;  // panel tangents
    float fov = 0, pitch = 0;          // game camera
    double offset_cm = 0;              // projection origin from the game camera
    int mode = -1;
};
Last g_last;

math::Vec vec(const FVector& v) { return math::Vec{v.X, v.Y, v.Z}; }
math::Vec sub(const math::Vec& a, const math::Vec& b) { return math::Vec{a.x - b.x, a.y - b.y, a.z - b.z}; }
math::Vec axis_combo(const math::Vec& a, const math::Vec& fwd, const math::Vec& right, const math::Vec& up) {
    return math::Vec{a.x * fwd.x + a.y * right.x + a.z * up.x, a.x * fwd.y + a.y * right.y + a.z * up.y,
                     a.x * fwd.z + a.y * right.z + a.z * up.z};
}

#if FF7VR_ENGINE_WITH_RENDER
// Replaces the full pass's view with the panel's (see the header).
bool align(std::uint8_t* data, bool is_field_target = false) {
    render::UiPanelPlacement p;
    if (!render::UiPanel(&p) || p.align != 1 || !device::presenting()) {
        ++g_skipped;
        return false;
    }
    Base b;
    {
        std::lock_guard lk(g_mutex);
        b = g_base;
    }
    if (!b.valid || !(p.distance > 0.0f) || !(p.width > 0.0f) || !(p.height > 0.0f)) {
        ++g_skipped;
        return false;
    }
    // The projection's frame in the world at the last stereo frame: its origin is the head
    // (the midpoint of the eyes) mapped through the eye base as the eyes are
    // (math::compose_eye); its axes are the panel's. A head-locked panel turns with the
    // head; a world-locked one keeps the eye base's axes, and the head's offset from the
    // headset's origin makes the frustum off-centre, so a marker stays on the line from the
    // head to its object when the head leans.
    math::Quat qp = math::quat_from_rotator(b.base_level);
    // Select a virtual origin only for this projection. Keep the HUD7 axes and HMD pose.
    const bool use_third = p.headLocked && g_target_test_mode.load() == 1 &&
        (b.interaction_mode == 2 || (b.interaction_mode == 1 && is_field_target)) &&
        player::first_person_shown() && !player::event_sequence_playing();
    math::Vec pp = vec(use_third ? b.interaction_third : b.base_loc);
    if (b.positional) pp = math::add(pp, math::rotate(qp, math::scale(math::xr_to_ue_position(b.head.position), b.upm)));
    double hx = 0, hy = 0, hz = 0;  // the head in the panel's space (headset's space, metres)
    if (p.headLocked) {
        qp = math::normalize(math::mul(qp, math::xr_to_ue_quat(b.head.orientation)));
    } else {
        hx = b.head.position.x;
        hy = b.head.position.y;
        hz = b.head.position.z;
    }
    // ... relative to the game camera of that frame ...
    const math::Quat qgi = math::conjugate(math::quat_from_rotator(b.game_rot));
    const math::Quat q_rel = math::normalize(math::mul(qgi, qp));
    const math::Vec p_rel = math::rotate(qgi, sub(pp, vec(b.game_loc)));
    // ... applied to the game camera of this call (axes from its view rotation matrix:
    // columns 0, 1, 2 of the upper 3x3 are right, up and forward).
    float* vr = reinterpret_cast<float*>(data + kViewRotation);
    const math::Vec right{vr[0], vr[4], vr[8]}, up{vr[1], vr[5], vr[9]}, fwd{vr[2], vr[6], vr[10]};
    const float* origin = reinterpret_cast<const float*>(data + kViewOrigin);
    const math::Vec cam{origin[0], origin[1], origin[2]};
    const math::Vec pf = axis_combo(math::rotate(q_rel, math::Vec{1, 0, 0}), fwd, right, up);
    const math::Vec pr = axis_combo(math::rotate(q_rel, math::Vec{0, 1, 0}), fwd, right, up);
    const math::Vec pu = axis_combo(math::rotate(q_rel, math::Vec{0, 0, 1}), fwd, right, up);
    const math::Vec po = math::add(cam, axis_combo(p_rel, fwd, right, up));
    for (const double v : {pf.x, pf.y, pf.z, pr.x, pr.y, pr.z, pu.x, pu.y, pu.z, po.x, po.y, po.z})
        if (!std::isfinite(v)) {
            ++g_skipped;
            return false;
        }
    // The panel's edges as tangents from the head (left and down negative).
    const double dist = p.distance + hz;  // the panel's plane is at z = -distance
    if (!(dist > 0.05)) {
        ++g_skipped;
        return false;
    }
    const double l = (p.offsetX - p.width * 0.5 - hx) / dist, r = (p.offsetX + p.width * 0.5 - hx) / dist;
    const double t = (p.offsetY + p.height * 0.5 - hy) / dist, bt = (p.offsetY - p.height * 0.5 - hy) / dist;
    float* proj = reinterpret_cast<float*>(data + kProjection);
    const float near_plane = proj[14] > 0.0f && std::isfinite(proj[14]) ? proj[14] : 10.0f;
    HostFov fov;
    fov.angleLeft = static_cast<float>(std::atan(l));
    fov.angleRight = static_cast<float>(std::atan(r));
    fov.angleUp = static_cast<float>(std::atan(t));
    fov.angleDown = static_cast<float>(std::atan(bt));
    FMatrix m{};
    math::stereo_projection(fov, near_plane, m);

    float* o = reinterpret_cast<float*>(data + kViewOrigin);
    o[0] = static_cast<float>(po.x);
    o[1] = static_cast<float>(po.y);
    o[2] = static_cast<float>(po.z);
    // FInverseRotationMatrix(rotation) * the view planes: column 0 right, 1 up, 2 forward.
    const double cols[3][3] = {{pr.x, pr.y, pr.z}, {pu.x, pu.y, pu.z}, {pf.x, pf.y, pf.z}};
    for (int i = 0; i < 3; ++i) {
        for (int c = 0; c < 3; ++c) vr[i * 4 + c] = static_cast<float>(cols[c][i]);
        vr[i * 4 + 3] = 0.0f;
    }
    vr[12] = vr[13] = vr[14] = 0.0f;
    vr[15] = 1.0f;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) proj[i * 4 + j] = m.M[i][j];
    ++g_aligned;
    if (use_third) {
        static std::atomic<bool> reported_target{false}, reported_other{false};
        auto& flag = is_field_target ? reported_target : reported_other;
        if (!flag.exchange(true)) {
            const auto delta = sub(vec(b.interaction_third), vec(b.base_loc));
            log::info("ORIGIN9: mode={} field_target={} third-eye offset cm=({:.1f},{:.1f},{:.1f})",
                      b.interaction_mode, is_field_target, delta.x, delta.y, delta.z);
        }
    }
    if (p.headLocked) {
        static std::atomic<bool> once{false};
        if (!once.exchange(true)) log::info("HUD7: head-locked projection applied to UI");
    }
    {
        std::lock_guard lk(g_mutex);
        g_last.l = static_cast<float>(l);
        g_last.r = static_cast<float>(r);
        g_last.t = static_cast<float>(t);
        g_last.b = static_cast<float>(bt);
        g_last.fov = b.game_fov;
        g_last.pitch = b.game_rot.Pitch;
        const math::Vec d = sub(po, cam);
        g_last.offset_cm = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        g_last.mode = p.align;
    }
    return true;
}

// RE8-style interaction-only substitution: just before the game's field-target
// classifier consumes its projection, provide a view from the headset's midpoint.
// Keep the *game's* projection/FOV rather than the narrow HUD panel frustum, so
// we can distinguish camera-origin problems from panel-frustum clipping.
// Important: this never changes the persistent game camera and thus needs no
// post-hook restoration. All other GetProjectionData callers are unchanged.
bool align_target_head(std::uint8_t* data) {
    if (!data || !device::presenting() || !player::first_person_shown()) return false;
    Base b;
    {
        std::lock_guard lk(g_mutex);
        b = g_base;
    }
    if (!b.valid || !(b.upm > 0.0) || !std::isfinite(b.upm)) return false;
    const math::Quat qp = math::normalize(math::mul(math::quat_from_rotator(b.base_level), math::xr_to_ue_quat(b.head.orientation)));
    math::Vec pp = vec(b.base_loc);
    if (b.positional) pp = math::add(pp, math::rotate(math::quat_from_rotator(b.base_level),
                                                     math::scale(math::xr_to_ue_position(b.head.position), b.upm)));
    const math::Quat qgi = math::conjugate(math::quat_from_rotator(b.game_rot));
    const math::Quat q_rel = math::normalize(math::mul(qgi, qp));
    const math::Vec p_rel = math::rotate(qgi, sub(pp, vec(b.game_loc)));
    float* vr = reinterpret_cast<float*>(data + kViewRotation);
    const math::Vec right{vr[0], vr[4], vr[8]}, up{vr[1], vr[5], vr[9]}, fwd{vr[2], vr[6], vr[10]};
    const float* origin = reinterpret_cast<const float*>(data + kViewOrigin);
    const math::Vec cam{origin[0], origin[1], origin[2]};
    const math::Vec pf = axis_combo(math::rotate(q_rel, math::Vec{1, 0, 0}), fwd, right, up);
    const math::Vec pr = axis_combo(math::rotate(q_rel, math::Vec{0, 1, 0}), fwd, right, up);
    const math::Vec pu = axis_combo(math::rotate(q_rel, math::Vec{0, 0, 1}), fwd, right, up);
    const math::Vec po = math::add(cam, axis_combo(p_rel, fwd, right, up));
    for (const double v : {pf.x, pf.y, pf.z, pr.x, pr.y, pr.z, pu.x, pu.y, pu.z, po.x, po.y, po.z})
        if (!std::isfinite(v)) return false;
    float* o = reinterpret_cast<float*>(data + kViewOrigin);
    o[0] = static_cast<float>(po.x);
    o[1] = static_cast<float>(po.y);
    o[2] = static_cast<float>(po.z);
    const double cols[3][3] = {{pr.x, pr.y, pr.z}, {pu.x, pu.y, pu.z}, {pf.x, pf.y, pf.z}};
    for (int i = 0; i < 3; ++i) {
        for (int c = 0; c < 3; ++c) vr[i * 4 + c] = static_cast<float>(cols[c][i]);
        vr[i * 4 + 3] = 0.0f;
    }
    vr[12] = vr[13] = vr[14] = 0.0f;
    vr[15] = 1.0f;
    return true;
}
#endif

bool detour(const void* local_player, void* viewport, std::int32_t pass, std::uint8_t* data) {
    const bool ok = g_hook.original<GetProjectionDataFn>()(local_player, viewport, pass, data);
    t_panel_view = false;
#if FF7VR_ENGINE_WITH_RENDER
    if (ok && pass == 0 && data) {
        ++g_full;
        bool excluded = false;
        bool wants_target_head = false;
        bool is_field_target = false;
        if (g_target_test_ret && reinterpret_cast<std::uintptr_t>(_ReturnAddress()) == g_target_test_ret) {
            ++g_target_tests;
            is_field_target = true;
            if (g_probe_on.load(std::memory_order_relaxed) && t_probe_loc) {
                float loc[3];
                std::memcpy(loc, t_probe_loc, sizeof(loc));
                t_probe_game = project(data, loc);
#if FF7VR_ENGINE_WITH_RENDER
                alignas(16) std::uint8_t copy[0x100];
                std::memcpy(copy, data, sizeof(copy));
                const std::uint64_t aligned = g_aligned.load();
                align(copy);
                if (g_aligned.load() != aligned) {
                    --g_aligned;
                    t_probe_panel = project(copy, loc);
                }
                std::memcpy(copy, data, sizeof(copy));
                if (align_target_head(copy)) t_probe_head = project(copy, loc);
#endif
            }
            const int mode = g_target_test_mode.load(std::memory_order_relaxed);
            if (mode == 2 || mode == 3 || mode == 4) {
                if (player::first_person_shown()) wants_target_head = true;
                else excluded = true;
            } else if (mode == 0) {
                excluded = true;
            }
        }
        if (g_capture.load(std::memory_order_relaxed) || g_have_skip.load(std::memory_order_relaxed)) {
            const Chain c = capture_chain();
            std::lock_guard lk(g_chain_mutex);
            if (g_capture.load(std::memory_order_relaxed) && (g_chains.size() < 512 || g_chains.contains(c))) ++g_chains[c];
            for (const std::uint32_t r : c)
                if (r && g_skip.contains(r)) excluded = true;
        }
        if (excluded) ++g_excluded;
        else if (wants_target_head) {
            if (align_target_head(data)) ++g_target_head_applied;
            else { ++g_target_head_fallback; ++g_skipped; }
        } else t_panel_view = align(data, is_field_target);
    }
#endif
    return ok;
}

// The projection running now was asked for by the field target icon's placer (its return
// address 0x142b54f is among the innermost frames: this module's, UGameplayStatics, 0x1348940,
// then the placer).
bool placer_projection() {
    const Chain c = capture_chain();
    for (int i = 0; i < kChainFrames; ++i)
        if (c[i] == kPlaceCallReturn) return true;
    ++g_place_foreign;
    return false;
}

bool project_detour(const float* world, const std::int32_t* rect, const float* vp, float* out) {
    const bool ok = g_project_hook.original<ProjectFn>()(world, rect, vp, out);
    const auto ret = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    // The field target icon's own projection ([ui] prompt_fixed): the fixed point, in front.
    if (t_pin && ret == g_ret_statics && rect && out && placer_projection()) {
        t_pin = false;
        t_pin_hit = true;
        const float fx = std::clamp(g_prompt_x.load(std::memory_order_relaxed), 0.0f, 1.0f);
        const float fy = std::clamp(g_prompt_y.load(std::memory_order_relaxed), 0.0f, 1.0f);
        out[0] = static_cast<float>(rect[0] + fx * (rect[2] - rect[0]));
        out[1] = static_cast<float>(rect[1] + fy * (rect[3] - rect[1]));
        ++g_place_pinned;
        if (!ok) ++g_place_behind;
        std::lock_guard lk(g_mutex);
        g_last_pin = LastPin{out[0], out[1], {rect[0], rect[1], rect[2], rect[3]}, !ok};
        return true;
    }
    if (!t_panel_view || !g_clamp.load(std::memory_order_relaxed) || !world || !rect || !vp || !out) return ok;
    if (ret != g_ret_statics && ret != g_ret_layout) return ok;
    ++g_marker_calls;
    if (!ok) {
        ++g_behind;
        return ok;
    }
    // The point in clip space, as the function computes it (row vector times the matrix).
    double c[4];
    for (int j = 0; j < 4; ++j)
        c[j] = static_cast<double>(world[0]) * vp[0 * 4 + j] + static_cast<double>(world[1]) * vp[1 * 4 + j] +
               static_cast<double>(world[2]) * vp[2 * 4 + j] + vp[3 * 4 + j];
    const double inset = kClampInset * (rect[3] - rect[1]);
    double x = 0, y = 0;
    if (math::clamp_to_view(c[0], c[1], c[3], rect[0], rect[1], rect[2], rect[3], inset, x, y) && std::isfinite(x) && std::isfinite(y)) {
        const float in_x = out[0], in_y = out[1];
        out[0] = static_cast<float>(x);
        out[1] = static_cast<float>(y);
        ++g_clamped;
        std::lock_guard lk(g_mutex);
        g_last_clamp = LastClamp{in_x, in_y, out[0], out[1], {rect[0], rect[1], rect[2], rect[3]}};
    }
    return ok;
}

const char* prompt_mode_name(int m) { return m == kPromptAlways ? "1 (always)" : m == kPromptFirstPerson ? "first_person" : "0 (off)"; }

// The icon placer (see g_place_hook). Game thread (the menu tick and the icon's creation).
float* place_detour(float* out, void* controller, std::uint8_t* widget, const float* world) {
    const int mode = g_prompt_mode.load(std::memory_order_relaxed);
    const bool fp = player::first_person_shown();
    const bool pin = device::presenting() && (mode == kPromptAlways || (mode == kPromptFirstPerson && fp));
    t_pin = pin;
    t_pin_hit = false;
    float* r = g_place_hook.original<PlaceFn>()(out, controller, widget, world);
    t_pin = false;
    ++g_place_calls;
#if FF7VR_ENGINE_WITH_RENDER
    if (pin && t_pin_hit && widget && !player::in_battle() && !player::scripted_camera())
        render::MarkFieldPrompt(g_prompt_x.load(), g_prompt_y.load());
#endif
    // No projection reached (no controller, or the game had no view this frame): the game
    // keeps the icon collapsed at its last place.
    if (pin && !t_pin_hit) ++g_place_noproj;
    const int state = pin ? 1 : 0;
    if (g_prompt_state.exchange(state) != state) {
        if (pin)
            log::info("ui: interaction prompt pinned at ({:.2f}, {:.2f}) of the view ([ui] prompt_fixed = {}, {} person shown)", g_prompt_x.load(),
                      g_prompt_y.load(), prompt_mode_name(mode), fp ? "first" : "third");
        else
            log::info("ui: interaction prompt placed by the game ([ui] prompt_fixed = {}, {} person shown, headset view {})", prompt_mode_name(mode),
                      fp ? "first" : "third", device::presenting() ? "on" : "off");
    }
    // How many icons the game shows at once (each one is placed every frame).
    const double now = GetTickCount64() / 1000.0;
    std::lock_guard lk(g_icons_mutex);
    std::erase_if(g_icons, [now](const auto& e) { return now - e.second > 0.25; });
    auto it = std::find_if(g_icons.begin(), g_icons.end(), [widget](const auto& e) { return e.first == widget; });
    if (it != g_icons.end()) it->second = now;
    else if (g_icons.size() < 64) g_icons.push_back({widget, now});
    if (static_cast<int>(g_icons.size()) > g_icons_max.load()) g_icons_max = static_cast<int>(g_icons.size());
    return r;
}

}  // namespace

void set_prompt(int mode, float x, float y) {
    g_prompt_mode = mode == kPromptAlways || mode == kPromptFirstPerson ? mode : kPromptOff;
    if (std::isfinite(x)) g_prompt_x = std::clamp(x, 0.0f, 1.0f);
    if (std::isfinite(y)) g_prompt_y = std::clamp(y, 0.0f, 1.0f);
}

bool parse_prompt_mode(const std::string& v, int& mode) {
    if (v == "1" || v == "on" || v == "always") mode = kPromptAlways;
    else if (v == "first_person" || v == "first") mode = kPromptFirstPerson;
    else if (v == "0" || v == "off") mode = kPromptOff;
    else return false;
    return true;
}

std::string prompt_command(const std::string& args) {
    std::istringstream in(args);
    std::string w;
    in >> w;
    if (w == "mode") {
        std::string v;
        in >> v;
        int m = 0;
        if (!parse_prompt_mode(v, m)) return "err usage: uihook prompt mode <1|first_person|0>";
        g_prompt_mode = m;
    } else if (w == "x" || w == "y") {
        float v = 0;
        if (!(in >> v) || !std::isfinite(v) || v < 0.0f || v > 1.0f) return "err usage: uihook prompt x|y <0..1>";
        (w == "x" ? g_prompt_x : g_prompt_y) = v;
    } else if (w == "reset") {
        g_place_calls = 0;
        g_place_pinned = 0;
        g_place_behind = 0;
        g_place_noproj = 0;
        g_place_foreign = 0;
        g_icons_max = 0;
    } else if (!w.empty()) {
        return "err usage: uihook prompt [mode <1|first_person|0> | x <0..1> | y <0..1> | reset]";
    }
    int icons_now = 0;
    {
        const double now = GetTickCount64() / 1000.0;
        std::lock_guard lk(g_icons_mutex);
        for (const auto& e : g_icons) icons_now += now - e.second <= 0.25 ? 1 : 0;
    }
    const int state = g_prompt_state.load();
    std::lock_guard lk(g_mutex);
    const LastPin& l = g_last_pin;
    return std::format("ok interaction prompt: prompt_fixed {} at ({:.2f}, {:.2f}), placer hook {}, projection hook {}; now {} ({} person shown, headset view {}); "
                       "placements {} pinned {} (behind the view {}) without a projection {}, other projections inside the placer {}; icons now {} at most {}; "
                       "last pinned point ({:.1f}, {:.1f}){} in {} {} {} {}",
                       prompt_mode_name(g_prompt_mode.load()), g_prompt_x.load(), g_prompt_y.load(), g_place_hook.installed() ? "installed" : "not installed",
                       g_project_hook.installed() && g_ret_statics ? "installed" : "not installed",
                       state < 0 ? "no icon placed yet" : state ? "pinned" : "the game's placement", player::first_person_shown() ? "first" : "third",
                       device::presenting() ? "on" : "off", g_place_calls.load(), g_place_pinned.load(), g_place_behind.load(), g_place_noproj.load(),
                       g_place_foreign.load(), icons_now, g_icons_max.load(), l.x, l.y, l.behind ? " (target behind)" : "", l.rect[0], l.rect[1], l.rect[2], l.rect[3]);
}

void set_skip(const std::string& list) {
    std::string t = list;
    std::replace(t.begin(), t.end(), ',', ' ');
    std::istringstream in(t);
    std::set<std::uint32_t> s;
    for (std::string w; in >> w;) {
        const unsigned long v = std::strtoul(w.c_str(), nullptr, 16);
        if (v) s.insert(static_cast<std::uint32_t>(v));
    }
    std::lock_guard lk(g_chain_mutex);
    g_skip = std::move(s);
    g_have_skip = !g_skip.empty();
}

void set_target_test_mode(int mode) { g_target_test_mode = mode >= 0 && mode <= 4 ? mode : 0; }
void set_target_test_panel(bool panel) { set_target_test_mode(panel ? 1 : 0); }

void set_clamp(bool on) { g_clamp = on; }

std::string clamp_command(const std::string& args) {
    std::istringstream in(args);
    std::string v;
    in >> v;
    if (v == "0" || v == "1") g_clamp = v == "1";
    std::lock_guard lk(g_mutex);
    const LastClamp& l = g_last_clamp;
    return std::format("ok marker clamp {} (hook {}): marker projections with the panel's view {}, moved onto the edge {}, behind the head {}; "
                       "last moved ({:.1f}, {:.1f}) -> ({:.1f}, {:.1f}) in {} {} {} {}",
                       g_clamp.load() ? "on" : "off", g_project_hook.installed() ? "installed" : "not installed", g_marker_calls.load(),
                       g_clamped.load(), g_behind.load(), l.in_x, l.in_y, l.out_x, l.out_y, l.rect[0], l.rect[1], l.rect[2], l.rect[3]);
}

std::string callers_command(const std::string& args) {
    std::istringstream in(args);
    std::string w;
    in >> w;
    if (w == "on" || w == "off") {
        g_capture = w == "on";
        return std::format("ok full-pass caller capture {}", w);
    }
    if (w == "targettest") {
        std::string v;
        in >> v;
        if ((v == "3" || v == "4") && !ensure_classifier_hook())
            return "err mode 3/4 cannot start: the interaction classifier was not safely identified on this executable";
        if (v == "0" || v == "1" || v == "2" || v == "3" || v == "4") set_target_test_mode(v[0] - '0');
        return std::format("ok field-target test call {} ({}), {} calls; mode {} ({}), HMD applied {}, fallback {}",
                           g_target_test_ret ? "found" : "not found",
                           g_target_test_ret ? std::format("+0x{:x}", g_target_test_ret - g_exe_base) : std::string("unresolved"),
                           g_target_tests.load(), g_target_test_mode.load(), target_view_name(g_target_test_mode.load()),
                           g_target_head_applied.load(), g_target_head_fallback.load()) +
               std::format(" | classifier hook {}, facing checked {}, rescued {}",
                           g_probe_hook.installed() ? "installed" : "off",
                           g_head_facing_checks.load(), g_head_facing_rescues.load());
    }
    if (w == "targetprobe") {
        std::string v;
        in >> v;
        if (v == "on" && !g_probe_hook.installed()) {
            if (!ensure_classifier_hook()) return "err field-target classifier signature / call relation not verified on this build";
        }
        if (v == "on" || v == "off") g_probe_on = v == "on";
        std::lock_guard lk(g_probe_mutex);
        return std::format("ok field-target probe {} ({} lines) | last: {}", g_probe_on.load() ? "on" : "off", g_probe_lines, g_probe_last);
    }
    if (w == "reset") {
        std::lock_guard lk(g_chain_mutex);
        g_chains.clear();
        return "ok full-pass callers cleared";
    }
    if (w == "skip") {
        std::string rest, x;
        while (in >> x) rest += x + " ";
        set_skip(rest);
        std::lock_guard lk(g_chain_mutex);
        std::string r;
        for (const auto v : g_skip) r += std::format(" {:x}", v);
        return "ok full-pass callers passed through unchanged:" + (r.empty() ? std::string(" none") : r);
    }
    // list: the chains by count, return addresses as exe offsets (innermost first)
    std::vector<std::pair<std::uint64_t, Chain>> v;
    {
        std::lock_guard lk(g_chain_mutex);
        for (const auto& [c, n] : g_chains) v.push_back({n, c});
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string r = std::format("ok capture {} chains {} full {} aligned {} excluded {} |", g_capture.load() ? "on" : "off", v.size(), g_full.load(),
                                g_aligned.load(), g_excluded.load());
    for (const auto& [n, c] : v) {
        r += std::format(" {}x", n);
        for (const auto a : c) r += a == 0xffffffffu ? " -" : a ? std::format(" {:x}", a) : "";
        r += " |";
    }
    return r;
}

void start(std::uintptr_t base, bool known) {
    g_exe_base = base;
    if (const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base); dos && dos->e_magic == IMAGE_DOS_SIGNATURE) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        g_exe_end = base + nt->OptionalHeader.SizeOfImage;
    }
    const auto r = pattern::scan_module(base, kPattern, pattern::Sections::Executable, 2);
    if (!r.unique()) {
        log::warn("ui: ULocalPlayer::GetProjectionData: {} matches; UI markers are not aligned with the panel ([ui] align)", r.matches.size());
        return;
    }
    const std::uintptr_t rva = r.first() - base;
    if (known && rva != kExpectRva) {
        log::warn("ui: ULocalPlayer::GetProjectionData at +0x{:x}, expected +0x{:x} for this build; UI markers are not aligned", rva, kExpectRva);
        return;
    }
    // On unrecognised builds, allow the same guarded checks at the known RVAs.
    // Never force a hook when its expected instructions or address do not match.
    if (!known) log::info("ui: unknown build: testing known UI call sites with original RVA and byte checks (not forcing hooks)");
    // The field-target test's call site, checked byte for byte: `xor r8d, r8d` (pass 0)
    // 0x16 bytes before the return address and `call qword ptr [rax+0x290]` right before it.
    if (g_exe_end > base + kTargetTestReturn) {
        static const std::uint8_t kCall[] = {0xFF, 0x90, 0x90, 0x02, 0x00, 0x00};
        static const std::uint8_t kPass0[] = {0x45, 0x33, 0xC0};
        const auto* ret = reinterpret_cast<const std::uint8_t*>(base + kTargetTestReturn);
        if (std::memcmp(ret - 6, kCall, sizeof(kCall)) == 0 && std::memcmp(ret - 0x16, kPass0, sizeof(kPass0)) == 0)
            g_target_test_ret = base + kTargetTestReturn;
    }
    // Epic builds are often marked 'unknown', but a unique validated call-site
    // signature is enough to apply this narrowly scoped interaction-only hook.
    // The signature is conservative: xor r8d,r8d (pass=0), 13 instruction bytes,
    // then call [rax+0x290]. A nonunique or absent match disables the feature.
    if (!g_target_test_ret) {
        constexpr const char* kTargetCallSignature =
            "45 33 C0 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? FF 90 90 02 00 00";
        const auto sites = pattern::scan_module(base, kTargetCallSignature, pattern::Sections::Executable, 8);
        if (sites.unique()) {
            const auto ret = sites.first() + 0x16;
            if (ret <= g_exe_end && ret > base) {
                g_target_test_ret = ret;
                log::info("ui: field-target test resolved by unique guarded signature at +0x{:x} (unknown build allowed)", ret - base);
            }
        } else {
            log::warn("ui: field-target call-site signature matched {} sites; refusing ambiguous override", sites.matches.size());
        }
    }
    if (!g_target_test_ret) log::warn("ui: field-target test call not found; [ui] align_target_test modes 2/3/4 have no effect");
    if (!g_hook.create(reinterpret_cast<void*>(r.first()), &detour)) {
        log::warn("ui: GetProjectionData hook could not be installed; UI markers are not aligned");
        return;
    }
    g_ready = true;
    log::info("ui: marker alignment hook installed (ULocalPlayer::GetProjectionData +0x{:x})", rva);
    if (g_target_test_mode.load(std::memory_order_relaxed) >= 3 && !ensure_classifier_hook()) {
        log::warn("ui: mode 3/4 could not validate classifier; switching to mode 0 (original interaction)");
        g_target_test_mode = 0;
    }

    // Markers outside the panel ([ui] align_clamp): FSceneView::ProjectWorldToScreen and the
    // return addresses of its two widget callers, each checked at its call instruction
    // (`call rel32` to the function right before the return address).
    const auto pr = pattern::scan_module(base, kProjectPattern, pattern::Sections::Executable, 2);
    if (!pr.unique() || (known && pr.first() - base != kProjectRva)) {
        log::warn("ui: FSceneView::ProjectWorldToScreen not found ({} matches); markers outside the panel are not kept on it ([ui] align_clamp)",
                  pr.matches.size());
        return;
    }
    const auto calls_project = [&](std::uintptr_t ret) {
        if (g_exe_end <= base + ret) return false;
        const auto* p = reinterpret_cast<const std::uint8_t*>(base + ret);
        std::int32_t rel = 0;
        std::memcpy(&rel, p - 4, sizeof(rel));
        return p[-5] == 0xE8 && base + ret + static_cast<std::intptr_t>(rel) == pr.first();
    };
    if (calls_project(kStaticsReturn)) g_ret_statics = base + kStaticsReturn;
    if (calls_project(kWidgetLayoutReturn)) g_ret_layout = base + kWidgetLayoutReturn;
    if (!g_ret_statics && !g_ret_layout) {
        log::warn("ui: the widget callers of FSceneView::ProjectWorldToScreen are not at their known places; [ui] align_clamp has no effect");
        return;
    }
    if (!g_project_hook.create(reinterpret_cast<void*>(pr.first()), &project_detour)) {
        log::warn("ui: FSceneView::ProjectWorldToScreen hook could not be installed; [ui] align_clamp has no effect");
        return;
    }
    log::info("ui: marker clamp hook installed (FSceneView::ProjectWorldToScreen +0x{:x}, callers{}{})", pr.first() - base,
              g_ret_statics ? " UGameplayStatics" : "", g_ret_layout ? " UWidgetLayoutLibrary" : "");

    // The interaction prompt at a fixed place ([ui] prompt_fixed): the field target icon's
    // placer, guarded by its original signature, RVA and instruction-byte checks.
    if (!g_ret_statics) {
        log::warn("ui: UGameplayStatics::ProjectWorldToScreen's call is not at its known place; [ui] prompt_fixed has no effect");
        return;
    }
    const auto pl = pattern::scan_module(base, kPlacePattern, pattern::Sections::Executable, 2);
    const auto* f = pl.unique() ? reinterpret_cast<const std::uint8_t*>(pl.first()) : nullptr;
    if (!f || pl.first() - base != kPlaceRva || f[kPlaceCallReturn - kPlaceRva - 5] != 0xE8 ||
        std::memcmp(f + kPlaceStoreLeft, kStoreLeft, sizeof(kStoreLeft)) != 0 ||
        std::memcmp(f + kPlaceStoreTop, kStoreTop, sizeof(kStoreTop)) != 0 ||
        std::memcmp(f + kPlaceStoreAnchors, kStoreAnchors, sizeof(kStoreAnchors)) != 0 ||
        std::memcmp(f + kPlaceSetVisibility, kCallSetVisibility, sizeof(kCallSetVisibility)) != 0) {
        log::warn("ui: the field target icon's placer is not at its known place ({} matches); [ui] prompt_fixed has no effect", pl.matches.size());
        return;
    }
    if (!g_place_hook.create(reinterpret_cast<void*>(pl.first()), &place_detour)) {
        log::warn("ui: the field target icon's placer could not be hooked; [ui] prompt_fixed has no effect");
        return;
    }
    log::info("ui: interaction prompt hook installed (field target icon placer +0x{:x}); prompt_fixed {} at ({:.2f}, {:.2f})", pl.first() - base,
              prompt_mode_name(g_prompt_mode.load()), g_prompt_x.load(), g_prompt_y.load());
}

void publish(const FRotator& game_rot, const FVector& game_loc, float game_fov_deg, const FRotator& base_level, const FVector& base_loc,
             const HostPose& head, double units_per_metre, bool positional) {
    {
        std::lock_guard lk(g_mutex);
        g_base.valid = true;
        g_base.game_rot = game_rot;
        g_base.game_loc = game_loc;
        g_base.game_fov = game_fov_deg;
        g_base.base_level = base_level;
        g_base.base_loc = base_loc;
        g_base.interaction_mode = player::interaction_origin(g_base.interaction_third);
        g_base.head = head;
        g_base.upm = units_per_metre;
        g_base.positional = positional;
    }
#if FF7VR_ENGINE_WITH_RENDER
    render::SetGameFov(game_fov_deg);
#endif
}

Snapshot snapshot() {
    std::lock_guard lk(g_mutex);
    Snapshot r;
    r.valid = g_base.valid;
    r.game_rot = g_base.game_rot;
    r.game_loc = g_base.game_loc;
    r.base_level = g_base.base_level;
    r.base_loc = g_base.base_loc;
    r.head = g_base.head;
    r.upm = g_base.upm;
    r.positional = g_base.positional;
    r.align_mode = g_last.mode;
    r.full = g_full.load();
    r.aligned = g_aligned.load();
    r.skipped = g_skipped.load();
    return r;
}

std::string status() {
    std::lock_guard lk(g_mutex);
    const double k = 180.0 / 3.14159265358979323846;
    const Base& b = g_base;
    return std::format("ok marker alignment hook {}; full-pass projections {} aligned {} passed through {} (field-target test calls {}, on the {} view); game camera FOV {:.2f} deg pitch {:.2f} "
                       "deg; last panel {:.2f} to {:.2f} deg wide, {:.2f} to {:.2f} deg high, origin {:.1f} cm from the game camera; "
                       "camera rot {:.4f} {:.4f} {:.4f} loc {:.2f} {:.2f} {:.2f}; eye base rot {:.4f} {:.4f} {:.4f} loc {:.2f} {:.2f} {:.2f}; "
                       "head pos {:.4f} {:.4f} {:.4f} quat {:.4f} {:.4f} {:.4f} {:.4f}; units per metre {:.1f}",
                       g_ready.load() ? "installed" : "off", g_full.load(), g_aligned.load(), g_skipped.load(), g_target_tests.load(),
                       target_view_name(g_target_test_mode.load()), b.game_fov, b.game_rot.Pitch,
                       std::atan(g_last.l) * k, std::atan(g_last.r) * k, std::atan(g_last.b) * k, std::atan(g_last.t) * k, g_last.offset_cm,
                       b.game_rot.Pitch, b.game_rot.Yaw, b.game_rot.Roll, b.game_loc.X, b.game_loc.Y, b.game_loc.Z, b.base_level.Pitch,
                       b.base_level.Yaw, b.base_level.Roll, b.base_loc.X, b.base_loc.Y, b.base_loc.Z, b.head.position.x, b.head.position.y,
                       b.head.position.z, b.head.orientation.x, b.head.orientation.y, b.head.orientation.z, b.head.orientation.w, b.upm);
}

}  // namespace ff7vr::engine::ui_align
