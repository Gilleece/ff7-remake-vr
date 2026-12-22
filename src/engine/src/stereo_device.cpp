#include "stereo_device.h"

#include "fixed_host.h"
#include "head_move.h"
#include "bloom_fix.h"
#if FF7VR_ENGINE_WITH_DLSS
#include "dlss.h"
#endif
#include "fixes.h"
#include "gpu_trace.h"
#include "late_update.h"
#include "player.h"
#include "rhi_command.h"
#include "scene_depth.h"
#include "ue_math.h"
#include "ui_align.h"

#include "ff7vr/core/config.h"
#include "ff7vr/core/dev_commands.h"
#include "ff7vr/core/log.h"
#include "ff7vr/core/module.h"
#include "ff7vr/engine/cvars.h"
#if FF7VR_ENGINE_WITH_RENDER
#include "ff7vr/render/render.h"
#endif

#include <d3d11.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <format>
#include <mutex>
#include <new>
#include <vector>

namespace ff7vr::engine::device {
namespace {

using namespace ue;

// ------------------------------------------------------------------ shared state
Settings g_settings;
float* g_near_plane = nullptr;

std::atomic<bool> g_active{false};             // this frame renders in stereo; read by both threads
std::atomic<std::uint64_t> g_scene_frames{0};  // stereo frames whose left eye view was built (the 3D scene renders)
std::atomic<bool> g_wanted{false};             // stereo switched on (ini, dev command, EnableStereo)
// The current frame renders stereo, but the headset shows a flat view of the game on the
// virtual screen: the screen phase of [stereo] screen_keeps_target (stereo switched off by a
// movie, a cutscene, the stereo key or `stereo off`, or the host's own screen mode). The eye
// target and the scene buffers stay allocated; both eyes render the game's own camera with
// its field of view, and the desktop mirror (a centre crop of the left eye at the window's
// aspect ratio) is the screen's image.
std::atomic<bool> g_screen{false};
std::atomic<std::uint64_t> g_rt_size{0};       // committed eye size: width | height << 32
std::atomic<StereoHost*> g_host{nullptr};
FixedStereoHost* g_fixed = nullptr;            // created in init(), never freed
std::atomic<std::uint64_t> g_latest_frame_id{0};  // newest frame id the host returned

// While the host has no frame for it, the device keeps rendering in stereo with the last
// views, before it switches the engine to mono: at least this many frames, and up to
// [stereo] hold_target_seconds (default 30 s, enough for a headset runtime to reconnect).
// Switching releases the eye target and the scene buffers at the eye size and allocates
// them again when stereo resumes (gigabytes at headset resolution, and a hitch), so a late
// XR frame or a reconnect must not do that.
constexpr int kHoldFrames = 45;

std::uint64_t pack(std::uint32_t w, std::uint32_t h) { return w | (static_cast<std::uint64_t>(h) << 32); }
std::uint32_t unpack_w(std::uint64_t v) { return static_cast<std::uint32_t>(v); }
std::uint32_t unpack_h(std::uint64_t v) { return static_cast<std::uint32_t>(v >> 32); }

// A view from the host that can be rendered: finite values, a unit orientation, a position
// within 100 m of the origin and a field of view that opens in both directions, less than
// 86 degrees from the axis on each side. A runtime that loses tracking may hand out
// undefined poses (OpenXR leaves them undefined without the valid bits); one of those
// would put NaNs into the view matrices.
bool usable(const HostPose& p) {
    const float v[] = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w, p.position.x, p.position.y, p.position.z};
    for (float x : v)
        if (!std::isfinite(x)) return false;
    const float n = p.orientation.x * p.orientation.x + p.orientation.y * p.orientation.y + p.orientation.z * p.orientation.z +
                    p.orientation.w * p.orientation.w;
    return n > 0.8f && n < 1.2f && std::fabs(p.position.x) < 100.0f && std::fabs(p.position.y) < 100.0f && std::fabs(p.position.z) < 100.0f;
}
bool usable(const HostView& v) {
    const HostFov& f = v.fov;
    const float a[] = {f.angleLeft, f.angleRight, f.angleUp, f.angleDown};
    for (float x : a)
        if (!std::isfinite(x) || std::fabs(x) > 1.5f) return false;
    return usable(v.pose) && f.angleLeft < f.angleRight - 0.01f && f.angleDown < f.angleUp - 0.01f;
}

// Game thread only.
struct GameState {
    std::uint32_t eye_w = 0, eye_h = 0;    // committed: what the eye target has or is about to get
    std::uint32_t want_w = 0, want_h = 0;  // what the host asks for
    std::uint32_t rect_w = 0, rect_h = 0;  // view rect of each eye this frame (render scale applied); 0 = whole half
    GameFrame frame{};
    HostView views[2]{};
    std::uint64_t views_frame_id = 0;
    std::uint64_t ticks = 0;
    std::uint64_t stereo_draws = 0;
    std::uint64_t transitions = 0;
    bool in_tick = false;
    bool screen = false;          // this frame is in the screen phase (see g_screen)
    float screen_fov_deg = 90.0f;  // the game camera's horizontal field of view this frame (screen phase)
    std::uint64_t screen_phases = 0;  // screen phases entered
    std::uint64_t screen_frames = 0;  // frames rendered in them
    std::chrono::steady_clock::time_point screen_since{};
    bool views_built = false;  // stereo views were built during this Tick
    bool frame_has_views = false;  // this Tick got fresh views from the host
    int host_gap = 0;          // consecutive stereo frames without a host frame
    std::chrono::steady_clock::time_point gap_since{};  // the first of them
    std::uint64_t holds = 0;          // runs of frames without a host frame
    std::uint64_t holds_expired = 0;  // ... that ended in mono after hold_target_seconds
    double longest_hold_s = 0;
    std::uint64_t held_frames = 0;
    std::uint64_t unusable_views = 0;  // frames whose views from the host were not usable (kept the last good ones)
    bool scripted_tilt = false;        // this frame a scripted shot keeps the camera's pitch ([stereo] scripted_pitch)
    std::uint64_t scripted_tilts = 0;  // such shots so far
    int logged_order = 0;
    // eye cameras built this Tick (CalculateStereoViewOffset), for the late update
    math::EyeCameraInput cam_in[2]{};
    FVector built_loc[2]{};
    FRotator built_rot[2]{};
    std::int64_t located_qpc = 0;  // when the host returned this frame's views
    double units_per_metre = 100.0;
    // last eye cameras, for diagnostics
    FRotator cam_rot{};
    FVector cam_loc{};
    float world_to_meters = 0;
    FRotator eye_rot[2]{};
    FVector eye_loc[2]{};
    FMatrix proj[2]{};
};
GameState g;
std::mutex g_diag_mutex;  // guards the diagnostic copies read by status()/last_views()

// Which views each engine frame was rendered with, from the game thread to the render
// thread. One entry per engine loop iteration (pushed at the end of UGameEngine::Tick),
// consumed by RenderTexture_RenderThread, which Slate calls once per iteration after the
// iteration's scene. The game thread runs at most one iteration ahead of the render
// thread, so when the render thread consumes, at most two entries are legitimately
// queued; older ones belong to iterations whose window draw never happened (window not
// drawn, viewport drawn outside Tick) and are dropped, which re-synchronises the pairing.
struct FrameEntry {
    std::uint64_t frame_id = 0;  // 0: rendered with views held from an earlier frame
    bool stereo = false;         // the views were built (the frame was drawn in stereo)
    bool screen = false;         // screen phase: a flat view in both eyes, shown through the mirror only
    HostView views[2]{};
    std::uint32_t rect_w = 0, rect_h = 0;  // eye view rect size the frame was rendered with (0 = whole half)
    // The eye cameras (late update) and how old the views are (pose age at the hand-over).
    math::EyeCameraInput cam_in[2]{};
    FVector loc[2]{};
    FRotator rot[2]{};
    std::int64_t located_qpc = 0;  // the views were located (game thread)
    std::int64_t late_qpc = 0;     // the views were located again (render thread), 0 = not
    double units_per_metre = 100.0;
};
std::mutex g_fifo_mutex;
std::array<FrameEntry, 8> g_fifo{};
std::size_t g_fifo_head = 0, g_fifo_count = 0;
std::atomic<std::uint64_t> g_fifo_dropped{0};

void fifo_push(const FrameEntry& e) {
    std::lock_guard lock(g_fifo_mutex);
    if (g_fifo_count == g_fifo.size()) {
        g_fifo_head = (g_fifo_head + 1) % g_fifo.size();
        --g_fifo_count;
        ++g_fifo_dropped;
    }
    g_fifo[(g_fifo_head + g_fifo_count) % g_fifo.size()] = e;
    ++g_fifo_count;
}
FrameEntry fifo_pop() {
    std::lock_guard lock(g_fifo_mutex);
    while (g_fifo_count > 2) {
        g_fifo_head = (g_fifo_head + 1) % g_fifo.size();
        --g_fifo_count;
        ++g_fifo_dropped;
    }
    if (g_fifo_count == 0) return {};
    const FrameEntry e = g_fifo[g_fifo_head];
    g_fifo_head = (g_fifo_head + 1) % g_fifo.size();
    --g_fifo_count;
    return e;
}

// Counters (any thread).
struct Counters {
    std::atomic<std::uint64_t> view_offset{0}, projection{0}, adjust_rect{0}, render_texture{0}, calc_rt_size{0},
        realloc_yes{0}, frame_end_queued{0}, frame_end_failed{0}, frame_end_run{0}, host_frames{0};
    std::atomic<std::uint32_t> rt_tex_w{0}, rt_tex_h{0};  // size of the eye texture the render thread last saw
    std::atomic<int> rt_tex_format{0};
};
Counters g_count;

// Frame timing on the game thread (start of Tick to start of Tick).
struct FrameTimer {
    std::chrono::steady_clock::time_point last{};
    std::chrono::steady_clock::time_point window_start{};
    std::vector<float> samples;  // ms, current window
    float last_avg = 0, last_p50 = 0, last_p95 = 0, last_max = 0;
    std::size_t last_n = 0;
    bool last_window_stereo = false;
    bool window_stereo_all = true;

    void tick(bool stereo) {
        const auto now = std::chrono::steady_clock::now();
        if (g_settings.frame_window_reset.exchange(false)) {
            samples.clear();
            window_start = now;
            window_stereo_all = true;
        }
        if (last.time_since_epoch().count() != 0) {
            samples.push_back(std::chrono::duration<float, std::milli>(now - last).count());
            window_stereo_all = window_stereo_all && stereo;
        } else {
            window_start = now;
        }
        last = now;
        if (now - window_start >= std::chrono::milliseconds(g_settings.frame_window_ms.load()) && samples.size() >= 10) {
            std::vector<float> s = samples;
            std::sort(s.begin(), s.end());
            double sum = 0;
            for (float v : s) sum += v;
            last_n = s.size();
            last_avg = static_cast<float>(sum / s.size());
            last_p50 = s[s.size() / 2];
            last_p95 = s[std::min(s.size() - 1, s.size() * 95 / 100)];
            last_max = s.back();
            last_window_stereo = window_stereo_all;
            try {
                log::info("frame time: {} frames, avg {:.2f} ms, median {:.2f}, p95 {:.2f}, max {:.2f} ({}, eye {}x{})", last_n,
                          last_avg, last_p50, last_p95, last_max, window_stereo_all ? "stereo" : "not all stereo", g.eye_w,
                          g.eye_h);
#if FF7VR_ENGINE_WITH_DLSS
                // What DLSS did with the stereo frames of the same window.
                const std::string d = dlss::window_line(std::chrono::duration<double>(now - window_start).count());
                if (!d.empty()) log::info("{}", d);
#endif
            } catch (...) {
            }
            samples.clear();
            window_start = now;
            window_stereo_all = true;
        }
    }
};
FrameTimer g_timer;

// Frame log (development, `stereo framelog start|stop <csv>`): timestamps and the calling
// thread's CPU time at fixed points of each frame on the game thread, the render thread and
// the thread that runs the frame-end command, so a slow frame can be attributed to a thread
// and to waiting or working. Off by default; when off each point costs one relaxed load.
namespace framelog {
enum Point : std::uint32_t {
    kTickBegin = 0,  // start of UGameEngine::Tick (game thread)
    kHostDone,       // the host's begin_game_frame returned (XR frame wait and poses)
    kTickBeginDone,  // the device's per-frame work at the start of Tick is done
    kTickEnd,        // end of UGameEngine::Tick
    kRenderEnd,      // RenderTexture_RenderThread: the render thread finished the frame's scene
    kRhiEnd,         // frame-end command starts on the thread that owns the immediate context
    kRhiEndDone,     // frame-end command done (hand-over to the host, desktop mirror)
};
struct Event {
    std::int64_t qpc;
    float cpu_ms;  // CPU time of the calling thread since it started (its cycle count, in ms)
    float gpu_ms;  // latest GPU frame time from the host (kTickBegin only)
    std::uint32_t point;
    std::uint32_t tid;
    std::uint64_t gpu_samples;
};
constexpr std::size_t kCapacity = std::size_t{1} << 18;
std::atomic<bool> g_on{false};
std::atomic<std::uint64_t> g_next{0};
Event* g_events = nullptr;  // allocated on the first start, never freed

// GetThreadTimes only advances in scheduler ticks (15.6 ms); the thread's cycle count is exact.
// Cycles are converted with the rate of the time stamp counter measured between start and stop.
double g_cycles_per_ms = 0;
std::int64_t g_start_qpc = 0;
std::uint64_t g_start_tsc = 0;
float thread_cpu_ms() {
    ULONG64 cycles = 0;
    if (!QueryThreadCycleTime(GetCurrentThread(), &cycles)) return -1.0f;
    const double rate = g_cycles_per_ms > 0 ? g_cycles_per_ms : 3.4e6;
    return static_cast<float>(static_cast<double>(cycles) / rate);
}

void record(Point p, float gpu_ms = 0.0f, std::uint64_t gpu_samples = 0) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    const std::uint64_t i = g_next.fetch_add(1, std::memory_order_relaxed);
    if (i >= kCapacity) return;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    g_events[i] = Event{q.QuadPart, thread_cpu_ms(), gpu_ms, p, GetCurrentThreadId(), gpu_samples};
}

std::string command(const std::vector<std::string>& a) {
    if (a.size() >= 3 && a[2] == "start") {
        if (!g_events) g_events = new (std::nothrow) Event[kCapacity];
        if (!g_events) return "err out of memory";
        g_on = false;
        g_next = 0;
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        g_start_qpc = q.QuadPart;
        g_start_tsc = __rdtsc();
        g_on = true;
        return std::format("ok frame log recording (up to {} events)", kCapacity);
    }
    if (a.size() >= 4 && a[2] == "stop") {
        g_on = false;
        Sleep(50);  // let a point being recorded finish
        const std::uint64_t n = std::min<std::uint64_t>(g_next.load(), kCapacity);
        std::string path = a[3];
        for (std::size_t i = 4; i < a.size(); ++i) path += " " + a[i];
        FILE* f = nullptr;
        if (_wfopen_s(&f, log::widen(path).c_str(), L"w") != 0 || !f) return "err cannot write " + path;
        LARGE_INTEGER fq, q;
        QueryPerformanceFrequency(&fq);
        QueryPerformanceCounter(&q);
        const double tsc_per_ms = static_cast<double>(__rdtsc() - g_start_tsc) /
                                  (static_cast<double>(q.QuadPart - g_start_qpc) * 1000.0 / static_cast<double>(fq.QuadPart));
        // The CPU times were recorded with the previous rate (or a guess): rescale them.
        const double used = g_cycles_per_ms > 0 ? g_cycles_per_ms : 3.4e6;
        g_cycles_per_ms = tsc_per_ms;
        for (std::uint64_t i = 0; i < n; ++i) g_events[i].cpu_ms = static_cast<float>(g_events[i].cpu_ms * used / tsc_per_ms);
        std::fprintf(f, "qpc_freq,%lld\npoint,tid,qpc,cpu_ms,gpu_ms,gpu_samples\n", fq.QuadPart);
        for (std::uint64_t i = 0; i < n; ++i) {
            const Event& e = g_events[i];
            std::fprintf(f, "%u,%u,%lld,%.4f,%.4f,%llu\n", e.point, e.tid, e.qpc, e.cpu_ms, e.gpu_ms,
                         static_cast<unsigned long long>(e.gpu_samples));
        }
        std::fclose(f);
        return std::format("ok {} events written to {}", n, path);
    }
    return "err usage: stereo framelog start | stop <csv>";
}
}  // namespace framelog

// ------------------------------------------------------------------ helpers
int eye_index(EStereoscopicPass pass) { return pass == eSSP_RIGHT_EYE ? 1 : 0; }

ID3D11Texture2D* native_texture(FRHITexture2D* t) {
    if (!t) return nullptr;
    return *reinterpret_cast<ID3D11Texture2D**>(reinterpret_cast<std::uint8_t*>(t) + offsets::FD3D11Texture2D_Resource);
}

// Native pointers are checked once: their vtable must live in a system module (d3d11.dll
// or a layer on top of it), not in the game, before we call COM methods on them.
std::uintptr_t read_vtable_guarded(void* p) {
    __try {
        return *static_cast<std::uintptr_t*>(p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool plausible_d3d_object(void* p) {
    static void* last_ok = nullptr;
    if (!p) return false;
    if (p == last_ok) return true;
    const std::uintptr_t vt = read_vtable_guarded(p);
    if (!vt) return false;
    static const module::Info exe = module::main_module();
    if (exe.contains(vt) || !module::from_address(vt)) return false;
    last_ok = p;
    return true;
}

// ------------------------------------------------------------------ IStereoRendering
bool IsStereoEnabled(const void*) { return g_active.load(std::memory_order_acquire); }
bool IsStereoEnabledOnNextFrame(const void*) { return g_active.load(std::memory_order_acquire); }

bool EnableStereo(void*, bool stereo) {
    request_active(stereo);
    return stereo;
}

void AdjustViewRect(const void*, EStereoscopicPass pass, std::int32_t* x, std::int32_t* y, std::uint32_t* sx,
                    std::uint32_t* sy) {
    ++g_count.adjust_rect;
    const bool second_half = (pass == eSSP_RIGHT_EYE) != g_settings.swap_rects.load();
    *x = second_half ? static_cast<std::int32_t>(g.eye_w) : 0;
    *y = 0;
    // Each eye starts at the corner of its half; with a render scale below 1 it covers only
    // part of it (the eye target and the scene buffers keep their size).
    *sx = g.rect_w && g.rect_w <= g.eye_w ? g.rect_w : g.eye_w;
    *sy = g.rect_h && g.rect_h <= g.eye_h ? g.rect_h : g.eye_h;
}

FVector2D* GetTextSafeRegionBounds(const void*, FVector2D* out) {
    *out = FVector2D{0.75f, 0.75f};
    return out;
}

void CalculateStereoViewOffset(void*, EStereoscopicPass pass, FRotator* rotation, float world_to_meters,
                               FVector* location) {
    if (pass != eSSP_LEFT_EYE && pass != eSSP_RIGHT_EYE) return;
    ++g_count.view_offset;
    const int e = eye_index(pass);
    const Settings& s = g_settings;
    // v0.3: sample the exact camera composition path, on the left eye only.
    // The screen phase skips the usual Decoupled Pitch calculation entirely.
    static auto v03_last_eye_log = std::chrono::steady_clock::time_point{};
    const auto v03_now = std::chrono::steady_clock::now();
    const bool v03_eye_snapshot = e == 0 && v03_now - v03_last_eye_log >= std::chrono::seconds(1);
    if (v03_eye_snapshot) v03_last_eye_log = v03_now;
    if (g.screen) {
        if (v03_eye_snapshot)
            log::info("DLCV03 pitch: tick={} SCREEN_PHASE=1 active={} event={} (stereo pitch decision bypassed)",
                      g.ticks, g_active.load() ? 1 : 0, player::event_sequence_playing() ? 1 : 0);
        // Screen phase: both eyes see the game's own camera (no head pose, no eye offset, no
        // camera mode) with its field of view (GetStereoProjectionMatrix), so the centre crop of
        // the left eye that the mirror draws is the flat game's picture. The FOV follows the
        // rotation in FMinimalViewInfo (docs/re/engine.md section 5).
        if (e == 0) {
            const float fov = reinterpret_cast<const float*>(rotation)[3];
            g.screen_fov_deg = std::isfinite(fov) && fov > 5.0f && fov < 170.0f ? fov : 90.0f;
            g_scene_frames.fetch_add(1, std::memory_order_relaxed);
            g.views_built = true;
        }
        g.built_loc[e] = *location;
        g.built_rot[e] = *rotation;
        std::lock_guard lock(g_diag_mutex);
        g.cam_rot = *rotation;
        g.cam_loc = *location;
        g.world_to_meters = world_to_meters;
        g.eye_rot[e] = *rotation;
        g.eye_loc[e] = *location;
        return;
    }
    // The game's camera, then the camera mode's eye base (level boom, first person).
    const FRotator game_rot = *rotation;
    const FVector game_loc = *location;
    FRotator base_rot = game_rot;
    FVector base_loc = game_loc;
    bool force_decouple = false;
    const bool decoupled = s.decouple_pitch.load();
    player::adjust_camera(base_rot, base_loc, decoupled, force_decouple);
    // [stereo] scripted_pitch: a scripted shot of the game's own camera (a conversation, a
    // scripted move, a cutscene shown in 3D) is framed by its pitch; with the pitch dropped
    // the player looks past the action and has to search for it. Such a shot keeps the
    // camera's pitch. Its roll is dropped as before (roll never changes where the camera
    // points), and the follow camera and the camera modes stay level. v1.6 normally excludes
    // battles: its camera often pitches to frame enemies. Opt in to those scripted battle
    // shots with [stereo] scripted_pitch_battle (default 0, preserving v1.6 behavior).
    const bool scripted_pitch = s.scripted_pitch.load();
    player::set_battle_signal_wanted(scripted_pitch);
    const bool battle_allowed = s.scripted_pitch_battle.load() || !player::in_battle();
    // Preserve the original authored-camera test. Add the directly measured
    // LevelSequencePlayer.IsPlaying signal for DLC scenes whose camera is still
    // treated as a first-person/follow camera (force_decouple may be true).
    const bool event_sequence = player::event_sequence_playing();
    const bool scripted_tilt = scripted_pitch && decoupled &&
                               ((!force_decouple && player::scripted_camera() && battle_allowed) || event_sequence);
    if (scripted_tilt) base_rot.Roll = 0.0f;
    if (e == 0 && scripted_tilt != g.scripted_tilt) {
        g.scripted_tilt = scripted_tilt;
        if (scripted_tilt) ++g.scripted_tilts;
        try {
            if (scripted_tilt)
                log::info("stereo: scripted shot {}: the camera's pitch ({:.1f} deg) is applied to the eyes", g.scripted_tilts, base_rot.Pitch);
            else
                log::info("stereo: scripted shot {} ended: the view is level again", g.scripted_tilts);
        } catch (...) {
        }
    }
    math::EyeCameraInput in;
    in.camera_rotation = base_rot;
    in.camera_location = base_loc;
    in.units_per_metre = static_cast<double>(world_to_meters > 0 ? world_to_meters : 100.0f) * s.world_scale.load();
    // For an event sequence, override even first-person's force_decouple;
    // otherwise the new detector would never disable the pitch decoupling.
    in.decouple_pitch = (decoupled || force_decouple) && !scripted_tilt;
    if (v03_eye_snapshot) {
        log::info("DLCV03 pitch: tick={} SCREEN_PHASE=0 active={} config_decouple={} config_scripted_pitch={} "
                  "config_battle={} event={} scripted_camera={} force_decouple={} battle_allowed={} "
                  "scripted_tilt={} FINAL_decouple={} game_pitch={:.1f} base_pitch={:.1f}",
                  g.ticks, g_active.load() ? 1 : 0, decoupled ? 1 : 0,
                  scripted_pitch ? 1 : 0, s.scripted_pitch_battle.load() ? 1 : 0,
                  event_sequence ? 1 : 0, player::scripted_camera() ? 1 : 0,
                  force_decouple ? 1 : 0, battle_allowed ? 1 : 0,
                  scripted_tilt ? 1 : 0, in.decouple_pitch ? 1 : 0,
                  game_rot.Pitch, base_rot.Pitch);
    }
    in.positional = s.positional.load();
    in.eye = g.views[e].pose;
    in.head = g.frame.head;
    FRotator out_rot{};
    FVector out_loc{};
    math::compose_eye(in, out_rot, out_loc);
    g.cam_in[e] = in;
    g.built_loc[e] = out_loc;
    g.built_rot[e] = out_rot;
    g.units_per_metre = in.units_per_metre;

    if (e == 0) {
#if FF7VR_ENGINE_WITH_RENDER
        // The fade on the game's camera cuts: the game camera before the camera modes, in metres.
        {
            const double upm = world_to_meters > 0 ? static_cast<double>(world_to_meters) : 100.0;
            const float rot[2] = {game_rot.Pitch, game_rot.Yaw};
            const float loc[3] = {static_cast<float>(game_loc.X / upm), static_cast<float>(game_loc.Y / upm),
                                  static_cast<float>(game_loc.Z / upm)};
            render::NoteGameCamera(g.ticks, rot, loc, player::scripted_camera());
        }
#endif
        // The head's direction in the world, for head-directed movement: the eye base
        // composed with the head pose the same way as the eyes.
        ue::FRotator base_level = base_rot;
        if (in.decouple_pitch) base_level.Pitch = base_level.Roll = 0.0f;
        const ue::FRotator head_world =
            math::rotator_from_quat(math::normalize(math::mul(math::quat_from_rotator(base_level), math::xr_to_ue_quat(in.head.orientation))));
        head_move::publish(game_rot, head_world, force_decouple);
        // The rotation is FMinimalViewInfo::Rotation (+0xC) and its FOV follows at +0x18
        // (docs/re/engine.md section 5): the game camera's field of view, for the UI panel.
        ui_align::publish(game_rot, game_loc, reinterpret_cast<const float*>(rotation)[3], base_level, base_loc, in.head, in.units_per_metre,
                          in.positional);
        ++g.stereo_draws;
        g_scene_frames.fetch_add(1, std::memory_order_relaxed);
        g.views_built = true;
        if (g.logged_order < 3) {
            ++g.logged_order;
            try {
                log::info("stereo: views built {} UGameEngine::Tick (tick {}, frame {})", g.in_tick ? "inside" : "OUTSIDE",
                          g.ticks, g.views_frame_id);
            } catch (...) {
            }
        }
    }
    {
        std::lock_guard lock(g_diag_mutex);
        g.cam_rot = game_rot;
        g.cam_loc = game_loc;
        g.world_to_meters = world_to_meters;
        g.eye_rot[e] = out_rot;
        g.eye_loc[e] = out_loc;
    }
    if (g_settings.log_frames.load() > 0) {
        try {
            log::info("stereo: eye {} cam rot ({:.2f} {:.2f} {:.2f}) loc ({:.1f} {:.1f} {:.1f}) w2m {} -> rot ({:.2f} {:.2f} {:.2f}) "
                      "loc ({:.1f} {:.1f} {:.1f})",
                      e == 0 ? "L" : "R", game_rot.Pitch, game_rot.Yaw, game_rot.Roll, game_loc.X, game_loc.Y, game_loc.Z,
                      world_to_meters, out_rot.Pitch, out_rot.Yaw, out_rot.Roll, out_loc.X, out_loc.Y, out_loc.Z);
        } catch (...) {
        }
        if (e == 1) g_settings.log_frames.fetch_sub(1);
    }
    *rotation = out_rot;
    *location = out_loc;
}

FMatrix* GetStereoProjectionMatrix(const void*, FMatrix* out, EStereoscopicPass pass) {
    ++g_count.projection;
    const int e = eye_index(pass);
    const float near_plane = g_near_plane ? *g_near_plane : 10.0f;
    if (g.screen) {
        // Screen phase: a centred projection with the game camera's horizontal field of view
        // over the eye's whole view rect; the mirror's centre crop at the window's aspect ratio
        // then frames it like the flat game (same horizontal angle, same aspect).
        const double rw = g.rect_w ? g.rect_w : g.eye_w, rh = g.rect_h ? g.rect_h : g.eye_h;
        math::stereo_projection(math::centred_fov(g.screen_fov_deg, rw, rh), near_plane, *out);
    } else {
        math::stereo_projection(g.views[e].fov, near_plane, *out);
    }
    {
        std::lock_guard lock(g_diag_mutex);
        g.proj[e] = *out;
    }
    return out;
}

void InitCanvasFromView(void*, FSceneView*, UCanvas*) {}
bool Unknown8(void*) { return false; }

// The end of a stereo frame on the thread that owns the immediate context: hand the eye
// texture to the host and draw the desktop mirror. Appended to the engine's RHI command
// list from RenderTexture_RenderThread, so it runs after the frame's scene and before
// its Slate UI and Present (rhi_command.h). Static ring: the RHI thread is at most one
// frame behind the render thread, four slots leave ample room.
struct FrameEndCommand {
    rhi::Command base;
    EyeTexture eyes{};
    std::int64_t located_qpc = 0, late_qpc = 0;  // pose age at the hand-over
    ID3D11Texture2D* back_buffer = nullptr;
    mirror::Mode mirror = mirror::Mode::Off;
    bool screen = false;  // screen phase: the mirror only, nothing for the host
    std::atomic<bool> pending{false};
};
FrameEndCommand g_frame_end[4];
unsigned g_frame_end_next = 0;  // render thread only

void frame_end_execute(void*, rhi::Command* self) {
    auto* c = reinterpret_cast<FrameEndCommand*>(self);
    framelog::record(framelog::kRhiEnd);
    try {
        gpu_trace::frame_boundary(c->eyes.texture);
        bloom_fix::frame(c->eyes.texture);
#if FF7VR_ENGINE_WITH_DLSS
        // DLSS upscaling wrote the whole half (of the eye texture, or with [dlss] output =
        // runtime of its own texture at the runtime's size): the runtime and the mirror get it
        dlss::output_texture(c->eyes);
#endif
        if (c->located_qpc) {
            LARGE_INTEGER q, f;
            QueryPerformanceCounter(&q);
            QueryPerformanceFrequency(&f);
            const double ms = 1000.0 / static_cast<double>(f.QuadPart);
            late_update::note_handover(static_cast<double>(q.QuadPart - c->located_qpc) * ms,
                                       c->late_qpc ? static_cast<double>(q.QuadPart - c->late_qpc) * ms : -1.0);
        }
        if (StereoHost* h = g_host.load(); h && !c->screen) h->eye_texture_ready(c->eyes);
        if (c->mirror != mirror::Mode::Off)
            mirror::draw(c->eyes.texture, c->back_buffer, c->eyes.eyes[0], c->eyes.eyes[1], c->mirror);
    } catch (...) {
    }
    if (c->eyes.depth) {
        c->eyes.depth->Release();
        c->eyes.depth = nullptr;
    }
    ++g_count.frame_end_run;
    framelog::record(framelog::kRhiEndDone);
    c->pending.store(false, std::memory_order_release);
}

void RenderTexture_RenderThread(const void*, FRHICommandListImmediate* cmd_list, FRHITexture2D* back_buffer,
                                FRHITexture2D* src, FVector2D /*window_size*/) {
    framelog::record(framelog::kRenderEnd);
    ++g_count.render_texture;
    if (!src) return;
    ID3D11Texture2D* eye = native_texture(src);
    ID3D11Texture2D* bb = native_texture(back_buffer);
    if (!plausible_d3d_object(eye)) return;
    // Eye rects from the texture actually rendered this frame (the committed size may
    // already have moved on for the next frame).
    const auto* t = reinterpret_cast<const std::uint8_t*>(src);
    const std::uint32_t tw = *reinterpret_cast<const std::uint32_t*>(t + offsets::FRHITexture2D_SizeX);
    const std::uint32_t th = *reinterpret_cast<const std::uint32_t*>(t + offsets::FRHITexture2D_SizeY);
    g_count.rt_tex_w = tw;
    g_count.rt_tex_h = th;

    static ID3D11Texture2D* desc_tex = nullptr;
    static DXGI_FORMAT desc_fmt = DXGI_FORMAT_UNKNOWN;
    if (desc_tex != eye) {
        D3D11_TEXTURE2D_DESC d{};
        eye->GetDesc(&d);
        desc_tex = eye;
        desc_fmt = d.Format;
        g_count.rt_tex_format = static_cast<int>(d.Format);
        try {
            log::info("stereo: eye texture {}x{} (RHI size {}x{}), DXGI format {}", d.Width, d.Height, tw, th,
                      static_cast<int>(d.Format));
        } catch (...) {
        }
    }

    EyeTexture out;
    out.texture = eye;
    out.view_format = mirror::typed_view_format(desc_fmt);
    out.srgb_encoded = true;
    const std::uint32_t ew = tw / 2;
    const FrameEntry fe = fifo_pop();
    // The part of each half the frame's views rendered (render scale), else the whole half.
    const std::uint32_t rw = fe.rect_w && fe.rect_w <= ew ? fe.rect_w : ew;
    const std::uint32_t rh = fe.rect_h && fe.rect_h <= th ? fe.rect_h : th;
    out.eyes[0] = EyeRect{0, 0, rw, rh};
    out.eyes[1] = EyeRect{static_cast<std::int32_t>(ew), 0, rw, rh};
    out.frame_id = fe.stereo ? fe.frame_id : 0;
    out.views_valid = fe.stereo;
    out.views[0] = fe.views[0];
    out.views[1] = fe.views[1];
    out.latest_frame_id = g_latest_frame_id.load();

    FrameEndCommand& c = g_frame_end[g_frame_end_next];
    if (c.pending.load(std::memory_order_acquire)) {
        ++g_count.frame_end_failed;  // the RHI thread is far behind: skip this frame's hand-over
        return;
    }
    // The scene depth for the headset's depth layer, at the rects the views rendered (the
    // colour rects may change below with DLSS's output; the depth is scaled to them).
    StereoHost* host = g_host.load();
    if (fe.stereo && !fe.screen && host && host->depth_wanted()) {
        DXGI_FORMAT srv = DXGI_FORMAT_UNKNOWN;
        if (ID3D11Texture2D* d = scene_depth::acquire(tw, th, *reinterpret_cast<void* const*>(src), &srv)) {
            out.depth = d;  // released by the frame-end command
            out.depth_srv_format = srv;
            out.depth_rects[0] = out.eyes[0];
            out.depth_rects[1] = out.eyes[1];
            const float near_cm = g_near_plane ? *g_near_plane : 10.0f;
            out.depth_near_m = static_cast<float>(near_cm / (fe.units_per_metre > 0 ? fe.units_per_metre : 100.0));
        }
    }
    c.base.execute = &frame_end_execute;
    c.eyes = out;
    c.located_qpc = fe.stereo ? fe.located_qpc : 0;
    c.late_qpc = fe.stereo ? fe.late_qpc : 0;
    // In the screen phase the window is the screen's image: always the left eye's centre crop.
    const auto mode = fe.screen ? mirror::Mode::Crop : static_cast<mirror::Mode>(g_settings.mirror.load());
    c.mirror = plausible_d3d_object(bb) ? mode : mirror::Mode::Off;
    c.screen = fe.screen;
    c.back_buffer = bb;
    c.pending.store(true, std::memory_order_release);
    if (rhi::enqueue(cmd_list, &c.base)) {
        ++g_count.frame_end_queued;
        g_frame_end_next = (g_frame_end_next + 1) % (sizeof(g_frame_end) / sizeof(g_frame_end[0]));
    } else {
        if (c.eyes.depth) {
            c.eyes.depth->Release();
            c.eyes.depth = nullptr;
        }
        c.pending.store(false, std::memory_order_release);
        ++g_count.frame_end_failed;
    }
}

void GetOrthoProjection(const void*, std::int32_t rt_width, std::int32_t, float, FMatrix* out) {
    // Same as the engine's default: identity for the left half, shifted by half the
    // target width for the right half.
    for (int m = 0; m < 2; ++m)
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) out[m].M[r][c] = r == c ? 1.0f : 0.0f;
    out[1].M[3][0] = static_cast<float>(rt_width) * 0.5f;
}

void* Unknown11(void*) { return nullptr; }
void* GetRenderTargetManager(void*);
void* GetStereoLayers(void*) { return nullptr; }
void* DeviceDestructor(void* self, std::uint32_t) { return self; }

const StereoDeviceVtbl kDeviceVtbl{
    &IsStereoEnabled,
    &IsStereoEnabledOnNextFrame,
    &EnableStereo,
    &AdjustViewRect,
    &GetTextSafeRegionBounds,
    &CalculateStereoViewOffset,
    &GetStereoProjectionMatrix,
    &InitCanvasFromView,
    &Unknown8,
    &RenderTexture_RenderThread,
    &GetOrthoProjection,
    &Unknown11,
    &GetRenderTargetManager,
    &GetStereoLayers,
    &DeviceDestructor,
};

// ------------------------------------------------------------------ IStereoRenderTargetManager
bool ShouldUseSeparateRenderTarget(const void*) { return g_active.load(std::memory_order_acquire); }

// Game thread, every stereo frame, right before the views are drawn: the scene buffers of
// the frame about to be enqueued are sized from GSystemResolution (fixes.h).
void UpdateViewport(void*, bool, const FViewport*, void*) {
    if (g_active.load() && g.eye_w && g.eye_h)
        fixes::apply_system_resolution(static_cast<std::int32_t>(2 * g.eye_w), static_cast<std::int32_t>(g.eye_h));
}

void CalculateRenderTargetSize(void*, const FViewport*, std::uint32_t* sx, std::uint32_t* sy) {
    ++g_count.calc_rt_size;
    const std::uint64_t v = g_rt_size.load();
    const std::uint32_t w = unpack_w(v), h = unpack_h(v);
    if (w && h) {
        try {
            log::info("stereo: render target size {}x{} (window {}x{})", 2 * w, h, *sx, *sy);
        } catch (...) {
        }
        *sx = 2 * w;
        *sy = h;
    }
}

bool NeedReAllocateViewportRenderTarget(void*, const FViewport*) {
    if (g.want_w && g.want_h && (g.want_w != g.eye_w || g.want_h != g.eye_h)) {
        g.eye_w = g.want_w;
        g.eye_h = g.want_h;
        g_rt_size = pack(g.eye_w, g.eye_h);
        ++g_count.realloc_yes;
        return true;
    }
    return false;
}

bool NeedReAllocateDepthTexture(void*, const void*) { return false; }
std::uint32_t GetNumberOfBufferedFrames(const void*) { return 1; }
bool AllocateRenderTargetTexture(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint8_t, std::uint32_t,
                                 std::uint32_t, std::uint32_t, FTexture2DRHIRef*, FTexture2DRHIRef*, std::uint32_t) {
    return false;  // the engine allocates it at the size from CalculateRenderTargetSize
}
bool AllocateDepthTexture(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint8_t, std::uint32_t, std::uint32_t,
                          std::uint32_t, FTexture2DRHIRef*, FTexture2DRHIRef*, std::uint32_t) {
    return false;
}

const RenderTargetManagerVtbl kRtmVtbl{
    &ShouldUseSeparateRenderTarget,
    &UpdateViewport,
    &CalculateRenderTargetSize,
    &NeedReAllocateViewportRenderTarget,
    &NeedReAllocateDepthTexture,
    &GetNumberOfBufferedFrames,
    &AllocateRenderTargetTexture,
    &AllocateDepthTexture,
};

struct DeviceObject {
    const StereoDeviceVtbl* vtbl;
};
struct RtmObject {
    const RenderTargetManagerVtbl* vtbl;
};
DeviceObject g_device{&kDeviceVtbl};
RtmObject g_rtm{&kRtmVtbl};

void* GetRenderTargetManager(void*) { return g_active.load(std::memory_order_acquire) ? &g_rtm : nullptr; }

// Reference controller: the device lives for the whole process, so destruction is a no-op.
void ControllerDestroyObject(void*) {}
void* ControllerDestructor(void* self, std::uint32_t) { return self; }
const SharedReferenceControllerVtbl kControllerVtbl{&ControllerDestroyObject, &ControllerDestructor};
SharedReferenceController g_controller{&kControllerVtbl, 1, 1, &g_device};

void update_wanted_size() {
    StereoHost* h = g_host.load();
    std::uint32_t w = 0, hh = 0;
    // Until the host knows its size (an XR session may start later), use the fixed size.
    if ((h && h->eye_render_size(w, hh)) || (!g.want_w && g_fixed && g_fixed->eye_render_size(w, hh))) {
        w = std::clamp<std::uint32_t>(w, 64, 8192);
        hh = std::clamp<std::uint32_t>(hh, 64, 8192);
#if FF7VR_ENGINE_WITH_DLSS
        // [dlss] output = runtime: the engine renders at DLSS's input size, DLSS writes w x hh.
        dlss::engine_eye_size(w, hh);
#endif
        g.want_w = w;
        g.want_h = hh;
    }
}

// ------------------------------------------------------------------ render scale
// The share of each eye's half of the target that the views render (per axis). Fixed at
// [stereo] render_scale, or adjusted every few frames from the GPU time of the frames
// (dynamic resolution): down as soon as their average exceeds the budget (a share of the
// display's frame period), up slowly while it stays below 90 % of it. The eye target and
// the scene buffers keep their size, so a change reallocates nothing; the runtime gets
// the smaller image as the layer's sub-image and scales it to the display.
struct DynState {
    float scale = 1.0f;
    std::uint64_t last_samples = 0;
    int skip = 0;       // GPU samples to ignore after a change (they arrive a few frames late)
    float window[16]{};
    int n = 0;
    std::uint64_t last_change_tick = 0;
};
DynState g_dyn;  // game thread
std::atomic<float> g_dyn_scale{1.0f}, g_dyn_avg{0.0f}, g_dyn_budget{0.0f};
std::atomic<std::uint64_t> g_dyn_changes{0};

constexpr int kDynWindow = 10;         // frames per decision (their median: single slow frames do not move the scale)
constexpr int kDynSkipAfterChange = 20;  // frames ignored after a change: the engine reallocates view-sized buffers, a few slow frames
constexpr float kDynStep = 0.02f;      // scale granularity
constexpr float kDynUpHeadroom = 0.90f;
constexpr std::uint64_t kDynUpHold = 60;  // frames after a change before the scale may rise

void finish_render_scale(float s);

void update_render_scale(bool stereo) {
    const float max_s = std::clamp(g_settings.render_scale.load(), 0.3f, 1.0f);
    const float min_s = std::clamp(g_settings.dynres_min.load(), 0.3f, max_s);
    float s = g_dyn.scale;
    // The GPU time is averaged also while the scale is fixed, for `dynres` status (diagnostics in a headset session).
    const bool dynamic = g_settings.dynres.load();
    if (!dynamic) s = max_s;
    if (stereo) {
        float ms = 0, hz = 0;
        std::uint64_t samples = 0;
        StereoHost* h = g_host.load();
        if (h && h->gpu_frame_time(ms, samples, hz) && samples != g_dyn.last_samples && hz > 0) {
            g_dyn.last_samples = samples;
            if (g_dyn.skip > 0) {
                --g_dyn.skip;
            } else if (g_dyn.n < kDynWindow) {
                g_dyn.window[g_dyn.n++] = ms;
            }
            if (g_dyn.n >= kDynWindow) {
                const float budget = std::clamp(g_settings.dynres_target.load(), 0.3f, 1.2f) * 1000.0f / hz;
                std::sort(g_dyn.window, g_dyn.window + g_dyn.n);
                const float avg = g_dyn.window[g_dyn.n / 2];  // median
                g_dyn.n = 0;
                g_dyn_avg = avg;
                g_dyn_budget = budget;
                if (!dynamic) return finish_render_scale(s);
                // GPU time grows roughly with the pixel count, so with the square of the scale.
                const float fit = s * std::sqrt(budget / std::max(avg, 0.1f));
                float next = s;
                if (avg > budget)
                    next = std::max(fit, s - 0.10f);
                else if (avg < budget * kDynUpHeadroom && g.ticks - g_dyn.last_change_tick >= kDynUpHold)
                    next = std::min(fit, s + 0.04f);
                next = std::floor(next / kDynStep + 0.001f) * kDynStep;
                next = std::clamp(next, min_s, max_s);
                if (std::fabs(next - s) >= kDynStep * 0.5f) {
                    try {
                        log::info("dynres: scale {:.2f} -> {:.2f} (GPU median {:.2f} ms of {} frames, budget {:.2f} ms)", s, next, avg,
                                  kDynWindow, budget);
                    } catch (...) {
                    }
                    s = next;
                    g_dyn.last_change_tick = g.ticks;
                    g_dyn.skip = kDynSkipAfterChange;
                    ++g_dyn_changes;
                }
            }
        }
    }
    finish_render_scale(std::clamp(s, std::min(min_s, max_s), max_s));
}

void finish_render_scale(float s) {
    g_dyn.scale = s;
    g_dyn_scale = s;
    if (s >= 0.999f || !g.eye_w || !g.eye_h) {
        g.rect_w = g.rect_h = 0;
    } else {
        auto scaled = [s](std::uint32_t full) {
            const auto v = static_cast<std::uint32_t>(std::lround(full * s / 8.0) * 8);
            return std::clamp<std::uint32_t>(v, 64, full);
        };
        g.rect_w = scaled(g.eye_w);
        g.rect_h = scaled(g.eye_h);
    }
}

std::string dynres_status() {
    return std::format("ok dynres {} scale {:.2f} (render_scale {:.2f}, min {:.2f}, target {:.2f} of the frame period) rect {}x{} of {}x{}; "
                       "GPU median {:.2f} ms (last 10 measured frames) budget {:.2f} ms; changes {}",
                       g_settings.dynres.load() ? "on" : "off", g_dyn_scale.load(), g_settings.render_scale.load(),
                       g_settings.dynres_min.load(), g_settings.dynres_target.load(), g.rect_w ? g.rect_w : g.eye_w,
                       g.rect_h ? g.rect_h : g.eye_h, g.eye_w, g.eye_h, g_dyn_avg.load(), g_dyn_budget.load(), g_dyn_changes.load());
}

std::string dynres_command(std::string_view args) {
    std::vector<std::string> a;
    for (std::size_t i = 0; i < args.size();) {
        while (i < args.size() && args[i] == ' ') ++i;
        std::size_t j = i;
        while (j < args.size() && args[j] != ' ') ++j;
        if (j > i) a.emplace_back(args.substr(i, j - i));
        i = j;
    }
    auto num = [](const std::string& s, float& v) {
        try {
            v = std::stof(s);
            return std::isfinite(v);
        } catch (...) {
            return false;
        }
    };
    float v = 0;
    if (a.empty() || a[0] == "status") return dynres_status();
    if (a[0] == "on" || a[0] == "off") {
        g_settings.dynres = a[0] == "on";
        log::info("dynres: switched {}", a[0]);
        return dynres_status();
    }
    if (a.size() == 2 && num(a[1], v)) {
        if (a[0] == "scale" && v >= 0.3f && v <= 1.0f) g_settings.render_scale = v;
        else if (a[0] == "min" && v >= 0.3f && v <= 1.0f) g_settings.dynres_min = v;
        else if (a[0] == "target" && v >= 0.3f && v <= 1.2f) g_settings.dynres_target = v;
        else return "err value out of range";
        log::info("dynres: {} = {:.2f}", a[0], v);
        return dynres_status();
    }
    return "err usage: dynres [status] | on | off | scale <0.3-1> | min <0.3-1> | target <share of the frame period>";
}

}  // namespace

void configure_render_scale(const Config& cfg) {
    g_settings.render_scale = static_cast<float>(std::clamp(cfg.get_float("stereo", "render_scale", 1.0), 0.3, 1.0));
    g_settings.dynres = cfg.get_bool("stereo", "dynamic_resolution", false);
    g_settings.dynres_min = static_cast<float>(std::clamp(cfg.get_float("stereo", "dynamic_resolution_min", 0.75), 0.3, 1.0));
    g_settings.dynres_target = static_cast<float>(std::clamp(cfg.get_float("stereo", "dynamic_resolution_target", 0.85), 0.3, 1.2));
    g_settings.hold_target_seconds = static_cast<int>(std::clamp<long long>(cfg.get_int("stereo", "hold_target_seconds", 30), 0, 600));
    g_settings.screen_keeps_target = cfg.get_bool("stereo", "screen_keeps_target", true);
    log::info("dynres: render scale {:.2f}, dynamic resolution {} (min {:.2f}, target {:.2f} of the frame period)",
              g_settings.render_scale.load(), g_settings.dynres.load() ? "on" : "off", g_settings.dynres_min.load(),
              g_settings.dynres_target.load());
    dev_commands::add("dynres", "dynres [status] | on | off | scale <0.3-1> | min <0.3-1> | target <share>: render scale and dynamic resolution in stereo",
                      [](std::string_view args) { return dynres_command(args); });
    // Reflections per eye (fixes.h); its draw hook belongs to the post-process fixes.
    fixes::set_ssr_per_eye(cfg.get_bool("stereo", "ssr_per_eye", true));
    {
        // 3 (on, true, yes; the default): the right view's run drawn in place with the pass's
        // pixel shader patched, both eyes get their own reflections; 2: no screen-space
        // reflections in either eye; 1: the right view's run moved into place (its reflections
        // are wrong, for comparison); 0 (off, false, no): the right eye has none. See
        // docs/engine-module.md, "Reflections per eye" and the sections after it.
        std::string v = cfg.get_string("stereo", "ssr_fix", "3");
        for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        int mode = 3;
        if (v == "0" || v == "off" || v == "false" || v == "no") mode = 0;
        else if (v == "1") mode = 1;
        else if (v == "2") mode = 2;
        else if (v != "3" && v != "on" && v != "true" && v != "yes") log::warn("stereo: ssr_fix = '{}' not understood; using 3", v);
        fixes::set_ssr_fix(mode);
    }
    dev_commands::add("ssr", "ssr [status] | on | off | fix 0-3 | poison 0-3 | test equal|same|halves|shift|result | shader <prefix>: screen-space reflections per eye half, right-eye reflections fix",
                      [](std::string_view args) {
                          if (args == "on" || args == "off") fixes::set_ssr_per_eye(args == "on");
                          else if (args.size() == 5 && args.substr(0, 4) == "fix " && args[4] >= '0' && args[4] <= '3') fixes::set_ssr_fix(args[4] - '0');
                          else if (args.size() > 5 && args.substr(0, 5) == "test ") return fixes::ssr_test(std::string(args.substr(5)));
                          else if (args.size() == 8 && args.substr(0, 7) == "poison " && args[7] >= '0' && args[7] <= '3') fixes::set_ssr_poison(args[7] - '0');
                          else if (args.size() > 7 && args.substr(0, 7) == "shader ") return fixes::ssr_shader_dump(std::string(args.substr(7)));
                          else if (!args.empty() && args != "status") return std::string("err usage: ssr [status] | on | off | fix 0-3 | poison 0-3 | test equal|same|halves|shift|result | shader <prefix>");
                          return "ok " + fixes::ssr_status();
                      });
    fixes::set_hzb_skip(static_cast<int>(cfg.get_int("stereo", "hzb_skip", 0)));
    dev_commands::add("hzb", "hzb [status] | 0-4: the unread hierarchical depth chain (1 = not built; 2, 3, 4 = tests)",
                      [](std::string_view args) {
                          if (args.size() == 1 && args[0] >= '0' && args[0] <= '4') fixes::set_hzb_skip(args[0] - '0');
                          else if (!args.empty() && args != "status") return std::string("err usage: hzb [status] | 0-4");
                          return "ok " + fixes::hzb_status();
                      });
    {
        const std::string m = cfg.get_string("stereo", "tonemap_shift", "auto");
        bloom_fix::set_tonemap_shift(m == "0" || m == "off" ? 0 : m == "1" || m == "on" ? 1 : 2);
    }
    dev_commands::add("tonemapshift", "tonemapshift [0|1|2]: right view's tonemapping input shifted to the origin for Luma (2 = auto: while Luma is loaded)",
                      [](std::string_view args) {
                          if (args == "0" || args == "1" || args == "2") bloom_fix::set_tonemap_shift(args[0] - '0');
                          else if (!args.empty()) return std::string("err usage: tonemapshift [0|1|2]");
                          return "ok " + bloom_fix::tonemap_shift_status();
                      });
    bloom_fix::set_luma_dlss_allowed(cfg.get_bool("stereo", "luma_dlss", false));
    dev_commands::add("lumadlss", "lumadlss [0|1]: Luma's own DLSS while stereo renders (0 = its NGX calls refused, the default; 1 = allowed)",
                      [](std::string_view args) {
                          if (args == "0" || args == "1") bloom_fix::set_luma_dlss_allowed(args == "1");
                          else if (!args.empty()) return std::string("err usage: lumadlss [0|1]");
                          return "ok " + bloom_fix::luma_dlss_status();
                      });
}

Settings& settings() { return g_settings; }

void init(float* near_plane, bool start_active, const FixedStereoHost::Options& fixed) {
    g_near_plane = near_plane;
    if (!g_fixed) g_fixed = new FixedStereoHost(fixed);
    if (!g_host.load()) g_host = g_fixed;
    update_wanted_size();
    g.eye_w = g.want_w;
    g.eye_h = g.want_h;
    g_rt_size = pack(g.eye_w, g.eye_h);
    // Views to use until the first frame from the host.
    GameFrame f;
    g_fixed->begin_game_frame(false, f);
    if (f.views_valid) {
        g.views[0] = f.views[0];
        g.views[1] = f.views[1];
    }
    g_wanted = start_active;
    // Stereo starts with the first engine frame the host confirms (tick_begin).
    g_active = false;
}

ue::SharedPtrRaw shared_ptr() { return ue::SharedPtrRaw{&g_device, &g_controller}; }
const void* vtable() { return &kDeviceVtbl; }

void set_host(StereoHost* host) {
    g_host = host ? host : g_fixed;
    log::info("stereo: host {}", host ? "attached" : "reset to fixed values");
}
StereoHost* host() { return g_host.load(); }
FixedStereoHost* fixed_host() { return g_fixed; }

void request_active(bool on) {
    if (g_wanted.exchange(on) != on) log::info("stereo: switched {} (from the next frame)", on ? "on" : "off");
}
bool active() { return g_active.load(); }
bool presenting() { return g_active.load() && !g_screen.load(std::memory_order_acquire); }
bool screen_phase() { return g_screen.load(std::memory_order_acquire); }

bool last_listener_pose(FVector& location, FRotator& rotation, std::uint64_t& frame) {
    std::lock_guard lock(g_diag_mutex);
    if (g.stereo_draws == 0) return false;
    location = FVector{(g.eye_loc[0].X + g.eye_loc[1].X) * 0.5f, (g.eye_loc[0].Y + g.eye_loc[1].Y) * 0.5f,
                       (g.eye_loc[0].Z + g.eye_loc[1].Z) * 0.5f};
    rotation = g.eye_rot[0];
    frame = g.stereo_draws;
    return true;
}
bool wanted() { return g_wanted.load(); }
std::uint64_t scene_frames() { return g_scene_frames.load(std::memory_order_relaxed); }
float render_scale_now() { return g_dyn_scale.load(std::memory_order_relaxed); }

// Screen phase: nothing waits for the headset's frames (the render module paces only its
// screen layer), so the engine would render its two eye views as fast as the card allows.
// Hold the game thread to the headset's refresh rate instead, as the XR frame wait does in
// stereo. Game thread only.
void screen_pace() {
    float ms = 0, hz = 0;
    std::uint64_t samples = 0;
    StereoHost* h = g_host.load();
    if (h) h->gpu_frame_time(ms, samples, hz);
    if (!(hz >= 30.0f && hz <= 500.0f)) hz = 72.0f;
    static std::int64_t next = 0, freq = 0;
    if (!freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
    }
    const auto period = static_cast<std::int64_t>(static_cast<double>(freq) / hz);
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    std::int64_t now = q.QuadPart;
    if (next == 0 || now - next > 4 * period || next - now > 2 * period) {
        next = now + period;  // first frame of a phase, or far behind: start over from now
        return;
    }
    while (now < next) {
        const std::int64_t left_ms = (next - now) * 1000 / freq;
        if (left_ms >= 2) Sleep(static_cast<DWORD>(left_ms - 1));
        else SwitchToThread();
        QueryPerformanceCounter(&q);
        now = q.QuadPart;
    }
    next += period;
}

void tick_begin() {
    if (g.screen) screen_pace();
    if (framelog::g_on.load(std::memory_order_relaxed)) {
        float gpu_ms = 0, hz = 0;
        std::uint64_t samples = 0;
        if (StereoHost* h = g_host.load()) h->gpu_frame_time(gpu_ms, samples, hz);
        framelog::record(framelog::kTickBegin, gpu_ms, samples);
    }
    g.in_tick = true;
    g.views_built = false;
    ++g.ticks;
    const bool wanted = g_wanted.load();
    bool host_stereo = false, host_screen = false, host_session = false;
    g.frame_has_views = false;
    update_wanted_size();
    if (StereoHost* h = g_host.load()) {
        GameFrame f;
        h->begin_game_frame(wanted, f);
        framelog::record(framelog::kHostDone);
        ++g_count.host_frames;
        if (f.views_valid && !(usable(f.views[0]) && usable(f.views[1]) && usable(f.head))) {
            // Keep the last good views and head; the image is still handed over with the
            // views it was rendered with, so the runtime re-projects it correctly.
            if (g.unusable_views++ < 5 || (g.unusable_views & 1023) == 0)
                log::warn("stereo: unusable views from the host (frame {}, {} so far): the last good views are kept", f.frame_id,
                          g.unusable_views);
            f.views[0] = g.views[0];
            f.views[1] = g.views[1];
            f.head = g.frame.head;
        }
        g.frame = f;
        if (f.views_valid) {
            g.views[0] = f.views[0];
            g.views[1] = f.views[1];
            g.views_frame_id = f.frame_id;
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            g.located_qpc = q.QuadPart;
            g.frame_has_views = true;
            if (f.frame_id) g_latest_frame_id = f.frame_id;
        }
        host_stereo = f.stereo;
        host_screen = f.screen;
        host_session = f.session;
    }
    bool frame_stereo = false;
    // [stereo] screen_keeps_target: when stereo is switched off (a movie, a cutscene, the
    // stereo key, `stereo off`) or the host shows its screen while the engine renders stereo,
    // the engine keeps rendering its eye target with a flat view instead of going mono, so
    // nothing is released and allocated again (about 1.1-1.3 GB at headset sizes) when the
    // flat phase ends.
    const bool keep = g_settings.screen_keeps_target.load(std::memory_order_relaxed) && g_active.load();
    const bool screen_wanted = keep && (!wanted || host_screen);
    bool screen = false;
    if (wanted && host_stereo) {
        frame_stereo = true;
        if (g.host_gap > kHoldFrames) {
            const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - g.gap_since).count();
            g.longest_hold_s = std::max(g.longest_hold_s, s);
            log::info("stereo: frames from the headset again after {:.1f} s ({} frames rendered with the last views); the eye target was kept", s,
                      g.host_gap);
        }
        g.host_gap = 0;
    } else if (screen_wanted && host_session) {
        frame_stereo = true;
        screen = true;
        g.host_gap = 0;
    } else if ((wanted || screen_wanted) && g_active.load()) {
        // No frame from the host this time (a late XR frame, a hitch, the runtime reconnecting):
        // keep the eye target and render with the last views instead of flipping the engine to
        // mono and back.
        const auto now = std::chrono::steady_clock::now();
        if (g.host_gap == 0) {
            g.gap_since = now;
            ++g.holds;
        }
        ++g.host_gap;
        const double held_s = std::chrono::duration<double>(now - g.gap_since).count();
        const int limit_s = std::max(0, g_settings.hold_target_seconds.load(std::memory_order_relaxed));
        if (g.host_gap <= kHoldFrames || held_s <= limit_s) {
            frame_stereo = true;
            screen = screen_wanted;
            ++g.held_frames;
            if (g.host_gap == kHoldFrames + 1)
                log::info("stereo: no frames from the headset for {} frames: rendering with the last views for up to {} s before the eye target "
                          "is released ([stereo] hold_target_seconds)",
                          kHoldFrames, limit_s);
        } else {
            ++g.holds_expired;
            g.longest_hold_s = std::max(g.longest_hold_s, held_s);
            log::info("stereo: no frames from the headset for {:.1f} s ({} frames): switching to mono, the eye target is released", held_s, g.host_gap);
        }
    }
    if (frame_stereo != g_active.load()) {
        if (frame_stereo) {
            // The eye target is (re)allocated at the committed size when the engine
            // switches to the separate render target this frame.
            g.eye_w = g.want_w;
            g.eye_h = g.want_h;
            g_rt_size = pack(g.eye_w, g.eye_h);
            fixes::set_view_rect_patch(true);
            fixes::light_fix_stereo(true);
            fixes::vr_window_enter();
            cvar::stereo_overrides(true);
        } else {
            fixes::restore_system_resolution();
            fixes::set_view_rect_patch(false);
            fixes::light_fix_stereo(false);
            cvar::stereo_overrides(false);
            g.host_gap = 0;
        }
        g_active = frame_stereo;
        ++g.transitions;
        if (g.transitions <= 20 || g.transitions % 100 == 0)
            log::info("stereo: rendering {} from tick {} (eye {}x{}, transition {})", frame_stereo ? "STEREO" : "mono", g.ticks,
                      g.eye_w, g.eye_h, g.transitions);
    }
    if (screen != g.screen) {
        const auto now = std::chrono::steady_clock::now();
        if (screen) {
            ++g.screen_phases;
            g.screen_since = now;
            log::info("stereo: screen phase {} from tick {}: {}; the eye target ({}x{}) is kept, the screen shows the left eye's flat view",
                      g.screen_phases, g.ticks, wanted ? "the host shows its screen" : "stereo switched off", g.eye_w, g.eye_h);
        } else {
            log::info("stereo: screen phase {} ended at tick {} after {:.1f} s: {}", g.screen_phases, g.ticks,
                      std::chrono::duration<double>(now - g.screen_since).count(),
                      frame_stereo ? "stereo again" : "mono (the eye target is released)");
        }
    }
    g.screen = screen;
    g_screen.store(screen, std::memory_order_release);
    if (screen) ++g.screen_frames;
    if (StereoHost* h = g_host.load()) h->set_screen_from_eyes(screen);
    update_render_scale(frame_stereo);
    if (frame_stereo)
        fixes::apply_system_resolution(static_cast<std::int32_t>(2 * g.eye_w), static_cast<std::int32_t>(g.eye_h));
    g_timer.tick(frame_stereo);
    fixes::hzb_tick();
    framelog::record(framelog::kTickBeginDone);
}

void tick_end() {
    framelog::record(framelog::kTickEnd);
    g.in_tick = false;
    // Mono frames have no separate target, so the render thread consumes nothing for them.
    if (g_active.load()) {
        FrameEntry e;
        e.frame_id = g.frame_has_views ? g.views_frame_id : 0;
        e.stereo = g.views_built;
        e.screen = g.screen;
        e.views[0] = g.views[0];
        e.views[1] = g.views[1];
        e.rect_w = g.rect_w;
        e.rect_h = g.rect_h;
        for (int i = 0; i < 2; ++i) {
            e.cam_in[i] = g.cam_in[i];
            e.loc[i] = g.built_loc[i];
            e.rot[i] = g.built_rot[i];
        }
        e.located_qpc = g.frame_has_views ? g.located_qpc : 0;
        e.units_per_metre = g.units_per_metre;
        fifo_push(e);
    }
}

std::string status() {
    const std::uint64_t v = g_rt_size.load();
    std::string host_desc = g_host.load() == g_fixed && g_fixed ? g_fixed->describe() : std::string("host: render module");
    return std::format(
        "wanted={} active={} eye={}x{} want={}x{} rt_texture={}x{} fmt={} mirror={} scale={:.2f} decouple_pitch={} scripted_pitch={} scripted_tilt={} scripted_tilts={} positional={} "
        "ticks={} stereo_draws={} transitions={} view_offset_calls={} proj_calls={} rect_calls={} render_texture_calls={} "
        "rt_size_calls={} reallocs={} frame_end_queued={} frame_end_run={} frame_end_failed={} fifo_dropped={} held_frames={} unusable_views={} "
        "holds={} holds_expired={} longest_hold={:.1f}s hold_target_seconds={} screen_keeps_target={} screen={} screen_phases={} screen_frames={} screen_fov={:.1f} "
        "sysres={} latest_frame={} frame_ms_avg={:.2f} p50={:.2f} p95={:.2f} max={:.2f} (n={}, {}) | {}",
        g_wanted.load() ? 1 : 0, g_active.load() ? 1 : 0, unpack_w(v), unpack_h(v), g.want_w, g.want_h, g_count.rt_tex_w.load(),
        g_count.rt_tex_h.load(),
        g_count.rt_tex_format.load(), mirror::to_string(static_cast<mirror::Mode>(g_settings.mirror.load())),
        g_settings.world_scale.load(), g_settings.decouple_pitch.load() ? 1 : 0, g_settings.scripted_pitch.load() ? 1 : 0,
        g.scripted_tilt ? 1 : 0, g.scripted_tilts, g_settings.positional.load() ? 1 : 0, g.ticks,
        g.stereo_draws, g.transitions, g_count.view_offset.load(), g_count.projection.load(), g_count.adjust_rect.load(),
        g_count.render_texture.load(), g_count.calc_rt_size.load(), g_count.realloc_yes.load(), g_count.frame_end_queued.load(),
        g_count.frame_end_run.load(), g_count.frame_end_failed.load(), g_fifo_dropped.load(), g.held_frames, g.unusable_views,
        g.holds, g.holds_expired, g.longest_hold_s, g_settings.hold_target_seconds.load(), g_settings.screen_keeps_target.load() ? 1 : 0,
        g_screen.load() ? 1 : 0, g.screen_phases, g.screen_frames, g.screen_fov_deg,
        fixes::system_resolution_overridden() ? 1 : 0, g_latest_frame_id.load(), g_timer.last_avg, g_timer.last_p50, g_timer.last_p95,
        g_timer.last_max, g_timer.last_n, g_timer.last_window_stereo ? "stereo" : "mixed/mono", host_desc);
}

std::string framelog_command(const std::vector<std::string>& a) { return framelog::command(a); }

std::size_t late_candidates(LateCandidate* out, std::size_t max) {
    std::lock_guard lock(g_fifo_mutex);
    std::size_t n = 0;
    for (std::size_t i = 0; i < g_fifo_count && n < max; ++i) {
        const FrameEntry& e = g_fifo[(g_fifo_head + i) % g_fifo.size()];
        if (!e.stereo || e.screen || !e.frame_id) continue;  // views held from an earlier frame (or a flat view): no XR frame to locate for
        LateCandidate& c = out[n++];
        c.frame_id = e.frame_id;
        for (int k = 0; k < 2; ++k) {
            c.in[k] = e.cam_in[k];
            c.loc[k] = e.loc[k];
            c.rot[k] = e.rot[k];
            c.views[k] = e.views[k];
        }
    }
    return n;
}

bool late_commit(std::uint64_t frame_id, const FVector& left_origin, const HostView views[2], std::int64_t qpc) {
    std::lock_guard lock(g_fifo_mutex);
    for (std::size_t i = 0; i < g_fifo_count; ++i) {
        FrameEntry& e = g_fifo[(g_fifo_head + i) % g_fifo.size()];
        if (!e.stereo || e.frame_id != frame_id || e.loc[0].X != left_origin.X || e.loc[0].Y != left_origin.Y || e.loc[0].Z != left_origin.Z)
            continue;
        e.views[0] = views[0];
        e.views[1] = views[1];
        e.late_qpc = qpc;
        return true;
    }
    return false;
}

std::string last_views() {
    std::lock_guard lock(g_diag_mutex);
    auto m = [](const FMatrix& p) {
        return std::format("[{:.4f} {:.4f} {:.4f} {:.4f} | {:.4f} {:.4f} | {:.3f}]", p.M[0][0], p.M[1][1], p.M[2][0], p.M[2][1],
                           p.M[2][3], p.M[3][2], 0.0);
    };
    return std::format(
        "camera rot ({:.3f} {:.3f} {:.3f}) loc ({:.2f} {:.2f} {:.2f}) w2m {} | L rot ({:.3f} {:.3f} {:.3f}) loc ({:.2f} {:.2f} "
        "{:.2f}) proj {} | R rot ({:.3f} {:.3f} {:.3f}) loc ({:.2f} {:.2f} {:.2f}) proj {}",
        g.cam_rot.Pitch, g.cam_rot.Yaw, g.cam_rot.Roll, g.cam_loc.X, g.cam_loc.Y, g.cam_loc.Z, g.world_to_meters, g.eye_rot[0].Pitch,
        g.eye_rot[0].Yaw, g.eye_rot[0].Roll, g.eye_loc[0].X, g.eye_loc[0].Y, g.eye_loc[0].Z, m(g.proj[0]), g.eye_rot[1].Pitch,
        g.eye_rot[1].Yaw, g.eye_rot[1].Roll, g.eye_loc[1].X, g.eye_loc[1].Y, g.eye_loc[1].Z, m(g.proj[1]));
}

}  // namespace ff7vr::engine::device
