#pragma once
// Our IStereoRendering device and IStereoRenderTargetManager, as plain function tables
// with static storage (see stereo_abi.h and docs/re/stereo-hook-plan.md).
//
// Threads: the engine calls the device from the game thread (camera, view rects,
// reallocation decisions) and from the render thread (render target size, the eye texture).
// State that both threads read is kept in atomics; state that only the game thread uses
// is latched once per frame at the start of UGameEngine::Tick.

#include "fixed_host.h"
#include "mirror.h"
#include "ue_math.h"

#include "ff7vr/engine/stereo_abi.h"
#include "ff7vr/engine/stereo_host.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ff7vr::engine::device {

struct Settings {
    std::atomic<float> world_scale{1.0f};      // multiplies the world's WorldToMeters (head motion, IPD)
    std::atomic<bool> decouple_pitch{true};    // drop the game camera's pitch and roll
    // [stereo] scripted_pitch (with decoupled pitch): a scripted shot of the game's own camera
    // keeps the camera's pitch, so it points where the game frames it; roll is still dropped.
    // By default the effect is disabled in battles, as in the original v1.6.
    std::atomic<bool> scripted_pitch{true};
    std::atomic<bool> scripted_pitch_battle{false};  // opt in: scripted camera pitch during battles
    std::atomic<bool> positional{true};        // apply head position (false: rotation and IPD only)
    std::atomic<int> mirror{static_cast<int>(mirror::Mode::Crop)};
    std::atomic<int> log_frames{0};            // log the eye cameras of the next N stereo frames
    std::atomic<bool> swap_rects{false};       // test: right eye in the left half of the target, left eye in the right half
    std::atomic<int> frame_window_ms{10000};   // length of a frame time measurement window
    std::atomic<bool> frame_window_reset{false};  // start a new window at the next frame (discards the current one)
    // Rendered share of each eye target (per axis). The eye target and the scene buffers
    // keep their size; only the view rects shrink, so a change costs no reallocation.
    std::atomic<float> render_scale{1.0f};        // fixed value, and the upper bound of the dynamic one
    std::atomic<bool> dynres{false};              // adjust the share each frame to hold the GPU frame time
    std::atomic<float> dynres_min{0.75f};         // lower bound of the dynamic share
    std::atomic<float> dynres_target{0.85f};      // GPU frame time to hold, as a share of the display's frame period
    // [stereo] hold_target_seconds: how long stereo rendering (and with it the eye target and the
    // scene buffers at the eye size) is kept while the host has no frames, e.g. while the
    // headset's runtime reconnects. At least 45 frames either way.
    std::atomic<int> hold_target_seconds{30};
    // [stereo] screen_keeps_target (default 1): stereo switched off while the engine renders
    // stereo keeps the eye target and shows a flat view on the virtual screen (the screen
    // phase) instead of rendering mono; 0 = mono as before (the eye target is released).
    std::atomic<bool> screen_keeps_target{true};
};
Settings& settings();

// [stereo] render_scale, dynamic_resolution* from the ini, and the `dynres` dev command.
void configure_render_scale(const Config& cfg);

void init(float* near_plane, bool start_active, const FixedStereoHost::Options& fixed);

// The objects to store in UEngine::StereoRenderingDevice (object, reference controller).
ue::SharedPtrRaw shared_ptr();
const void* vtable();

// Host providing eye size and views (nullptr = built-in fixed values).
void set_host(StereoHost* host);
StereoHost* host();
FixedStereoHost* fixed_host();  // the built-in host (for dev commands)

// Stereo on/off, applied at the start of the next engine frame. Any thread.
void request_active(bool on);
bool wanted();  // switched on
bool active();  // the current frame renders in stereo (wanted and the host can show it)
// The current frame renders stereo and the headset shows it in 3D: active() outside the
// screen phase. In the screen phase ([stereo] screen_keeps_target) the engine still renders
// its eye target (active() is true) but with the game's flat camera in both eyes, shown on
// the virtual screen; camera modes, snap turn and the UI panel's alignment are off as in mono.
bool presenting();
bool screen_phase();
// Any thread: stereo frames whose eye views were built so far (the 3D scene rendered; none
// on loading screens and movies), and the render scale in effect ([stereo] render_scale or
// the dynamic resolution's current scale).
std::uint64_t scene_frames();
float render_scale_now();
// The last stereo frame's listener pose: the centre between the two eye cameras and the
// left eye camera's rotation (headset included); `frame` counts stereo frames. False
// before the first stereo frame.
bool last_listener_pose(ue::FVector& location, ue::FRotator& rotation, std::uint64_t& frame);

// Game thread, from the UGameEngine::Tick hook.
void tick_begin();
void tick_end();

std::string status();
std::string last_views();

// Dev command `stereo framelog start | stop <csv>` (arguments as split by the command parser,
// a[0] = "stereo", a[1] = "framelog").
std::string framelog_command(const std::vector<std::string>& a);

// Late update (late_update.h). A queued stereo frame: its host frame id, the eye cameras
// built for it (the inputs of math::compose_eye and the results) and its views.
struct LateCandidate {
    std::uint64_t frame_id = 0;
    math::EyeCameraInput in[2]{};
    ue::FVector loc[2]{};
    ue::FRotator rot[2]{};
    HostView views[2]{};
};
// Render thread: the stereo frames queued for the render thread (oldest first), at most max.
std::size_t late_candidates(LateCandidate* out, std::size_t max);
// Render thread: the frame `frame_id` whose left eye was built at `left_origin` was
// rendered with `views` (located at QPC `qpc`): they are handed over with its image.
bool late_commit(std::uint64_t frame_id, const ue::FVector& left_origin, const HostView views[2], std::int64_t qpc);

}  // namespace ff7vr::engine::device
