/*
 * Starlight colour remapping for Elite Dangerous (Odyssey).
 *
 * WHERE THE DATA LIVES (from Win64/EffectsBinary, all 976 effects agree):
 *
 * b1 = GlobalViewData, one fixed layout for every shader (5352 bytes):
 *   gStellarBodyPosition        float3      byte 2004  (c125.yzw)  per-draw
 *   gLightingToClipMatrixT      float4[4]   byte 4304  (c269..c272)
 *   gDirectionalLightDir        float4[2]   byte 4640  (c290, c291)
 *   gDirectionalLightColour     float4[2]   byte 4672  (c292, c293)
 *   Forward shaders light with  dot(N, -dir[i]) * colour[i]  for i = 0, 1:
 *   the engine natively lights binary systems with two stars.
 *
 *   gAtmosphereDirectionalLightColour float4 byte 416 (c26), planet sky LUT
 *   This buffer drives forward shading, atmospheres and fog only.
 *
 * g_CullingBuffer_DirectionalLight: raw (ByteAddress) buffer read by the
 * clustered/deferred lighting that lights ships, stations, terrain and
 * planet surfaces. One 48-byte record per directional light, count in
 * g_numDirectionalLights (b1 c244.y):
 *   +0  float3 colour   (shaders multiply by 1/pi)
 *   +16 float3 direction (camera space)
 *   Records are recognised by their colour: a bit-exact copy of a b1 light
 *   colour. The same goes for every other buffer the engine copies the
 *   light colour into (a 784-byte cbuffer, per-terrain-patch sun records).
 *
 * b0 = __shared_f3d_globals (per object). For every star effect:
 *   gObjectToClipMatrix         float4[4]   c4..c7 (rows)
 *
 * b2 = __f3dxLocalConstantBuffer (per effect), the star's own colours:
 *   StarOpaqueNoise (surface)   gStarColour c0, gStarArtistColour c1
 *   SunHotspotQuad              gStarColour c0, gStarArtistColour c1
 *   SunBillboardGlow (corona)   gCoronaArtistColour c1.xyz
 *   SunLensFlareBillboard       gStarLensFlareColour c0.yzw
 *   SunEdgeBillboards           gStarEdgeColour c0.xyz
 *
 * WHICH STAR IS THE LIGHT: the light direction and every star draw are
 * projected into the same clip space, the light via
 * gLightingToClipMatrixT * (-dir, 0) (its vanishing point), the star via
 * its own gObjectToClipMatrix * (centre, 1). Matching homogeneous (x, y, w)
 * directions identifies the star without knowing any world/lighting space.
 * The match is remembered while the light direction moves continuously, so
 * it survives the star going off-screen.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <windows.h>

#include <shlobj.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <tuple>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <deps/imgui/imgui.h>
#include <include/reshade.hpp>

#include "../../utils/settings.hpp"

namespace elitedangerous::starlight {

// ---- layout ----------------------------------------------------------------
// Read from the game's shader archives (ed_starlight_layout.py). The 9 Dec 2026
// game update removed one float4 before g_numDirectionalLights: everything
// from there on moved down 16 bytes, and the size check then rejected every
// buffer, so no light was ever found. After a game update, re-run the tool.
namespace gvd {
constexpr uint64_t kSize = 5352;                // struct size; ByteWidth rounds up
constexpr uint64_t kMaxSize = kSize + 1024;     // tolerance for padding/versions
constexpr uint64_t kBodyPosition = 2004;        // float3
constexpr uint64_t kLightingToClipT = 4304;     // 4 x float4
constexpr uint64_t kLightDir = 4640;            // 2 x float4
constexpr uint64_t kLightColour = 4672;         // 2 x float4
constexpr uint64_t kAtmosphereLightColour = 416;  // float4
}  // namespace gvd
namespace light_list {
constexpr uint64_t kScanMax = 8ull << 20;  // diagnostic scan: buffers up to 8 MB
constexpr uint64_t kAutoMax = 4096;        // continuous patching: small buffers, every write
// Larger buffers are patched on every write once their kind (size, usage) is
// known to hold light colours. Atmospheric planets keep per-terrain-patch sun
// records (direction, colour, ...) in ~320 KB structured buffers, found by a
// scan. To find them without the manual scan, every kDiscoveryPeriod frames
// up to kDiscoveryBytes of unknown mid-size buffer writes are searched too.
constexpr uint64_t kHotMax = 1ull << 20;
constexpr uint64_t kDiscoveryBytes = 1ull << 20;
constexpr uint64_t kDiscoveryPeriod = 30;
}  // namespace light_list
constexpr uint64_t kSharedObjectToClip = 64;    // b0 c4..c7
constexpr uint64_t kSmallBufferMax = 1024;      // b0/b2 are copied whole

enum class StarFx : uint8_t { Surface,
                              Hotspot,
                              Corona,
                              Flare,
                              Edge,
                              Count };
inline const char* FxName(StarFx fx) {
  switch (fx) {
    case StarFx::Surface: return "Surface";
    case StarFx::Hotspot: return "Hotspot";
    case StarFx::Corona:  return "Corona";
    case StarFx::Flare:   return "LensFlare";
    case StarFx::Edge:    return "Edge";
    default:              return "?";
  }
}
// Preference when one light was matched by several draws in a frame.
inline int FxRank(StarFx fx) {
  switch (fx) {
    case StarFx::Surface: return 0;
    case StarFx::Hotspot: return 1;
    case StarFx::Corona:  return 2;
    case StarFx::Flare:   return 3;
    default:              return 4;
  }
}

struct StarShader {
  StarFx fx;
  uint32_t colour_offset;  // byte offset of the star colour inside b2
};
// CRC32 of the pixel shader bytecode (same hash RenoDX uses).
// The surface shader (StarOpaqueNoise) never reads gStarColour/gStarArtistColour:
// its output is pDiffuseTexture * gStarBaseColourWeight * gStarOverallBrightness
// (+ gStarBurnTexture in variant _1); hotspot = texture * gStarArtistColour,
// corona = gCoronaArtistColour. The constant below is therefore only the
// class signature and the fallback colour; the seen colour is measured from
// the rendered frame (StarProbe).
inline const std::unordered_map<uint32_t, StarShader> kStarShaders = {
    {0xB0ED86B7, {StarFx::Surface, 16}},  // ps_StarOpaqueNoise_Forward0_0_0_0  gStarArtistColour
    {0x7AE10FE9, {StarFx::Surface, 16}},  // ps_StarOpaqueNoise_Forward0_0_0_1
    {0x4DDB27E8, {StarFx::Hotspot, 16}},  // ps_SunHotspotQuad_Forward0_0_0     gStarArtistColour
    {0xDC21D860, {StarFx::Corona, 16}},   // ps_SunBillboardGlow_Forward0_0     gCoronaArtistColour
    {0xF1CBC91F, {StarFx::Corona, 16}},   // ps_SunBillboardGlow_Forward0_1
    {0x509F27CB, {StarFx::Flare, 4}},     // ps_SunLensFlareBillboard_Forward0_0 gStarLensFlareColour
    {0xA6457BFD, {StarFx::Flare, 4}},     // ps_SunLensFlareBillboard_Forward0_1
    {0x82FC416E, {StarFx::Edge, 0}},      // ps_SunEdgeBillboards_Forward0_0_0_0 gStarEdgeColour
};

// ---- settings --------------------------------------------------------------
struct Config {
  float mode = 1.f;  // 0 vanilla, 1 star colour, 2 class table
  float strength = 1.f;
  float saturation = 1.f;  // chroma multiplier, kNaturalChroma at slider 100
  float match_degrees = 0.75f;
  float auto_learn = 1.f;
  float probe_log = 0.f;
  float detection = 0.f;  // 0 star draws (default), 1 journal + engine (test mode, dev build only, starlight_experiment.hpp)
};
inline Config config;
// The chroma multiplier at Saturation 100, the natural look (slider setting
// StarlightTintChroma). Per-class saturation limits are set at this point.
constexpr float kNaturalChroma = 0.5f;

// ---- small maths -----------------------------------------------------------
struct Rgb {
  float r = 0, g = 0, b = 0;
};
inline float Luma(const Rgb& c) { return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b; }
inline bool Finite(const float* v, int n) {
  for (int i = 0; i < n; ++i)
    if (!std::isfinite(v[i])) return false;
  return true;
}
inline Rgb Saturate(const Rgb& c, float s) {
  const float y = Luma(c);
  return {std::max(0.f, y + (c.r - y) * s), std::max(0.f, y + (c.g - y) * s), std::max(0.f, y + (c.b - y) * s)};
}
inline float CosXYW(const float a[4], const float b[4]) {
  const float d = a[0] * b[0] + a[1] * b[1] + a[3] * b[3];
  const float la = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[3] * a[3]);
  const float lb = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[3] * b[3]);
  return (la > 0 && lb > 0) ? d / (la * lb) : -2.f;
}

// Chromaticity signature, independent of brightness.
inline std::string SignatureKey(StarFx fx, const Rgb& c) {
  const float s = c.r + c.g + c.b;
  if (!(s > 0.f)) return {};
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%s:%.3f,%.3f", FxName(fx), c.r / s, c.g / s);
  return buf;
}

// ---- buffer shadows --------------------------------------------------------
struct GvdFields {
  float dir[2][4];
  float colour[2][4];
  float to_clip_t[4][4];
  float body_pos[3];
};

// Extra GlobalViewData fields read only by the experimental detection
// (starlight_experiment.hpp); filled only while it is selected.
struct GvdExtra {
  bool valid = false;
  float local_star[3][4] = {};  // gLocalStarDirectionSize1..3
  float local_info[4] = {};     // gLocalStarAdditionalInfo
  float body_radius = 0.f;      // gStellarBodyRadius
  float camera[3] = {};         // gCameraPos
};

struct BufferShadow {
  uint64_t size = 0;
  bool is_gvd = false;
  uint8_t* mapped = nullptr;
  std::vector<uint8_t> bytes;  // whole contents for small buffers
  GvdFields gvd{};             // original (unpatched) fields for GlobalViewData
  bool gvd_valid = false;
  GvdExtra extra{};            // experimental detection only
};

struct Bindings {
  // [0] vertex, [1] pixel; slots b0..b2
  std::array<std::array<reshade::api::buffer_range, 3>, 2> cb{};
  std::array<reshade::api::resource_view, 8> ps_srv{};  // pixel-stage t0..t7 (diagnostics)
  reshade::api::resource rt0{};                         // resource behind render target 0
};

// ---- per-light identity ----------------------------------------------------
struct LightState {
  bool active = false;
  float dir[3] = {0, 0, 0};
  Rgb game_colour;
  // identity
  bool known = false;
  StarFx source = StarFx::Count;
  Rgb star_colour;
  std::string signature;
  std::string cls;
  float match_cos = 0.f;
  // when this identity was last matched (accepted, not kept out): the arrival
  // expiry in EndFrame compares it with the jump's timing in seconds
  std::chrono::steady_clock::time_point last_match{};
  // this star's corona/edge/hotspot constant is an L dwarf's (IsLDwarfCorona);
  // belongs to the identity, so it is cleared with it (ResetMeasurement)
  bool l_corona = false;
  uint32_t frames_since_match = 0;
  uint32_t frames_inactive = 0;
  // measured from the rendered star (see StarProbe); reset with the identity
  bool measured_valid = false;
  Rgb measured_acc;           // robust estimate over the ring (linear light)
  uint32_t measured_samples = 0, measured_used = 0;
  float measured_peak = 0.f;  // brightest sample recently; much dimmer ones are not the star
  std::array<Rgb, 32> ring{}; // the last accepted samples
  uint32_t ring_count = 0, ring_pos = 0;
  // The light's unattenuated colour: component-wise maximum of the colour
  // variants the engine uploaded for it this frame and last. Passes inside an
  // atmosphere carry the same light filtered by transmittance (each channel
  // scaled down); recolouring relative to this base keeps that filtering.
  bool base_valid = false;
  Rgb base_colour;
  // base_colour is (to drift tolerance) one real uploaded colour, not a
  // per-channel mix of two different lights (a hand-over, a jump arrival):
  // only then are copies compared with it as atmosphere filters (FilteredChannel)
  bool base_pure = false;
  // The tint actually applied (chromaticity, sum 1) and its class saturation.
  // On a hand-over inside a system it rolls over from the previous star's
  // values over kRolloverSeconds; on arrival it switches at once.
  bool applied_valid = false;
  Rgb applied;                 // current
  float applied_sat = 1.f;
  Rgb roll_from;               // start of the roll-over
  float roll_from_sat = 1.f;
  bool rolling = false;
  std::chrono::steady_clock::time_point roll_start{};
  std::string applied_identity;  // signature the goal belongs to
  uint64_t applied_frame = 0;    // last frame the goal was computed
  uint64_t applied_arrival = 0;  // arrival_seq at that time
  std::chrono::steady_clock::time_point applied_time{};  // and when (kHoldSeconds)
  Rgb applied_goal;              // the goal of that frame: a step in it rolls over too
  float applied_goal_sat = 1.f;
  // Star lost in this system: the tint above stays applied. For kHoldSeconds
  // it is kept as it is and a roll-over in progress is paused, not cancelled;
  // after that it fades to the light's own colour (fading) and then follows it.
  bool holding = false;
  bool fading = false;
  // last frame the tint was held or faded without a star: the flags above and
  // `applied` describe what is on screen only if this is recent
  uint64_t lost_frame = 0;
  // Lost while the picture cut to another scene (scene_cut: a map, a hyperspace
  // jump): there is nothing to fade from, so the tint follows at once, and so
  // does a star found within kHoldSeconds of the last such frame (cut_time).
  bool cut = false;
  std::chrono::steady_clock::time_point cut_time{};
};

struct FrameMatch {
  bool any = false;
  StarFx fx = StarFx::Count;
  Rgb colour;      // what the star looks like (texture average when available)
  Rgb sig_colour;  // the b2 constant, stable per class: used for the signature
  float cos = -2.f;
  // every draw kind that matched this light this frame, so a class learned
  // from the surface can be attached to the corona/hotspot/flare signatures
  std::array<bool, static_cast<size_t>(StarFx::Count)> fx_any{};
  std::array<Rgb, static_cast<size_t>(StarFx::Count)> fx_sig{};
  std::array<float, static_cast<size_t>(StarFx::Count)> fx_cos{};
};

// ---- rendered star colour ---------------------------------------------------
// What the star looks like cannot be read from its constants: the surface
// shader colours by texture, and hotspot/corona/edge layers (own constants)
// are drawn on top (a Y dwarf: orange texture + blue/purple layers = magenta).
// So the colour is measured: a small window of the scene render target around
// the star's projected centre is copied out and averaged (see
// RunStarReadback). The measurement is kept per light while its identity
// holds.
struct StarProbe {
  bool want = false;
  reshade::api::resource target{};  // render target the star surface was drawn into
  float ndc[2] = {0, 0};            // star centre in normalised device coordinates
  uint64_t frame = 0;
  uint64_t cmd_list = 0;            // command list of that draw
  uint64_t last_sampled = 0;
};
inline std::array<StarProbe, 2> probe;
struct Readback {
  reshade::api::resource staging{};  // persistent kProbeBox^2 staging texture
  reshade::api::format format{};
  bool pending = false;              // a copy has been recorded and not read yet
  uint64_t frame = 0;
  int light = 0;
  // diagnostics of the pending copy
  uint64_t target = 0;
  uint32_t width = 0, height = 0;
  int px = 0, py = 0;
  bool warned_msaa = false, warned_format = false;
};
inline Readback readback;
inline uint32_t stat_readbacks = 0, stat_probes_skipped = 0;
// The star surface is also drawn in side passes (a 256x256 reflection probe
// face per frame), which keep matching while the main view looks away. Only
// the main view is sampled: a target at least half the back buffer's width
// (the scene may render below output resolution with upscaling).
inline uint32_t backbuffer_width = 0, backbuffer_height = 0;
constexpr int kProbeBox = 48;            // pixels, square window at the star centre (averages disc patches)
constexpr uint64_t kProbePeriod = 10;    // frames between samples of the same light
constexpr uint64_t kReadbackDelay = 3;   // frames before mapping the copy
constexpr float kPeakDecay = 0.95f;      // per accepted sample
constexpr float kChromaInlier = 0.60f;   // L1 chromaticity distance from the median to count (a disc with two patch colours ~0.6 apart must average, not flip)
constexpr float kMinSampleFraction = 0.02f;  // of the brightest sample; dimmer ones are ignored
constexpr uint32_t kReadbackLogPerStar = 30;  // probe log: samples logged per identified star, then 1 in 50
constexpr float kMinPeakPixelLuma = 0.015f;   // HDR scene units: sky is ~0.004, a brown dwarf's disc ~0.04, hot stars >> 1

inline std::mutex state_mutex;
// ReShade raises destroy_resource from inside D3D calls (the runtime fires
// its destruction notifier when it finally frees a game resource, e.g. during
// a copy or a map). If that happens on a thread that already holds
// state_mutex, locking again would abort the process, so (a) nothing calls
// into D3D while holding the lock, and (b) every event callback bails out
// when this thread already holds it.
inline thread_local bool in_state_lock = false;
struct StateLock {
  StateLock() {
    state_mutex.lock();
    in_state_lock = true;
  }
  ~StateLock() {
    in_state_lock = false;
    state_mutex.unlock();
  }
  StateLock(const StateLock&) = delete;
  StateLock& operator=(const StateLock&) = delete;
};
inline std::unordered_map<uint64_t, BufferShadow> shadows;
inline std::unordered_map<uint64_t, Bindings> bindings;  // per command list
inline std::array<LightState, 2> lights;
inline std::array<FrameMatch, 2> frame_match;

// Many render passes upload their own GlobalViewData every frame (about 200
// uploads per frame in-game), and on atmospheric worlds some of them (sky and
// scattering passes) carry a dimmed or zeroed copy of the star light. "Last
// upload wins" therefore flickered: whichever pass happened to upload last
// decided whether the light looked on or off and which colour the deferred
// light list had to match. Instead, latest_gvd follows the brightest upload
// of the current frame, and copies are matched against every colour variant
// seen this frame and the previous one.
inline GvdFields latest_gvd{};
inline bool latest_gvd_valid = false;
inline float frame_gvd_luma = -1.f;  // light luma of latest_gvd within this frame
inline uint32_t frame_gvd_uploads = 0;

struct ColourKey {
  uint32_t w[3];  // float bits of an original light colour
  // Uploaded with a light direction away from last frame's (kJumpCos): another
  // star's light, so LightState::base_colour does not describe it. Not part of
  // the key's identity.
  bool jumped = false;
  bool operator==(const ColourKey& o) const { return w[0] == o.w[0] && w[1] == o.w[1] && w[2] == o.w[2]; }
};
// A light direction more than 3 degrees from last frame's is a different star
// (a jump, a binary swap), not the same star moving.
inline const float kJumpCos = std::cos(3.f * 3.14159265f / 180.f);
constexpr size_t kMaxKeysPerLight = 16;
inline std::array<std::vector<ColourKey>, 2> frame_keys, prev_keys;  // per light
// Per light: component-wise maximum of this frame's flagged (ColourKey::jumped)
// colours so far, i.e. the new star's unattenuated light as far as uploaded.
inline std::array<Rgb, 2> jump_base{};
inline uint32_t stat_gvd_per_frame = 0, stat_variants[2] = {0, 0};
// A light that goes dark (night side, eclipse, hangar) keeps its identity as
// long as its direction stays continuous; forgotten only after this long.
constexpr uint32_t kForgetAfterFrames = 1800;

inline std::map<std::string, Rgb> colour_table;       // class -> colour
// class -> how "Star Colour" picks that class's colour ("<class>.source = ..." in the ini)
enum class StarSource { Constant, Measured, Table, Vanilla };
inline std::map<std::string, StarSource> class_policy;
inline std::map<std::string, float> class_saturation;  // class -> extra chroma multiplier ("<class>.saturation = 1.5")
inline std::map<std::string, float> class_min_saturation;  // class -> lowest HSV saturation of the tint at Saturation 100 ("<class>.min_saturation = 0.75")
inline std::map<std::string, bool> class_exact;        // class -> policy only on an exact learned match ("<class>.match = exact")
inline std::map<std::string, float> class_hue;         // class -> hue shift of its tint in degrees ("<class>.hue = -10")
inline std::map<std::string, float> class_hue_center;    // class -> hue its tints are pulled towards ("<class>.hue_center = 225")
inline std::map<std::string, float> class_hue_compress;  // class -> fraction of the way they are pulled, 0-1 ("<class>.hue_compress = 0.5")
inline std::map<std::string, float> class_max_saturation;  // class -> ceiling on the tint's HSV saturation at Saturation 100 ("<class>.max_saturation = 0.8")
// Every class named in renodx-starlight.ini, in the order it first appears:
// the rows of the dev build's class tuning panel.
inline std::vector<std::string> class_order;
// Dev build class tuning: the ini keys ("K.hue", "K.max_saturation") changed with
// the sliders since the last load or save, and whether a slider moved this
// frame (UpdateApplied then applies the new goal at once instead of rolling).
inline std::set<std::string> class_tuned_keys;
inline bool class_tuned_now = false;
// The last automatic save of class_tuned_keys failed: shown in the panel, and
// not retried every frame (that would spam the log) until a slider moves again.
inline bool class_save_failed = false;
inline std::map<std::string, std::string> learned;    // signature -> class
// Paths, never narrow strings: path::string() converts to the system code
// page and throws when the game folder has a character it cannot represent
// (a Cyrillic folder on an English-locale PC), which in DllMain stopped the
// addon from loading. The file streams open a path with the wide Windows API.
inline std::filesystem::path table_path, signatures_path;

inline uint32_t stat_gvd_uploads = 0, stat_gvd_rejected = 0, stat_star_draws = 0, stat_star_unbound = 0;
inline uint64_t stat_gvd_size_seen = 0;
inline uint32_t stat_list_patched = 0, stat_list_matched_frame = 0;

// Every buffer, for the light-record search
struct AnyBuffer {
  uint64_t size = 0;
  uint32_t usage = 0;
  uint8_t* mapped = nullptr;
};
inline std::unordered_map<uint64_t, AnyBuffer> any_buffers;
inline std::set<std::pair<uint64_t, uint32_t>> hot_kinds;  // (size, usage) known to hold light records
inline uint64_t discovery_budget = 0;                      // bytes of unknown mid-size buffers to search this frame
inline int scan_frames_left = 0;
inline uint32_t scan_hits_logged = 0, scan_buffers = 0;
inline uint64_t scan_bytes = 0;
inline std::set<std::tuple<uint64_t, uint32_t, char, int, uint64_t>> scan_seen;
inline std::set<uint64_t> scan_hit_handles;
constexpr uint32_t kScanLogCap = 150;
inline std::array<uint32_t, static_cast<size_t>(StarFx::Count)> stat_fx_draws{};
inline std::set<std::string> star_dumps_seen;  // probe log: each distinct star constant block once
constexpr size_t kStarDumpCap = 64;
inline float stat_best_cos[2] = {-2.f, -2.f};
inline uint64_t frame_index = 0;
inline thread_local bool in_own_update = false;

// journal "teacher": labels a signature with the arrival star's class
inline std::string arrival_class;
inline uint64_t arrival_seq = 0, arrival_seq_used = 0;
inline uint64_t arrival_frame = 0;
// when the last hyperspace StartJump was read, and the arrival_seq the light
// identities were last checked against (stale identities, top of EndFrame)
inline std::chrono::steady_clock::time_point jump_start_time{};
inline uint64_t identity_seq = 0;
// StartJump to FSDJump is ~18 s (35 jumps measured, one 29.7 s). A shorter gap
// between the two reads means the journal reader stalled and read StartJump
// late, so half way would not lie in the tunnel: skip that check (the next
// arrival catches a stale light; it cannot match in a tunnel either).
constexpr std::chrono::seconds kMinJumpSeconds{10};
// Status.json GuiFocus 9: the Full Spectrum System Scanner is open (journal
// thread, under the lock; read by the scanner hold in EndFrame)
inline bool scanner_open = false;
// GuiFocus 6 to 8: Galaxy Map, System Map or Orrery, each with a light of its
// own (same thread and lock; read by UpdateApplied)
inline bool map_open = false;
// Between a hyperspace StartJump and its FSDJump as the journal thread reads
// them (same lock): the old system, the tunnel, then the arrival star, which
// can be matched up to a second before FSDJump is read.
inline bool hyperspace_jump = false;
// Probe log: one line per change of a light's tint state (star, held, fading,
// rolling), so a swap that lasts a few frames is on record; the 1 Hz probe
// line never caught one (9 Nov).
constexpr uint32_t kTransitionLogCap = 4000;
inline uint32_t transition_lines = 0;
inline std::array<std::string, 2> transition_state;
inline std::atomic_bool journal_run = false;
inline std::thread journal_thread;

// ---- files -----------------------------------------------------------------
inline void LoadTables() {
  std::map<std::string, Rgb> table;
  std::map<std::string, std::string> sigs;
  auto parse = [](const std::filesystem::path& path, auto&& fn) {
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
      if (auto h = line.find_first_of("#;"); h != std::string::npos) line.resize(h);
      auto eq = line.find('=');
      if (eq == std::string::npos) continue;
      std::string key = line.substr(0, eq), val = line.substr(eq + 1);
      auto trim = [](std::string& s) {
        s.erase(0, s.find_first_not_of(" \t\r"));
        s.erase(s.find_last_not_of(" \t\r") + 1);
      };
      trim(key);
      trim(val);
      if (!key.empty() && !val.empty()) fn(key, val);
    }
  };
  std::map<std::string, StarSource> policy;
  std::map<std::string, float> saturation, min_saturation, max_saturation, hue, hue_center, hue_compress;
  std::map<std::string, bool> exact;
  std::vector<std::string> order;
  parse(table_path, [&](const std::string& k, const std::string& v) {
    if (const std::string cls = k.substr(0, k.find('.')); std::find(order.begin(), order.end(), cls) == order.end()) {
      order.push_back(cls);
    }
    if (k.size() > 4 && k.compare(k.size() - 4, 4, ".hue") == 0) {
      std::istringstream f(v);
      float x;
      if ((f >> x) && std::isfinite(x)) hue[k.substr(0, k.size() - 4)] = std::remainder(x, 360.f);
      return;
    }
    if (k.size() > 11 && k.compare(k.size() - 11, 11, ".hue_center") == 0) {
      std::istringstream f(v);
      float x;
      if ((f >> x) && std::isfinite(x)) hue_center[k.substr(0, k.size() - 11)] = std::fmod(std::fmod(x, 360.f) + 360.f, 360.f);
      return;
    }
    if (k.size() > 13 && k.compare(k.size() - 13, 13, ".hue_compress") == 0) {
      std::istringstream f(v);
      float x;
      if ((f >> x) && x >= 0.f && x <= 1.f) hue_compress[k.substr(0, k.size() - 13)] = x;
      return;
    }
    if (k.size() > 6 && k.compare(k.size() - 6, 6, ".match") == 0) {
      exact[k.substr(0, k.size() - 6)] = v == "exact";
      return;
    }
    // before ".saturation" for clarity; "_saturation" would not match it anyway
    if (k.size() > 15 && k.compare(k.size() - 15, 15, ".min_saturation") == 0) {
      std::istringstream f(v);
      float x;
      // below 1: at 1 the weakest channel lands exactly on zero, where float
      // rounding can push it under and Saturate's clamp would shift the hue
      if ((f >> x) && x >= 0.f && x < 1.f) min_saturation[k.substr(0, k.size() - 15)] = x;
      return;
    }
    if (k.size() > 15 && k.compare(k.size() - 15, 15, ".max_saturation") == 0) {
      std::istringstream f(v);
      float x;
      if ((f >> x) && x > 0.f && x <= 1.f) max_saturation[k.substr(0, k.size() - 15)] = x;
      return;
    }
    if (k.size() > 11 && k.compare(k.size() - 11, 11, ".saturation") == 0) {
      std::istringstream f(v);
      float x;
      if ((f >> x) && x >= 0.f) saturation[k.substr(0, k.size() - 11)] = x;
      return;
    }
    if (k.size() > 7 && k.compare(k.size() - 7, 7, ".source") == 0) {
      const std::string cls = k.substr(0, k.size() - 7);
      if (v == "constant") policy[cls] = StarSource::Constant;
      else if (v == "measured") policy[cls] = StarSource::Measured;
      else if (v == "table") policy[cls] = StarSource::Table;
      else if (v == "vanilla") policy[cls] = StarSource::Vanilla;
      return;
    }
    std::istringstream s(v);
    Rgb c;
    if ((s >> c.r >> c.g >> c.b) && c.r >= 0 && c.g >= 0 && c.b >= 0) table[k] = c;
  });
  parse(signatures_path, [&](const std::string& k, const std::string& v) { sigs[k] = v; });
  StateLock lock;
  colour_table = std::move(table);
  class_policy = std::move(policy);
  class_saturation = std::move(saturation);
  class_min_saturation = std::move(min_saturation);
  class_max_saturation = std::move(max_saturation);
  class_exact = std::move(exact);
  class_hue = std::move(hue);
  class_hue_center = std::move(hue_center);
  class_hue_compress = std::move(hue_compress);
  class_order = std::move(order);
  class_tuned_keys.clear();  // a reload drops slider changes not written yet
  class_save_failed = false;
  class_tuned_now = true;    // and shows the file's values at once
  learned = std::move(sigs);
}

inline void SaveSignatures() {  // call with state_mutex held
  std::ofstream f(signatures_path, std::ios::trunc);
  f << "# Learned by RenoDX: star draw chromaticity -> star class.\n"
       "# Edit freely; delete a line to forget it.\n";
  for (auto& [k, v] : learned) f << k << " = " << v << "\n";
}

// Learned classes are keyed by the signature rounded to 3 decimals, and a
// star of the same class can land one rounding step away (an L dwarf at
// 0.625,0.242 against a learned 0.624,0.242). Exact match first, otherwise
// the nearest learned signature of the same draw kind within the tolerance,
// which is below the distance between most classes (not all: see
// STARLIGHT-ARCHITECTURE.md section 3).
constexpr float kSignatureTolerance = 0.012f;  // learned white dwarfs: 0.018 from the nearest learned Y
// Surface signatures of Y and T dwarfs form a flat band (g ~0.21, r 0.17..0.45)
// clearly off the main-sequence ramp, and both look the same in game, so an
// unlearned signature in that band counts as Y. L dwarfs lie on the ramp next
// to late M stars and cannot be told apart this way.
constexpr float kBrownDwarfBand[4] = {0.17f, 0.50f, 0.195f, 0.225f};  // r min, r max, g min, g max
inline bool InBrownDwarfBand(const std::string& sig) {
  const auto colon = sig.find(':');
  float r, g;
  return colon != std::string::npos && sig.compare(0, colon, "Surface") == 0
         && std::sscanf(sig.c_str() + colon + 1, "%f,%f", &r, &g) == 2 && r >= kBrownDwarfBand[0]
         && r <= kBrownDwarfBand[1] && g >= kBrownDwarfBand[2] && g <= kBrownDwarfBand[3];
}
// The surface constant cannot tell L from late M (above), but the corona can:
// the corona/edge/hotspot constants of every L dwarf seen are a deep red
// (0.776,0.068 .. 1.000,0.000), every other star's have g >= 0.12 except
// the T Tauri stars the game draws like L dwarfs (see PolicyClass), and T/Y
// dwarfs' have r <= 0.50.
constexpr float kLDwarfCorona[2] = {0.70f, 0.09f};  // r min, g max
inline bool IsLDwarfCorona(StarFx fx, const Rgb& c) {
  if (fx != StarFx::Corona && fx != StarFx::Edge && fx != StarFx::Hotspot) return false;
  const float s = c.r + c.g + c.b;
  return s > 0.f && c.r / s >= kLDwarfCorona[0] && c.g / s <= kLDwarfCorona[1];
}
inline std::string LookupClass(const std::string& sig) {
  if (sig.empty()) return {};
  if (auto it = learned.find(sig); it != learned.end()) return it->second;
  const auto colon = sig.find(':');
  float r, g;
  if (colon == std::string::npos || std::sscanf(sig.c_str() + colon + 1, "%f,%f", &r, &g) != 2) return {};
  std::string best;
  if (InBrownDwarfBand(sig)) best = "Y";
  float best_d = kSignatureTolerance;
  for (const auto& [k, v] : learned) {
    if (k.size() <= colon || k.compare(0, colon + 1, sig, 0, colon + 1) != 0) continue;
    float kr, kg;
    if (std::sscanf(k.c_str() + colon + 1, "%f,%f", &kr, &kg) != 2) continue;
    const float d = std::max(std::abs(kr - r), std::abs(kg - g));
    if (d <= best_d) best_d = d, best = v;
  }
  return best;
}

// A class's entry in one of the per-class ini maps. Every class key falls back
// by prefix ("K_OrangeGiant" -> "K", "DAB" -> "D"); nullptr if none matches.
template <typename T>
inline const T* FindByClass(const std::map<std::string, T>& m, const std::string& cls) {
  for (size_t n = cls.size(); n > 0; --n)
    if (auto it = m.find(cls.substr(0, n)); it != m.end()) return &it->second;
  return nullptr;
}

// The class whose policy, saturation and table colour apply. A star in the
// Y/T band gets the Y policy even when the journal labelled it otherwise: the
// game draws some cold T Tauri stars exactly like Y dwarfs (Synuefe EL-E
// a66-2, TTS at 450 K, surface 0.217,0.209, magenta disc and light), and the
// TTS policy would give it its blue constant. Likewise a T Tauri star with an
// L dwarf's corona gets the L policy: the game draws some cool T Tauri stars
// like L dwarfs (Wredguia HV-H b39-0 B, TTS at 1629 K, corona 0.892,0.041),
// and the TTS policy gave its orange constant. The label is kept for display.
// "<class>.match = exact": the class's policy applies only when the identity's
// own signature was learned with that class, not when a lookalike merely sits
// next to such an entry. S and carbon stars are drawn almost like K, M and
// T Tauri stars (signatures 0.002..0.007 apart), so a neighbour match would
// give those stars the S/C look. Prefix fallback like the other class keys.
inline bool ExactOnly(const std::string& cls) {
  const bool* exact = FindByClass(class_exact, cls);
  return exact != nullptr && *exact;
}
inline bool LearnedExactly(const LightState& l) {
  const auto it = learned.find(l.signature);
  return it != learned.end() && it->second == l.cls;
}

inline std::string PolicyClass(const LightState& l) {
  if (l.cls != "T" && InBrownDwarfBand(l.signature)) return "Y";
  if (l.cls == "TTS" && l.l_corona) return "L";
  if (ExactOnly(l.cls) && !LearnedExactly(l)) return {};  // lookalike: the default look
  return l.cls;
}

// The game's own light at a real L dwarf (chromaticity, mean of 10 L dwarfs,
// r 0.594..0.633). Used where a T Tauri star gets the L policy: the game's
// light for that star is not an L dwarf's (a bland magenta, 0.416,0.255 at
// Wredguia HV-H b39-0 B), so "vanilla" would boost the wrong hue.
inline const Rgb kLDwarfGameLight{0.623f, 0.186f, 0.191f};

inline const Rgb* LookupClassColour(const std::string& cls) { return FindByClass(colour_table, cls); }

// ---- colour remap ----------------------------------------------------------
// Saturation in the HSV sense, 0 = grey, 1 = a pure hue.
inline float Saturation(const Rgb& c) {
  const float mx = std::max({c.r, c.g, c.b}), mn = std::min({c.r, c.g, c.b});
  return mx > 0.f ? 1.f - mn / mx : 0.f;
}

// Hue angle in degrees (HSV), 0 = red, 120 = green, 240 = blue.
inline float Hue(const Rgb& c) {
  const float mx = std::max({c.r, c.g, c.b}), mn = std::min({c.r, c.g, c.b}), d = mx - mn;
  if (!(d > 0.f)) return 0.f;
  float h;
  if (mx == c.r) h = (c.g - c.b) / d;
  else if (mx == c.g) h = 2.f + (c.b - c.r) / d;
  else h = 4.f + (c.r - c.g) / d;
  h *= 60.f;
  return h < 0.f ? h + 360.f : h;
}
// c with its HSV hue turned by `degrees`; HSV saturation and value stay, so
// only the hue of a tint moves ("<class>.hue").
inline Rgb RotateHue(const Rgb& c, float degrees) {
  const float mx = std::max({c.r, c.g, c.b}), mn = std::min({c.r, c.g, c.b}), d = mx - mn;
  if (degrees == 0.f || !(d > 0.f)) return c;
  const float h = std::fmod(std::fmod(Hue(c) + degrees, 360.f) + 360.f, 360.f) / 60.f;
  const float f = h - std::floor(h), rise = mn + d * f, fall = mx - d * f;
  switch (static_cast<int>(h) % 6) {
    case 0:  return {mx, rise, mn};
    case 1:  return {fall, mx, mn};
    case 2:  return {mn, mx, rise};
    case 3:  return {mn, fall, mx};
    case 4:  return {rise, mn, mx};
    default: return {mx, mn, fall};
  }
}
inline float HueDistance(const Rgb& a, const Rgb& b) {
  const float d = std::abs(Hue(a) - Hue(b));
  return d > 180.f ? 360.f - d : d;
}

// "<class>.hue": degrees the class's tint is turned by, 0 if unset.
inline float ClassHue(const std::string& cls) {
  const float* hue = FindByClass(class_hue, cls);
  return hue != nullptr ? *hue : 0.f;
}

// The hue a class's tints are pulled towards: "<class>.hue_center", else the
// hue of the class's table colour (its typical colour). False when it has neither.
inline bool ClassHueCenter(const std::string& cls, float* center) {
  if (const float* set = FindByClass(class_hue_center, cls); set != nullptr) {
    *center = *set;
    return true;
  }
  const Rgb* table = LookupClassColour(cls);
  if (table == nullptr || !(std::max({table->r, table->g, table->b}) > std::min({table->r, table->g, table->b}))) return false;
  *center = Hue(*table);
  return true;
}

// Degrees a tint of this colour is turned for its class. "<class>.hue_compress"
// first pulls its hue that fraction of the way to the class's centre (0 = as
// it is, 1 = every star of the class on the centre), then "<class>.hue" turns
// the result. Each star keeps its own HSV saturation and brightness.
// Why (15 Nov, owner): B designer colours run from about 203 deg (pale, close to
// cyan) to 248 deg (violet, near the edge of the gamut). A single turn fixes one
// end and spoils the other: B.hue = -7 made the violet ones blue and the pale
// ones teal. Pulling both ends towards the middle fixes both.
inline float ClassHueFor(const std::string& cls, const Rgb& colour) {
  float degrees = ClassHue(cls);
  const float* compress = FindByClass(class_hue_compress, cls);
  const float mx = std::max({colour.r, colour.g, colour.b}), mn = std::min({colour.r, colour.g, colour.b});
  float center;
  // a grey or near-grey has no hue to pull (Hue would call it red)
  if (compress != nullptr && mx - mn > 1e-4f * mx && ClassHueCenter(cls, &center)) {
    degrees -= std::remainder(Hue(colour) - center, 360.f) * *compress;
  }
  return degrees;
}

// Policy for a class; unlearned classes get the default.
inline StarSource LookupPolicy(const std::string& cls) {
  const StarSource* policy = FindByClass(class_policy, cls);
  return policy != nullptr ? *policy : StarSource::Constant;
}

// The class's chroma multiplier for a tint of this colour: "<class>.saturation"
// (1 if unset), raised just enough that the tint reaches "<class>.min_saturation"
// (HSV) at Saturation 100. The limit sits at slider 100 and the slider then
// scales it like any tint, so the slider still turns every star up or down
// evenly. Only the chroma grows: the hue stays the star's own.
// Why (5 Nov, owner): B designer colours run from violet to a pale sky blue.
// At slider 100 the pale ones came out at HSV saturation 0.29-0.55 while the
// game's own light at them measured 0.56-0.82 (about 0.75 near the star), so
// they looked duller than vanilla; the violet ones (0.70-0.86) were already
// richer. A lower limit lifts the pale ones and leaves the violet ones alone,
// where a plain "B.saturation" would have pushed both.
// "<class>.max_saturation" is the matching ceiling, applied last (so it wins
// over min_saturation if the two cross). It rounds off instead of clipping:
// tints up to kMaxSaturationKnee below it stay as they are, richer ones bend
// smoothly towards it, so stars of a class keep their order of richness.
// Why (15 Nov, owner): the violet B stars sit at HSV saturation about 0.97,
// where Rec.709 blue itself reads purple; held back from that edge they read
// as a deeper blue.
constexpr float kMaxSaturationKnee = 0.15f;
inline float ClassSaturationFor(const std::string& cls, const Rgb& colour) {
  const float* sat = FindByClass(class_saturation, cls);
  float chroma = sat != nullptr ? *sat : 1.f;
  const float* min_sat = FindByClass(class_min_saturation, cls);
  const float* max_sat = FindByClass(class_max_saturation, cls);
  const float mx = std::max({colour.r, colour.g, colour.b}), mn = std::min({colour.r, colour.g, colour.b});
  // clamped: float rounding can put a grey's luma one ulp outside [mn, mx]
  const float y = std::clamp(Luma(colour), mn, mx);
  // Grey or near-grey has no hue to raise: a rounding-level spread would be
  // amplified into a huge multiplier.
  if ((min_sat == nullptr && max_sat == nullptr) || !(y > 0.f) || !(mx - mn > 1e-4f * mx)) return chroma;
  // Saturate(colour, s) moves each channel linearly away from y and keeps their
  // order, so its HSV saturation is 1 - (y + (mn - y) s) / (y + (mx - y) s)
  // (1 once the weakest channel clamps at zero); chroma_for solves that for the
  // class multiplier that gives a wanted HSV saturation (always under 1 here).
  const auto chroma_for = [&](float hsv) { return hsv * y / ((1.f - hsv) * (mx - y) + (y - mn)) / kNaturalChroma; };
  if (min_sat != nullptr) chroma = std::max(chroma, chroma_for(*min_sat));
  if (max_sat != nullptr) {
    const float s = chroma * kNaturalChroma;
    const float hsv = 1.f - std::max(0.f, y + (mn - y) * s) / (y + (mx - y) * s);
    const float knee = std::max(0.f, *max_sat - kMaxSaturationKnee), width = *max_sat - knee;
    if (hsv > knee) chroma = std::min(chroma, chroma_for(knee + width * std::tanh((hsv - knee) / width)));
  }
  return chroma;
}

// The star's colour for "Star Colour" mode. The default is the star's own
// constant (the designers' hue), which looks right for ordinary classes.
// Classes that look odd with it get a policy in renodx-starlight.ini:
//   measured  the rendered disc's colour (brown dwarfs: magenta texture over
//             a blue constant)
//   table     that class's colour from the ini
//   vanilla   leave the game's light alone
// Returns nullptr when the light is to be left as the game made it.
inline const Rgb* StarColourFor(const LightState& l, Rgb& out, StarSource* used = nullptr) {
  const std::string cls = PolicyClass(l);
  StarSource src = LookupPolicy(cls);
  // not sampled yet: the class's table colour is a better stand-in than the constant
  if (src == StarSource::Measured && !(l.measured_valid && Luma(l.measured_acc) > 0.f)) src = StarSource::Table;
  if (src == StarSource::Table && LookupClassColour(cls) == nullptr) src = StarSource::Constant;
  if (used != nullptr) *used = src;
  switch (src) {
    case StarSource::Measured: out = l.measured_acc; return &out;
    case StarSource::Table: out = *LookupClassColour(cls); return &out;
    case StarSource::Vanilla:
      if (cls == "L" && l.cls != "L") {  // lit as L by its corona (PolicyClass)
        out = kLDwarfGameLight;
        return &out;
      }
      return nullptr;
    default: out = l.star_colour; return &out;
  }
}

// The colour the current mode wants for this light, or nullptr for "leave
// the game's light alone".
inline const Rgb* GoalColour(const LightState& l, Rgb& out) {
  const Rgb* target = nullptr;
  if (config.mode == 2.f) target = LookupClassColour(PolicyClass(l));
  if (target == nullptr) target = StarColourFor(l, out);
  else out = *target, target = &out;
  return target;
}

constexpr float kRolloverSeconds = 2.5f;   // hand-over inside a system: roll the tint over this long
constexpr uint64_t kHandoverGapFrames = 120;  // identified again within this: a hand-over, not an arrival
// A light that loses its star keeps its tint this long. The game sometimes
// points a light between two stars for a few frames (HIP 21776, 2 Nov: light 0
// 8 to 32 degrees off the T dwarf towards the B, its colour mixed to match, for
// about 3 frames in flight and up to about 0.37 s as the System Map closed). No
// star is drawn there, so the identity drops, and the light flashed the game's
// own colour, pale next to the tints. Wall clock, so the frame rate does not
// matter. Side effect, chosen by the owner: on opening the System Map, the map's
// own light keeps the star's tint for up to this long.
constexpr std::chrono::duration<float> kHoldSeconds{0.5f};

inline Rgb Chromaticity(const Rgb& c) {
  const float sum = c.r + c.g + c.b;
  return sum > 0.f ? Rgb{c.r / sum, c.g / sum, c.b / sum} : Rgb{1.f / 3, 1.f / 3, 1.f / 3};
}

// A goal that moves by more than this (chromaticity or saturation) between two
// frames is a step, not drift, and rolls over like a change of star.
constexpr float kGoalStep = 0.01f;

// Once per frame (EndFrame, lock held): computes the goal and rolls the
// applied tint towards it. A goal of "vanilla" is the light's own
// chromaticity, so a class set to vanilla blends in and out like any other.
// Inside a system the tint never steps: a change of star, a change of goal,
// losing the star and finding one again all roll over from what is on screen.
// It switches at once only where the picture itself cuts: the first star, an
// arrival (another arrival_seq), a map or a hyperspace jump (LightState::cut),
// and a light that was dark for longer than a hand-over.
inline void UpdateApplied(LightState& l, uint64_t arrival) {
  const auto now = std::chrono::steady_clock::now();
  const auto start_roll = [&] {
    l.roll_from = l.applied;
    l.roll_from_sat = l.applied_sat;
    l.roll_start = now;
    l.rolling = true;
  };
  // moves the applied tint along the running roll-over, or straight to the goal without one
  const auto roll_towards = [&](const Rgb& goal, float goal_sat) {
    float t = 1.f;
    if (l.rolling) {
      t = std::chrono::duration<float>(now - l.roll_start).count() / kRolloverSeconds;
    }
    if (t >= 1.f) {
      l.rolling = false;
      l.applied = goal;
      l.applied_sat = goal_sat;
      return;
    }
    t = t * t * (3.f - 2.f * t);  // ease in and out
    l.applied = Chromaticity({l.roll_from.r + (goal.r - l.roll_from.r) * t, l.roll_from.g + (goal.g - l.roll_from.g) * t,
                              l.roll_from.b + (goal.b - l.roll_from.b) * t});
    l.applied_sat = l.roll_from_sat + (goal_sat - l.roll_from_sat) * t;
  };
  const auto stepped = [&](const Rgb& goal, float goal_sat) {
    return std::abs(goal.r - l.applied_goal.r) > kGoalStep || std::abs(goal.g - l.applied_goal.g) > kGoalStep
           || std::abs(goal.b - l.applied_goal.b) > kGoalStep || std::abs(goal_sat - l.applied_goal_sat) > kGoalStep;
  };
  const bool has_own = l.base_valid && Luma(l.base_colour) > 0.f;

  if (!l.known || config.mode == 0.f) {
    // Only a tint that was on screen last frame is carried on: after Mode was
    // off, or in the test mode's view while that mode was not selected, the
    // saved tint may be minutes old and must not come back on a starless light.
    const bool on_screen = frame_index - std::max(l.applied_frame, l.lost_frame) <= 1;
    // dark for longer than a hand-over (a hyperspace tunnel): nothing to keep continuous
    if (config.mode == 0.f || !l.applied_valid || arrival != l.applied_arrival || !on_screen || !has_own
        || l.frames_inactive > kHandoverGapFrames) {
      l.holding = l.rolling = l.fading = l.cut = false;
      return;
    }
    l.holding = true;
    l.lost_frame = frame_index;
    // The cut covers the other scene and the moment after it (Status.json and
    // the journal lag the picture): a star found later, in flight, rolls in.
    if (map_open || hyperspace_jump) {
      l.cut = true;
      l.cut_time = now;
    } else if (l.cut && now - l.cut_time > kHoldSeconds) {
      l.cut = false;
    }
    // star lost a moment ago: keep the tint as it is, a roll-over stays paused
    if (!l.fading && now - l.applied_time < kHoldSeconds) return;
    // Lost for longer: fade to the light's own colour instead of dropping the
    // tint in one frame (Qiedia WD-A d1-0, 9 Nov: the game moved light 0 to
    // another star for a moment and the ground snapped between two colours).
    // Once faded, the tint keeps following the light: a star coming back rolls
    // in from exactly what is on screen, and copies stay patched the same way.
    // The light moving on to yet another star is a step of its own colour and
    // rolls as well.
    const Rgb own = Chromaticity(l.base_colour);
    if (!l.fading || stepped(own, 1.f)) {
      l.fading = true;
      start_roll();
    }
    l.applied_goal = own;
    l.applied_goal_sat = 1.f;
    if (l.cut) {
      l.rolling = false;
    }
    roll_towards(own, 1.f);
    return;
  }
  // by frames: the test mode's view is not updated while that mode is not
  // selected, so a flag saved then may be minutes old when it comes back
  const bool was_lost = l.holding && frame_index - l.lost_frame <= 1;
  const bool was_holding = was_lost && !l.fading;
  const bool was_fading = was_lost && l.fading;
  const bool cut = was_lost && l.cut;
  l.holding = l.fading = l.cut = false;
  Rgb tmp;
  const Rgb* goal_ptr = GoalColour(l, tmp);
  Rgb goal;
  if (goal_ptr != nullptr && Luma(*goal_ptr) > 0.f) {
    goal = Chromaticity(*goal_ptr);
  } else if (has_own) {
    goal = Chromaticity(l.base_colour);
  } else {
    return;
  }
  // after the vanilla fallback, so "<class>.hue" turns a vanilla class's own light too
  goal = Chromaticity(RotateHue(goal, ClassHueFor(PolicyClass(l), goal)));
  const float goal_sat = ClassSaturationFor(PolicyClass(l), goal);

  const bool recent = frame_index - l.applied_frame < kHandoverGapFrames;
  const bool same_star = l.applied_identity == l.signature;
  // An arrival only matters for a tint that is not this star's already: the
  // journal is read up to a second late, and a bump for the star applied last
  // frame must not cut its running roll-over.
  const bool arrived = arrival != l.applied_arrival && (was_fading || !same_star);
  if (!l.applied_valid || cut || arrived) {
    l.rolling = false;  // nothing on screen to be continuous with: switch at once
  } else if (was_fading) {
    start_roll();  // back from a faded tint, whichever star it is
  } else if (!same_star) {
    // another star: a hand-over if the previous one was applied a moment ago
    // (or its tint is still held), otherwise switch at once
    if (was_holding || recent) {
      start_roll();
    } else {
      l.rolling = false;
    }
  } else if (recent && stepped(goal, goal_sat) && !class_tuned_now) {
    // the same star with another goal (its class or policy changed); a class
    // slider being dragged is shown at once, so its effect can be judged
    start_roll();
  } else if (was_holding && l.rolling) {
    l.roll_start += now - l.applied_time;  // the same star back: resume the paused roll-over
  }
  l.applied_identity = l.signature;
  l.applied_frame = frame_index;
  l.applied_arrival = arrival;
  l.applied_time = now;
  l.applied_goal = goal;
  l.applied_goal_sat = goal_sat;
  roll_towards(goal, goal_sat);
  l.applied_valid = true;
}

// True when c is the unattenuated light `base` filtered by an atmosphere. The
// engine's transmittance keeps one channel bit-identical and lowers the others:
// (806.313, 340.03, 276.406) of (806.313, 803.901, 770.74) on Phrio Hypa TJ-O
// d7-0 4 (ammonia, 7 Nov scan), (129.4, 110.7, 114.3) of (129.4, 124.0, 119.9)
// on 1 Nov; red was the kept channel both times. Returns the kept channel
// (0..2), or -1 when c is not such a filter of base.
// Tolerances: the base is built from the previous two frames while c is this
// frame's, and in flight the light drifts by a few float steps per second
// (419.675 -> 419.649 over a minute, 7 Nov) or ramps in brightness, so the
// kept channel is compared to kKeptTolerance (0.1 % a frame), not
// bit-exactly: a frame where it ticked must not fall back to the old formula
// (that flickered in review). A filter must lower another channel by more
// than kLoweredMin (1 %), so a copy equal to the base or a uniformly dimmer
// light never passes and keeps the old formula; a filter weaker than 1 % looks
// the same either way (the two formulas differ by under 0.5 % there). A
// different light only passes with one channel matching to 0.1 %, and a mixed
// base (hand-over) is excluded by LightState::base_pure.
inline float Channel(const Rgb& c, int k) { return k == 0 ? c.r : k == 1 ? c.g : c.b; }
constexpr float kKeptTolerance = 1e-3f;
constexpr float kLoweredMin = 1e-2f;
// The test works on the shape of c / base per channel: the kept channel is the
// highest ratio, within `tolerance` of 1; another must be lower than it by
// more than kLoweredMin. The base hold uses kKeptTolerance; the carry-over in
// RemapLight uses the wider kCarryBand, because the base it is compared with
// is up to two frames old and the light may ramp: a ramp of 3 %/s, or one
// long frame during a slower one, moved the kept channel past 0.1 % and
// flipped the ground between the two formulas (re-review, 8 Nov). The
// carried result follows a ramp by itself (in / base), so the wider band
// keeps it continuous.
constexpr float kCarryBand = 5e-2f;
inline int FilteredChannel(const Rgb& c, const Rgb& base, float tolerance = kKeptTolerance) {
  const float cv[3] = {c.r, c.g, c.b}, bv[3] = {base.r, base.g, base.b};
  float ratio[3];
  for (int k = 0; k < 3; ++k) {
    if (!(bv[k] > 0.f)) return -1;
    ratio[k] = cv[k] / bv[k];
  }
  const int kept = ratio[0] >= ratio[1] && ratio[0] >= ratio[2] ? 0 : ratio[1] >= ratio[2] ? 1 : 2;
  if (!(std::abs(ratio[kept] - 1.f) <= tolerance)) return -1;
  const float lowest = std::min({ratio[0], ratio[1], ratio[2]});
  return lowest < ratio[kept] * (1.f - kLoweredMin) ? kept : -1;
}
inline uint32_t stat_filtered_copies = 0;  // probe log: copies recoloured with their atmosphere filter carried over
inline uint32_t stat_base_held[2] = {0, 0};  // probe log: frames whose base was kept over filtered-only variants, per light
inline float stat_sky_colour[3] = {0, 0, 0};  // probe log: sky light (GlobalViewData 416) of the brightest upload, original

// Chroma comes from the chosen source; luminance stays exactly the game's.
// carry_filter = false keeps the pre-7-Nov handling for a colour whose relation
// to the light is not known (the sky light at GlobalViewData 416, never logged).
// own_base: this frame's unattenuated light so far (jump_base), for a light
// that jumped to another star this frame. l.base_colour is still the previous
// star's then (it is built at the end of the frame), and recolouring against
// it skewed colour and brightness for a frame or two at each swap. Known
// limit: a filtered copy uploaded before the frame's first unfiltered one is
// its own base and loses its filter for that frame.
inline Rgb RemapLight(const LightState& l, const Rgb& in, bool carry_filter = true, const Rgb* own_base = nullptr) {
  const float y = Luma(in);
  if (!(y > 0.f) || config.mode == 0.f) return in;

  const Rgb* target = nullptr;
  Rgb star;
  float class_sat = 1.f;
  if ((l.known || l.holding) && l.applied_valid) {
    // the goal colour, rolled over on hand-overs and held for a moment when
    // the star is lost (see UpdateApplied)
    target = &l.applied;
    class_sat = l.applied_sat;
  } else if (l.known) {
    target = GoalColour(l, star);
    if (target != nullptr) {
      star = RotateHue(*target, ClassHueFor(PolicyClass(l), *target));
      target = &star;
    }
    // as UpdateApplied: a vanilla goal is the light's own colour
    class_sat = ClassSaturationFor(PolicyClass(l), target != nullptr ? *target : l.base_valid ? l.base_colour : in);
  }
  const Rgb base = (own_base != nullptr ? *own_base : l.base_valid ? l.base_colour : in);
  // The finished colour for a copy x: recolour, then saturate. Recolouring is
  // multiplicative: the per-channel gain that turns the light's unattenuated
  // colour into the target chroma at unchanged luminance, applied to x.
  auto finish = [&](const Rgb& x) {
    Rgb out = x;
    if (target != nullptr && Luma(*target) > 0.f) {
      const float yb = Luma(base), k = yb / Luma(*target), s = config.strength;
      const float floor = 1e-6f * yb;  // a zero channel in the base cannot be scaled: keep it tiny
      const Rgb gain{target->r * k / std::max(base.r, floor), target->g * k / std::max(base.g, floor),
                     target->b * k / std::max(base.b, floor)};
      out = {x.r + (x.r * gain.r - x.r) * s, x.g + (x.g * gain.g - x.g) * s, x.b + (x.b * gain.b - x.b) * s};
    }
    // the class's own chroma multiplier ("Y.saturation = 1.5": the game's Y dwarf
    // light has the right hue, only bland) on top of the global slider
    return Saturate(out, config.saturation * class_sat);
  };
  // A copy filtered by an atmosphere: finish the unattenuated light, then put
  // this copy's filter (in / base per channel) back on top, exactly as the
  // game applied it. Saturating the filtered copy itself scaled the
  // atmosphere's tint by the slider too: halved at Saturation 100, so the
  // ground on Phrio Hypa TJ-O d7-0 4 went from red/green 2.37 (vanilla) to 1.62
  // (owner, 7 Nov). Only for a light with a star (or a held tint), so an
  // unidentified light, a mixed base (hand-over) and every copy that is not
  // such a filter (outside an atmosphere in == base) keep exactly the old result.
  if (carry_filter && (own_base != nullptr || (l.base_valid && l.base_pure)) && (l.known || l.holding)
      && FilteredChannel(in, base, kCarryBand) >= 0) {
    ++stat_filtered_copies;
    const Rgb want = finish(base);
    // FilteredChannel checked every base channel > 0; a bit-equal channel keeps want exactly,
    // and a ramp since the base was built carries over as part of in / base
    auto carry = [](float w, float i, float b) { return i == b ? w : w * (i / b); };
    return {carry(want.r, in.r, base.r), carry(want.g, in.g, base.g), carry(want.b, in.b, base.b)};
  }
  return finish(in);
}

// ---- experimental detection (separate file, selectable) -----------------------
// Defined further down (journal teacher); used by the experiment's journal thread.
inline std::filesystem::path JournalDir();
inline std::string JsonField(const std::string& line, const char* key);
inline double JsonNumber(const std::string& line, const char* key, double fallback = 0.0);
}  // namespace elitedangerous::starlight
#include "./starlight_experiment.hpp"
namespace elitedangerous::starlight {

// ---- GlobalViewData upload -------------------------------------------------
inline bool ReadGvd(const uint8_t* base, GvdFields& g) {
  std::memcpy(g.dir, base + gvd::kLightDir, sizeof(g.dir));
  std::memcpy(g.colour, base + gvd::kLightColour, sizeof(g.colour));
  std::memcpy(g.to_clip_t, base + gvd::kLightingToClipT, sizeof(g.to_clip_t));
  std::memcpy(g.body_pos, base + gvd::kBodyPosition, sizeof(g.body_pos));
  if (!Finite(&g.dir[0][0], 8) || !Finite(&g.colour[0][0], 8) || !Finite(&g.to_clip_t[0][0], 16)) return false;
  // light 0 must be a unit vector, colours non-negative
  const float* d = g.dir[0];
  const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  if (len < 0.98f || len > 1.02f) return false;
  for (auto& c : g.colour)
    if (c[0] < 0 || c[1] < 0 || c[2] < 0) return false;
  return true;
}

// Called with state_mutex held. Patches the light colours in place.
inline void OnGvdData(BufferShadow& sh, uint8_t* base) {
  GvdFields g;
  if (!ReadGvd(base, g)) {
    ++stat_gvd_rejected;
    sh.gvd_valid = false;
    return;
  }
  ++stat_gvd_uploads;
  ++frame_gvd_uploads;
  sh.gvd = g;
  sh.gvd_valid = true;
  if (experiment::Selected()) experiment::OnGvd(sh, base, g);

  // brightest upload of the frame defines the lights (see latest_gvd)
  float luma = 0.f;
  bool jumped[2];  // this upload's light points away from last frame's: another star's light
  for (int i = 0; i < 2; ++i) {
    Rgb c{g.colour[i][0], g.colour[i][1], g.colour[i][2]};
    const float y = Luma(c);
    luma += y;
    const LightState& l = lights[i];
    // base_valid, not active: a light back from a dark frame on another star counts too
    jumped[i] = l.base_valid && l.dir[0] * g.dir[i][0] + l.dir[1] * g.dir[i][1] + l.dir[2] * g.dir[i][2] < kJumpCos;
    // A colour the current pure base explains (equal to drift, or an atmosphere
    // filter of it) is the same light whatever its direction did: a map or the
    // scanner moves it, and the Galaxy Map uploads only the filtered copy, which
    // must keep the base held (see the base rebuild in EndFrame).
    if (jumped[i] && l.base_pure
        && (FilteredChannel(c, l.base_colour) >= 0
            || (std::abs(c.r - l.base_colour.r) <= l.base_colour.r * kKeptTolerance
                && std::abs(c.g - l.base_colour.g) <= l.base_colour.g * kKeptTolerance
                && std::abs(c.b - l.base_colour.b) <= l.base_colour.b * kKeptTolerance))) {
      jumped[i] = false;
    }
    if (jumped[i]) {
      jump_base[i] = {std::max(jump_base[i].r, c.r), std::max(jump_base[i].g, c.g), std::max(jump_base[i].b, c.b)};
    }
    if (y > 0.f) {
      ColourKey key{.jumped = jumped[i]};
      std::memcpy(key.w, g.colour[i], sizeof(key.w));
      auto& keys = frame_keys[i];
      if (keys.size() < kMaxKeysPerLight && std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
    }
  }
  if (!latest_gvd_valid || luma > frame_gvd_luma) {
    latest_gvd = g;
    latest_gvd_valid = true;
    frame_gvd_luma = luma;
    std::memcpy(stat_sky_colour, base + gvd::kAtmosphereLightColour, sizeof(stat_sky_colour));  // original, for the probe log
  }

  if (config.mode == 0.f) return;
  for (int i = 0; i < 2; ++i) {
    Rgb in{g.colour[i][0], g.colour[i][1], g.colour[i][2]};
    if (!(Luma(in) > 0.f)) continue;
    Rgb out = RemapLight(experiment::ActiveLight(i), in, /*carry_filter=*/true, jumped[i] ? &jump_base[i] : nullptr);
    float* dst = reinterpret_cast<float*>(base + gvd::kLightColour + 16 * i);
    float v[3] = {out.r, out.g, out.b};
    std::memcpy(dst, v, sizeof(v));
  }
  // planet sky colour follows light 1 (index 0). Its relation to the light's
  // base is unknown (never logged before 7 Nov; the probe line now shows it),
  // so it keeps the old handling until a landing shows whether it is a
  // filtered copy too.
  float atmo[3];
  std::memcpy(atmo, base + gvd::kAtmosphereLightColour, sizeof(atmo));
  Rgb a{atmo[0], atmo[1], atmo[2]};
  if (Finite(atmo, 3) && a.r >= 0 && a.g >= 0 && a.b >= 0 && Luma(a) > 0.f) {
    Rgb out = RemapLight(experiment::ActiveLight(0), a, /*carry_filter=*/false,
                         jumped[0] && Luma(jump_base[0]) > 0.f ? &jump_base[0] : nullptr);
    float v[3] = {out.r, out.g, out.b};
    std::memcpy(base + gvd::kAtmosphereLightColour, v, sizeof(v));
  }
}

inline bool NearlyEqual(const Rgb& a, const Rgb& b) {
  auto eq = [](float x, float y) { return std::abs(x - y) <= 1e-5f * std::max({1.f, std::abs(x), std::abs(y)}); };
  return eq(a.r, b.r) && eq(a.g, b.g) && eq(a.b, b.b);
}

inline void LogScanHit(char type, int light, uint64_t handle, const AnyBuffer& info, const char* path,
                       uint64_t off, const uint8_t* data, uint64_t size) {
  if (scan_hits_logged >= kScanLogCap) return;
  if (!scan_seen.insert({info.size, info.usage, type, light, off}).second) return;
  ++scan_hits_logged;
  scan_hit_handles.insert(handle);
  std::stringstream s;
  s << "starlight scan: " << (type == 'D' ? "DIR" : "COLOUR") << " of light " << light + 1 << " in buffer "
    << std::hex << handle << std::dec << " size=" << info.size << " usage=0x" << std::hex << info.usage << std::dec
    << " via " << path << " at +" << off << " |";
  const uint64_t from = off >= 32 ? off - 32 : 0;
  for (uint64_t o = from; o + 4 <= size && o < off + 48; o += 4) {
    float f;
    uint32_t u;
    std::memcpy(&f, data + o, 4);
    std::memcpy(&u, data + o, 4);
    s << (o == off ? " [" : " ");
    if (std::isfinite(f) && (std::abs(f) > 1e-6f || u == 0)) s << f;
    else s << "0x" << std::hex << u << std::dec;
    if (o == off) s << "]";
  }
  reshade::log::message(reshade::log::level::info, s.str().c_str());
}

// Finds copies of this frame's light colours in CPU-written buffers and
// recolours them. The engine writes the same float values everywhere it
// stores a directional light colour (verified in-game: deferred light list
// g_CullingBuffer_DirectionalLight is a 48-byte record {colour, ?, dir(view
// space)} and a 784-byte constant buffer holds colour@640, dir@672), so a
// bit-exact match against b1's original colour is a precise signature.
// state_mutex held. Returns true when data changed.
// Which buffer writes are searched (state_mutex held). Diagnostic scan: all up
// to kScanMax; otherwise small ones always, known kinds always, and a little
// discovery budget for the rest.
inline bool WantScan(const AnyBuffer& b) {
  if (scan_frames_left > 0) return b.size <= light_list::kScanMax;
  if (b.size <= light_list::kAutoMax) return true;
  if (b.size > light_list::kHotMax) return false;
  if (hot_kinds.contains({b.size, b.usage})) return true;
  return discovery_budget >= b.size;
}

inline bool ScanBuffer(uint64_t handle, const AnyBuffer& info, uint8_t* base, uint64_t size, const char* path) {
  if (!latest_gvd_valid || size < 12 || size > light_list::kScanMax) return false;
  if (!WantScan(info)) return false;
  const bool scanning = scan_frames_left > 0;
  if (scanning) {
    ++scan_buffers;
    scan_bytes += size;
  } else if (info.size > light_list::kAutoMax && !hot_kinds.contains({info.size, info.usage})) {
    discovery_budget -= std::min(discovery_budget, info.size);
  }
  const GvdFields& g = latest_gvd;
  // Every original colour of each light seen this frame or the previous one.
  // Patching a copy only does something once the light's star is known (or
  // its tint is held for a moment, kHoldSeconds).
  std::array<std::vector<ColourKey>, 2> keys;
  bool any_key = false;
  for (int i = 0; i < 2; ++i) {
    const LightState& al = experiment::ActiveLight(i);
    if (!al.known && !al.holding && !scanning) continue;
    keys[i] = frame_keys[i];
    // last frame's colours are the light the state was built from, whatever they were flagged then
    for (const auto& k : prev_keys[i])
      if (std::find(keys[i].begin(), keys[i].end(), k) == keys[i].end()) keys[i].push_back({.w = {k.w[0], k.w[1], k.w[2]}});
    any_key = any_key || !keys[i].empty();
  }
  if (!any_key) return false;

  std::vector<uint8_t> local(base, base + size);  // one sequential read of (possibly write-combined) memory
  bool changed = false;
  for (uint64_t off = 0; off + 12 <= size; off += 4) {
    ColourKey w;
    std::memcpy(w.w, local.data() + off, sizeof(w.w));
    for (int i = 0; i < 2; ++i) {
      const auto key = std::find(keys[i].begin(), keys[i].end(), w);
      if (key == keys[i].end()) continue;
      if (scanning) LogScanHit('C', i, handle, info, path, off, local.data(), size);
      hot_kinds.insert({info.size, info.usage});
      ++stat_list_matched_frame;
      if (config.mode == 0.f) break;
      float orig[3];
      std::memcpy(orig, w.w, sizeof(orig));
      const Rgb in{orig[0], orig[1], orig[2]};
      Rgb out = RemapLight(experiment::ActiveLight(i), in, /*carry_filter=*/true, key->jumped ? &jump_base[i] : nullptr);
      float v[3] = {out.r, out.g, out.b};
      std::memcpy(base + off, v, sizeof(v));
      ++stat_list_patched;
      changed = true;
      break;
    }
    if (!scanning) continue;
    // diagnostics: direction copies in the same space as b1
    float v[3];
    std::memcpy(v, local.data() + off, sizeof(v));
    if (!(std::abs(v[0]) <= 1.02f && std::abs(v[1]) <= 1.02f && std::abs(v[2]) <= 1.02f)) continue;
    const float len2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (len2 < 0.96f || len2 > 1.04f) continue;
    for (int i = 0; i < 2; ++i) {
      if (!lights[i].active) continue;
      const float* d = g.dir[i];
      if ((v[0] * d[0] + v[1] * d[1] + v[2] * d[2]) / std::sqrt(len2) >= 0.9995f)
        LogScanHit('D', i, handle, info, path, off, local.data(), size);
    }
  }
  return changed;
}

// state_mutex held; returns true when the data was modified
inline bool OnBufferData(BufferShadow& sh, uint8_t* base) {
  if (sh.is_gvd) {
    OnGvdData(sh, base);
    return config.mode != 0.f;
  }
  sh.bytes.assign(base, base + sh.size);
  return false;
}

// ---- pixel decoding (for the star readback) ---------------------------------
inline float HalfToFloat(uint16_t h) {
  const uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
  float v;
  if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
  else if (e == 31) v = m == 0 ? INFINITY : NAN;
  else v = std::ldexp(1.f + static_cast<float>(m) / 1024.f, static_cast<int>(e) - 15);
  return s != 0u ? -v : v;
}
// R11G11B10_FLOAT: 5-bit exponents, 6/6/5-bit mantissas, no sign.
inline float SmallFloat(uint32_t bits, int mantissa_bits) {
  const uint32_t e = (bits >> mantissa_bits) & 0x1Fu, m = bits & ((1u << mantissa_bits) - 1u);
  const float mf = static_cast<float>(m) / static_cast<float>(1u << mantissa_bits);
  if (e == 0) return std::ldexp(mf, -14);
  if (e == 31) return m == 0 ? INFINITY : NAN;
  return std::ldexp(1.f + mf, static_cast<int>(e) - 15);
}

// Average (linear) colour of a mapped subresource, or nullopt for formats we
// do not decode. Only HDR scene formats and 8-bit RGBA are needed.
inline std::optional<Rgb> AverageTexels(reshade::api::format fmt, uint32_t w, uint32_t h, const uint8_t* data,
                                        uint32_t row_pitch, float* max_luma = nullptr) {
  using reshade::api::format;
  double sum[3] = {0, 0, 0};
  uint64_t n = 0;
  float peak = 0.f;
  auto add = [&](const float* c) {
    if (!Finite(c, 3)) return;
    for (int k = 0; k < 3; ++k) sum[k] += c[k];
    peak = std::max(peak, Luma({c[0], c[1], c[2]}));
    ++n;
  };
  for (uint32_t y = 0; y < h; ++y) {
    const uint8_t* row = data + y * row_pitch;
    for (uint32_t x = 0; x < w; ++x) {
      float c[3];
      switch (fmt) {
        case format::r16g16b16a16_typeless:
        case format::r16g16b16a16_float: {
          uint16_t hv[3];
          std::memcpy(hv, row + x * 8, sizeof(hv));
          c[0] = HalfToFloat(hv[0]), c[1] = HalfToFloat(hv[1]), c[2] = HalfToFloat(hv[2]);
          break;
        }
        case format::r32g32b32a32_typeless:
        case format::r32g32b32a32_float:
          std::memcpy(c, row + x * 16, sizeof(c));
          break;
        case format::r11g11b10_float: {
          uint32_t v;
          std::memcpy(&v, row + x * 4, sizeof(v));
          c[0] = SmallFloat(v, 6), c[1] = SmallFloat(v >> 11, 6), c[2] = SmallFloat(v >> 22, 5);
          break;
        }
        case format::r8g8b8a8_typeless:
        case format::r8g8b8a8_unorm:
        case format::r8g8b8a8_unorm_srgb:
        case format::b8g8r8a8_typeless:
        case format::b8g8r8a8_unorm:
        case format::b8g8r8a8_unorm_srgb: {
          const bool bgr = fmt == format::b8g8r8a8_typeless || fmt == format::b8g8r8a8_unorm
                           || fmt == format::b8g8r8a8_unorm_srgb;
          const uint8_t* p = row + x * 4;
          c[0] = p[bgr ? 2 : 0] / 255.f, c[1] = p[1] / 255.f, c[2] = p[bgr ? 0 : 2] / 255.f;
          break;
        }
        default:
          return std::nullopt;
      }
      add(c);
    }
  }
  if (n == 0) return std::nullopt;
  if (max_luma != nullptr) *max_luma = peak;
  return Rgb{static_cast<float>(sum[0] / n), static_cast<float>(sum[1] / n), static_cast<float>(sum[2] / n)};
}

// ---- rendered star readback -------------------------------------------------
// Two halves, both WITHOUT state_mutex held around D3D calls (see StateLock):
// CopyStarWindow runs when the render target the star was drawn into gets
// unbound (the star pass is over, nothing has reused the target yet) and
// records the copy on that command list; RunStarReadback at present maps the
// finished copy. One copy in flight at a time; the staging texture persists.

// Called from OnBindRenderTargets, lock not held.
inline void CopyStarWindow(reshade::api::command_list* cmd_list, const StarProbe& p, int light) {
  auto* device = cmd_list->get_device();
  const auto desc = device->get_resource_desc(p.target);
  if (desc.type != reshade::api::resource_type::texture_2d) return;
  {
    StateLock lock;
    if (backbuffer_width == 0 || desc.texture.width * 2 < backbuffer_width) {  // side pass, not the main view
      ++stat_probes_skipped;
      return;
    }
  }
  if (desc.texture.samples > 1) {
    StateLock lock;
    if (!readback.warned_msaa) {
      readback.warned_msaa = true;
      reshade::log::message(reshade::log::level::info, "starlight readback: scene target is multisampled, not supported");
    }
    return;
  }
  const float fx = (p.ndc[0] * 0.5f + 0.5f) * static_cast<float>(desc.texture.width);
  const float fy = (0.5f - p.ndc[1] * 0.5f) * static_cast<float>(desc.texture.height);
  const int half = kProbeBox / 2;
  const int left = static_cast<int>(fx) - half, top = static_cast<int>(fy) - half;
  if (left < 0 || top < 0 || left + kProbeBox > static_cast<int>(desc.texture.width)
      || top + kProbeBox > static_cast<int>(desc.texture.height))
    return;

  // staging texture: kept across samples, replaced when the format changes
  reshade::api::resource staging{};
  reshade::api::resource stale{};
  {
    StateLock lock;
    if (readback.staging.handle != 0u && readback.format != desc.texture.format) {
      stale = readback.staging;
      readback.staging = {};
    }
    staging = readback.staging;
  }
  if (stale.handle != 0u) device->destroy_resource(stale);
  if (staging.handle == 0u) {
    const reshade::api::resource_desc staging_desc(kProbeBox, kProbeBox, 1, 1, desc.texture.format, 1,
                                                   reshade::api::memory_heap::gpu_to_cpu,
                                                   reshade::api::resource_usage::copy_dest);
    if (!device->create_resource(staging_desc, nullptr, reshade::api::resource_usage::copy_dest, &staging)) return;
  }
  reshade::api::subresource_box box{static_cast<uint32_t>(left), static_cast<uint32_t>(top), 0,
                                    static_cast<uint32_t>(left + kProbeBox), static_cast<uint32_t>(top + kProbeBox), 1};
  cmd_list->copy_texture_region(p.target, 0, &box, staging, 0, nullptr);
  StateLock lock;
  readback.staging = staging;
  readback.format = desc.texture.format;
  readback.pending = true;
  readback.frame = frame_index;
  readback.light = light;
  readback.target = p.target.handle;
  readback.width = desc.texture.width;
  readback.height = desc.texture.height;
  readback.px = left + half;
  readback.py = top + half;
  probe[light].last_sampled = frame_index;
}

// Colour of a star from its recent samples. The disc is not one colour (a Y
// dwarf alternates red and magenta patches) and the odd sample is something
// else entirely (a lit strut crossing the star), so instead of a running
// average: per-channel median of the samples' chromaticities, then the
// luminance-weighted mean of the samples near that median. Outliers are
// ignored, patches average out.
inline Rgb RobustColour(const std::array<Rgb, 32>& ring, uint32_t n, uint32_t* used) {
  std::array<std::array<float, 3>, 32> chroma{};
  std::array<float, 32> ch{};
  float median[3];
  for (uint32_t i = 0; i < n; ++i) {
    const float sum = ring[i].r + ring[i].g + ring[i].b;
    chroma[i] = sum > 0.f ? std::array<float, 3>{ring[i].r / sum, ring[i].g / sum, ring[i].b / sum} : std::array<float, 3>{0, 0, 0};
  }
  for (int k = 0; k < 3; ++k) {
    for (uint32_t i = 0; i < n; ++i) ch[i] = chroma[i][k];
    std::sort(ch.begin(), ch.begin() + n);
    median[k] = n % 2 == 1 ? ch[n / 2] : 0.5f * (ch[n / 2 - 1] + ch[n / 2]);
  }
  Rgb acc{0, 0, 0};
  uint32_t kept = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const float d = std::abs(chroma[i][0] - median[0]) + std::abs(chroma[i][1] - median[1]) + std::abs(chroma[i][2] - median[2]);
    if (d > kChromaInlier) continue;
    acc = {acc.r + ring[i].r, acc.g + ring[i].g, acc.b + ring[i].b};
    ++kept;
  }
  if (used != nullptr) *used = kept;
  if (kept == 0) return {median[0], median[1], median[2]};
  return acc;
}

// Called at present, before EndFrame, lock not held: maps a finished copy and
// folds it into the light's measured colour.
inline void RunStarReadback(reshade::api::command_queue* queue) {
  auto* device = queue->get_device();
  Readback rb;
  {
    StateLock lock;
    if (!readback.pending || frame_index - readback.frame < kReadbackDelay) return;
    rb = readback;
  }
  reshade::api::subresource_data mapped{};
  std::optional<Rgb> avg;
  float max_luma = 0.f;
  if (device->map_texture_region(rb.staging, 0, nullptr, reshade::api::map_access::read_only, &mapped)) {
    avg = AverageTexels(rb.format, kProbeBox, kProbeBox, static_cast<const uint8_t*>(mapped.data), mapped.row_pitch,
                        &max_luma);
    device->unmap_texture_region(rb.staging, 0);
  }
  StateLock lock;
  readback.pending = false;
  ++stat_readbacks;
  if (!avg.has_value()) {
    if (!readback.warned_format) {
      readback.warned_format = true;
      std::stringstream s;
      s << "starlight readback: scene format " << static_cast<uint32_t>(rb.format) << " not decoded";
      reshade::log::message(reshade::log::level::info, s.str().c_str());
    }
    return;
  }
  // Bright samples dominate (accumulated in linear light), and samples far
  // dimmer than the brightest seen are not the star at all (a strut in front,
  // empty space): they are dropped rather than allowed to decay it.
  LightState& l = lights[rb.light];
  const float y = Luma(*avg);
  // The star's core in the HDR scene is far brighter than anything else that
  // could be at its position (sky, a strut); a window without such a pixel is
  // not the star.
  const bool accept = y > 0.f && max_luma >= kMinPeakPixelLuma && y >= kMinSampleFraction * l.measured_peak;
  if (accept) {
    // the peak forgets slowly, so a far (dim) star or one bright foreign
    // sample does not lock the gate for good
    l.measured_peak = std::max(l.measured_peak * kPeakDecay, y);
    l.ring[l.ring_pos] = *avg;
    l.ring_pos = (l.ring_pos + 1) % static_cast<uint32_t>(l.ring.size());
    l.ring_count = std::min<uint32_t>(l.ring_count + 1, static_cast<uint32_t>(l.ring.size()));
    l.measured_acc = RobustColour(l.ring, l.ring_count, &l.measured_used);
    l.measured_valid = true;
    ++l.measured_samples;
  }
  if (config.probe_log != 0.f && (l.measured_samples <= kReadbackLogPerStar || stat_readbacks % 50 == 0)) {
    const float s3 = l.measured_acc.r + l.measured_acc.g + l.measured_acc.b;
    std::stringstream s;
    s << "starlight readback: light " << rb.light + 1 << (accept ? " sample (" : " dropped (") << avg->r << "," << avg->g
      << "," << avg->b << ") luma " << y << " brightest " << max_luma << " peak " << l.measured_peak << " from "
      << std::hex << rb.target << std::dec
      << " " << rb.width << "x" << rb.height << " fmt" << static_cast<uint32_t>(rb.format) << " at " << rb.px << ","
      << rb.py << " -> chroma (" << (s3 > 0 ? l.measured_acc.r / s3 : 0) << "," << (s3 > 0 ? l.measured_acc.g / s3 : 0)
      << "," << (s3 > 0 ? l.measured_acc.b / s3 : 0) << ")";
    reshade::log::message(reshade::log::level::info, s.str().c_str());
  }
}

// ---- star draw -------------------------------------------------------------
inline const BufferShadow* Bound(const Bindings& b, int stage, int slot, uint64_t& offset) {
  const auto& range = b.cb[stage][slot];
  if (range.buffer.handle == 0u) return nullptr;
  auto it = shadows.find(range.buffer.handle);
  if (it == shadows.end()) return nullptr;
  offset = range.offset;
  return &it->second;
}

inline bool OnStarDraw(reshade::api::command_list* cmd_list, uint32_t crc) {
  if (in_state_lock) return true;
  auto si = kStarShaders.find(crc);
  if (si == kStarShaders.end()) return true;
  const StarShader& star = si->second;

  StateLock lock;
  ++stat_star_draws;
  ++stat_fx_draws[static_cast<size_t>(star.fx)];

  auto bit = bindings.find(reinterpret_cast<uint64_t>(cmd_list));
  if (bit == bindings.end()) {
    ++stat_star_unbound;
    return true;
  }
  uint64_t off0 = 0, off1 = 0, off2 = 0;
  const BufferShadow* b0 = Bound(bit->second, 0, 0, off0);  // VS b0: object matrices
  const BufferShadow* b1 = Bound(bit->second, 1, 1, off1);  // PS b1: GlobalViewData
  const BufferShadow* b2 = Bound(bit->second, 1, 2, off2);  // PS b2: star colours
  if (b0 == nullptr || b1 == nullptr || b2 == nullptr || !b1->gvd_valid || off0 != 0 || off2 != 0
      || b0->bytes.size() < kSharedObjectToClip + 64 || b2->bytes.size() < star.colour_offset + 12) {
    ++stat_star_unbound;
    return true;
  }

  float m[4][4];
  std::memcpy(m, b0->bytes.data() + kSharedObjectToClip, sizeof(m));
  float colour[3];
  std::memcpy(colour, b2->bytes.data() + star.colour_offset, sizeof(colour));
  if (!Finite(&m[0][0], 16) || !Finite(colour, 3)) return true;

  const Rgb seen{colour[0], colour[1], colour[2]};  // fallback until the star has been measured
  const Rgb sig{colour[0], colour[1], colour[2]};

  // Probe log: dump each distinct star's constants (c0..c3) and its textures once.
  if (config.probe_log != 0.f && star_dumps_seen.size() < kStarDumpCap) {
    const size_t n = std::min<size_t>(b2->bytes.size(), 64);
    char kb[96];
    std::snprintf(kb, sizeof(kb), "%s:%.3f,%.3f,%.3f", FxName(star.fx), sig.r, sig.g, sig.b);  // ignore jitter
    if (star_dumps_seen.insert(kb).second) {
      std::stringstream s;
      s << "starlight star: " << FxName(star.fx) << " b2";
      for (size_t k = 0; k + 4 <= n; k += 4) {
        float f;
        std::memcpy(&f, b2->bytes.data() + k, 4);
        s << (k % 16 == 0 ? " c" + std::to_string(k / 16) + "=(" : ",") << f << (k % 16 == 12 ? ")" : "");
      }
      const GvdFields& gg = b1->gvd;
      s << " light0=(" << gg.colour[0][0] << "," << gg.colour[0][1] << "," << gg.colour[0][2] << ")"
        << " seen=(" << seen.r << "," << seen.g << "," << seen.b << ")";
      auto* device = cmd_list->get_device();
      for (size_t t = 0; t < bit->second.ps_srv.size(); ++t) {
        const auto view = bit->second.ps_srv[t];
        if (view.handle == 0u) continue;
        const auto res = device->get_resource_from_view(view);
        if (res.handle == 0u) continue;
        const auto d = device->get_resource_desc(res);
        if (d.type != reshade::api::resource_type::texture_2d) continue;
        s << " t" << t << "=" << std::hex << res.handle << std::dec << ":fmt" << static_cast<uint32_t>(d.texture.format)
          << ":" << d.texture.width << "x" << d.texture.height << ":mips" << d.texture.levels;
      }
      reshade::log::message(reshade::log::level::info, s.str().c_str());
    }
  }

  // star centre candidates: gStellarBodyPosition, and the object origin
  const GvdFields& g = b1->gvd;
  const float* cands[2] = {g.body_pos, nullptr};
  static const float origin[3] = {0, 0, 0};
  cands[1] = origin;

  for (int i = 0; i < 2; ++i) {
    Rgb gc{g.colour[i][0], g.colour[i][1], g.colour[i][2]};
    if (!(Luma(gc) > 0.f)) continue;
    {
      // -dir points at the light (confirmed in-game: cos = 1.0)
      const float L[3] = {-g.dir[i][0], -g.dir[i][1], -g.dir[i][2]};
      float lc[4];
      for (int k = 0; k < 4; ++k)
        lc[k] = g.to_clip_t[0][k] * L[0] + g.to_clip_t[1][k] * L[1] + g.to_clip_t[2][k] * L[2];
      for (const float* p : cands) {
        float sc[4];
        for (int k = 0; k < 4; ++k) sc[k] = m[k][0] * p[0] + m[k][1] * p[1] + m[k][2] * p[2] + m[k][3];
        const float c = CosXYW(sc, lc);
        stat_best_cos[i] = std::max(stat_best_cos[i], c);
        const float threshold = std::cos(config.match_degrees * 3.14159265f / 180.f);
        if (c < threshold) continue;
        FrameMatch& fm = frame_match[i];
        const bool better = !fm.any || FxRank(star.fx) < FxRank(fm.fx) || (FxRank(star.fx) == FxRank(fm.fx) && c > fm.cos);
        if (better) {
          fm.any = true, fm.fx = star.fx, fm.colour = seen, fm.sig_colour = sig, fm.cos = c;
        }
        if (const auto k = static_cast<size_t>(star.fx); !fm.fx_any[k] || c > fm.fx_cos[k]) {
          fm.fx_any[k] = true, fm.fx_sig[k] = sig, fm.fx_cos[k] = c;
        }
        // The surface draw tells where the star is on screen and which target
        // it is drawn into: sample the rendered colour there at present. Not
        // while the scanner is open: a star drawn near a light the scanner hold
        // keeps on its star may be another one (measured policies)
        if (star.fx == StarFx::Surface && sc[3] > 0.f && bit->second.rt0.handle != 0u && !scanner_open) {
          const float nx = sc[0] / sc[3], ny = sc[1] / sc[3];
          if (std::abs(nx) < 0.95f && std::abs(ny) < 0.95f)
            probe[i] = {true, bit->second.rt0, {nx, ny}, frame_index, reinterpret_cast<uint64_t>(cmd_list),
                        probe[i].last_sampled};
        }
      }
    }
  }
  if (experiment::Selected()) experiment::OnStarDraw(star.fx, sig, m, *b0, *b1);
  return true;
}

// ---- per frame -------------------------------------------------------------
constexpr uint32_t kIdentityHold = 300;  // frames a better-ranked identity outranks a worse-ranked match

inline void ResetMeasurement(LightState& l) {
  l.measured_valid = false;
  l.measured_samples = l.measured_used = 0;
  l.measured_peak = 0.f;
  l.measured_acc = {};
  l.ring_count = l.ring_pos = 0;
  l.l_corona = false;  // identity-bound like the measurement
}

inline void EndFrame() {
  StateLock lock;
  ++frame_index;
  bool learned_changed = false;

  // A hyperspace arrival: a light whose star was last matched before the
  // tunnel still holds a star of the previous system. Light 0 drops it by
  // itself (dark in the tunnel, new direction after), but a light that never
  // goes dark and never moves kept it for good: light 1's dim fill light
  // lined up with the L primary of Col 285 Sector BC-R b6-2 while the ship
  // turned for the jump and stayed that L dwarf through 13 later systems.
  // A jump is the countdown (~5 s, the old system still drawn, StartJump at
  // its start), then the tunnel (~13 s, no star drawn), then FSDJump. Half
  // way from StartJump to now lies in the tunnel, where nothing can match:
  // a last match before it is the old system's (the fill light matched 0.7 s
  // before StartJump), one after it is the arrival star's. Measured in
  // seconds, not frames: the frame rate can drop in the tunnel (alt-tabbed
  // under a background frame cap) and move a frame-count half way back into
  // the countdown. Checked before this frame's matches, so a star seen this
  // frame is identified again at once.
  const auto now = std::chrono::steady_clock::now();
  if (arrival_seq != identity_seq) {
    identity_seq = arrival_seq;
    const auto jump = now - jump_start_time;
    if (jump >= kMinJumpSeconds) {
      const auto half_way = jump_start_time + jump / 2;
      for (auto& l : lights) {
        if (!l.known || l.last_match >= half_way) continue;
        // the test mode remembered it in the new visit (its journal reader
        // sees FSDJump first) and would restore it by direction at once
        if (experiment::Selected()) experiment::Forget(l.signature);
        l.known = false;
      }
    }
  }

  // after the scanner closed, the view is the cockpit's again: each light's
  // next lit frame takes its direction as it is (see the scanner hold below)
  static bool scanner_was_open = false;
  static std::array<bool, 2> retake_dir{};
  if (scanner_was_open && !scanner_open) retake_dir = {true, true};
  scanner_was_open = scanner_open;

  for (int i = 0; i < 2; ++i) {
    LightState& l = lights[i];
    const bool active = latest_gvd_valid
                        && Luma({latest_gvd.colour[i][0], latest_gvd.colour[i][1], latest_gvd.colour[i][2]}) > 0.f;
    bool jumped = false, scanner_hold = false;
    if (active) {
      const float* d = latest_gvd.dir[i];
      const float dot = l.dir[0] * d[0] + l.dir[1] * d[1] + l.dir[2] * d[2];
      // a sudden jump in direction = a different star (jump, binary swap);
      // also checked when the light comes back after being dark
      jumped = l.known && !retake_dir[i] && dot < kJumpCos;
      retake_dir[i] = false;
      // Scanner hold: zoomed in on a body, the Full Spectrum System Scanner
      // lights it from that body's side, where no star is drawn (CSI+46-20087,
      // 5 Nov: light 0 swung 70 to 165 degrees off its star for each zoom, the
      // star was lost and the body lit in the game's own colour). While the
      // scanner is open a known light keeps its star, its tint and the
      // direction it had before the scanner (frozen even for small steps, so a
      // zoom that swings the light over several frames is caught too). On the
      // light's first lit frame after the scanner closes, the direction is
      // taken as it is, not checked
      // for a jump: the ship keeps flying while scanning (supercruise), so the
      // star may have moved more than 3 degrees from the frozen direction by
      // then, and if it is not drawn that frame the jump would drop it. Once
      // more than 3 degrees off while open, a star drawn in
      // the zoomed view does not take over (the owner's choice: no tint change
      // at all, even for a body that orbits another star).
      scanner_hold = jumped && scanner_open;
      if (jumped && !scanner_open && !frame_match[i].any) l.known = false;
      if (!(scanner_open && l.known)) std::memcpy(l.dir, d, sizeof(l.dir));
      l.game_colour = {latest_gvd.colour[i][0], latest_gvd.colour[i][1], latest_gvd.colour[i][2]};
      l.frames_inactive = 0;
    } else if (++l.frames_inactive > kForgetAfterFrames) {
      l.known = false;  // dark for long: whatever lights up next is treated as new
    }
    l.active = active;

    if (!l.known) ResetMeasurement(l);  // a new star: measure afresh
    const FrameMatch& fm = frame_match[i];
    // held by the scanner: a match is another star's, so it neither takes over
    // nor learns this star's class
    if (fm.any && !scanner_hold) {
      const std::string sig = SignatureKey(fm.fx, fm.sig_colour);
      // A worse-ranked draw (the corona billboard while the surface is briefly
      // unmatched) must not replace a better identity of the same star: its
      // signature has no learned class and the light would snap to the
      // corona's constant. It may only take over after a direction jump or
      // once the better source has been silent for a while.
      const bool keep_current = l.known && !jumped && FxRank(fm.fx) > FxRank(l.source)
                                && l.frames_since_match < kIdentityHold;
      if (!keep_current) {
        if (l.known && sig != l.signature) ResetMeasurement(l);
        l.known = true;
        l.source = fm.fx;
        l.star_colour = fm.colour;
        l.match_cos = fm.cos;
        l.frames_since_match = 0;
        l.last_match = now;
        l.signature = sig;
        l.cls = LookupClass(l.signature);
      }
      // propagate a known class to the other draw kinds seen for this star;
      // an exact-match class only from an exact match, or a lookalike's
      // other draws would become exact entries (see ExactOnly)
      if (l.known && !l.cls.empty() && (!ExactOnly(l.cls) || LearnedExactly(l))) {
        for (size_t k = 0; k < fm.fx_any.size(); ++k) {
          if (!fm.fx_any[k]) continue;
          const std::string other = SignatureKey(static_cast<StarFx>(k), fm.fx_sig[k]);
          if (other.empty() || LookupClass(other) == l.cls) continue;
          learned[other] = l.cls;
          learned_changed = true;
          std::string msg = "starlight: learned " + other + " = " + l.cls + " (from " + l.signature + ")";
          reshade::log::message(reshade::log::level::info, msg.c_str());
        }
      }
      // sticky for this identity: the corona is not matched every frame. Only
      // from a frame whose match became the identity: when a worse-ranked draw
      // is kept out, the identity's own draw is unmatched and the corona seen
      // may be another star's
      for (size_t k = 0; !keep_current && k < fm.fx_any.size() && l.known && !l.l_corona; ++k)
        if (fm.fx_any[k] && IsLDwarfCorona(static_cast<StarFx>(k), fm.fx_sig[k])) l.l_corona = true;
    } else if (!scanner_hold) {
      // not counted while held: a long scan would otherwise let a corona-only
      // match at scanner close replace the surface identity (kIdentityHold)
      ++l.frames_since_match;
    }
  }

  // test-mode detection (starlight_experiment.hpp) builds its own view of the
  // lights from the result above; the default path below is unaffected
  if (experiment::Selected()) experiment::EndFrame(arrival_seq);
  experiment::selected_flag = experiment::Selected();
  for (auto& l : lights) UpdateApplied(l, arrival_seq);
  class_tuned_now = false;

  for (int i = 0; i < 2 && config.probe_log != 0.f && transition_lines < kTransitionLogCap; ++i) {
    const LightState& l = experiment::ActiveLight(i);
    std::string state = l.known ? l.signature : "no star";
    if (l.holding) state += l.fading ? " (tint fading)" : " (tint held)";
    if (l.rolling) state += " rolling";
    if (state == transition_state[i]) continue;
    transition_state[i] = state;
    ++transition_lines;
    std::stringstream s;
    s << "starlight tint: frame " << frame_index << " L" << i << " " << state << " | dir=(" << l.dir[0] << "," << l.dir[1] << ","
      << l.dir[2] << ") col=(" << l.game_colour.r << "," << l.game_colour.g << "," << l.game_colour.b << ")";
    if (l.applied_valid) s << " tint=(" << l.applied.r << "," << l.applied.g << "," << l.applied.b << ")";
    if (l.base_valid) s << " base=(" << l.base_colour.r << "," << l.base_colour.g << "," << l.base_colour.b << ")" << (l.base_pure ? "" : " mixed");
    s << " variants=" << frame_keys[i].size() << " matched=" << frame_match[i].any << (map_open ? " map" : "")
      << (hyperspace_jump ? " hyperspace" : "");
    reshade::log::message(reshade::log::level::info, s.str().c_str());
  }

  // Teacher: just after arriving, light 0 is the arrival star.
  if (config.auto_learn != 0.f && arrival_seq != arrival_seq_used && !arrival_class.empty()) {
    if (arrival_frame == 0) arrival_frame = frame_index;
    LightState& l = lights[0];
    if (l.known && l.frames_since_match == 0 && !l.signature.empty()) {
      if (!learned.contains(l.signature)) {
        learned[l.signature] = arrival_class;
        l.cls = arrival_class;
        learned_changed = true;
        std::string msg = "starlight: learned " + l.signature + " = " + arrival_class;
        reshade::log::message(reshade::log::level::info, msg.c_str());
      }
      arrival_seq_used = arrival_seq;
      arrival_frame = 0;
    } else if (frame_index - arrival_frame > 600) {  // gave up (~10 s)
      arrival_seq_used = arrival_seq;
      arrival_frame = 0;
    }
  }
  if (learned_changed) SaveSignatures();

  if (config.probe_log != 0.f && frame_index % 120 == 0) {
    std::stringstream s;
    s << "starlight probe: gvd=" << stat_gvd_uploads << "/" << stat_gvd_rejected << " size=" << stat_gvd_size_seen
      << " stars=" << stat_star_draws << " unbound=" << stat_star_unbound << " fx[";
    for (size_t k = 0; k < stat_fx_draws.size(); ++k) s << stat_fx_draws[k] << (k + 1 < stat_fx_draws.size() ? "," : "]");
    for (int i = 0; i < 2; ++i) {
      const auto& l = lights[i];
      s << " | L" << i << (l.active ? "" : " off") << " dir=(" << l.dir[0] << "," << l.dir[1] << "," << l.dir[2] << ")"
        << " col=(" << l.game_colour.r << "," << l.game_colour.g << "," << l.game_colour.b << ") best_cos=" << stat_best_cos[i]
        << " variants=" << frame_keys[i].size();
      if (!l.active) s << " dark=" << l.frames_inactive;
      if (l.known) s << " star=" << FxName(l.source) << " " << l.signature << " class=" << l.cls;
      else if (l.holding) s << (l.fading ? " tint faded" : " holding tint");
      if (l.known && PolicyClass(l) != l.cls) {
        const std::string pc = PolicyClass(l);
        s << " policy=" << (pc.empty() ? "default (no exact match)" : pc) << (pc == "L" ? " (L corona)" : pc == "Y" ? " (Y/T band)" : "");
      }
    }
    if (scanner_open) s << " | scanner open";
    s << " | gvd/frame=" << frame_gvd_uploads << " colour copies: kinds=" << hot_kinds.size()
      << " patched=" << stat_list_patched << " matched/frame=" << stat_list_matched_frame;
    // atmosphere handling (7 Nov): light 0's unattenuated base, the sky light at
    // 416 (original) and whether it is a filtered copy of that base, copies
    // recoloured with their filter carried over, frames the base was held
    const Rgb sky{stat_sky_colour[0], stat_sky_colour[1], stat_sky_colour[2]};
    s << " | atmo: base0=";
    if (lights[0].base_valid) s << "(" << lights[0].base_colour.r << "," << lights[0].base_colour.g << "," << lights[0].base_colour.b << ")";
    else s << "none";
    if (frame_gvd_uploads > 0) s << " sky=(" << sky.r << "," << sky.g << "," << sky.b << ")";  // this frame's, not a stale one
    else s << " sky=none";
    s << (frame_gvd_uploads > 0 && lights[0].base_valid && FilteredChannel(sky, lights[0].base_colour, kCarryBand) >= 0 ? " sky-filtered" : "")
      << (lights[0].base_valid && !lights[0].base_pure ? " base-mixed" : "") << " filtered=" << stat_filtered_copies
      << " held=" << stat_base_held[0];
    reshade::log::message(reshade::log::level::info, s.str().c_str());
  }

  frame_match = {};
  stat_list_matched_frame = 0;
  stat_gvd_per_frame = frame_gvd_uploads;
  for (int i = 0; i < 2; ++i) stat_variants[i] = static_cast<uint32_t>(frame_keys[i].size());
  // unattenuated light colour = component-wise max of this frame's and last frame's variants
  for (int i = 0; i < 2; ++i) {
    // The light jumped to another star this frame: last frame's variants are the
    // previous star's and stay out, or the base would be a mix of two lights for
    // a frame (wrong gain, and no filter carry-over while it is not pure).
    const bool jumped = !frame_keys[i].empty()
                        && std::all_of(frame_keys[i].begin(), frame_keys[i].end(), [](const ColourKey& k) { return k.jumped; });
    std::vector<Rgb> variants;
    for (const auto* set : {&frame_keys[i], &prev_keys[i]}) {
      if (jumped && set == &prev_keys[i]) continue;
      for (const ColourKey& k : *set) {
        float c[3];
        std::memcpy(c, k.w, sizeof(c));
        variants.push_back({c[0], c[1], c[2]});
      }
    }
    if (variants.empty()) continue;
    LightState& l = lights[i];
    // Only filtered variants in both frames (the Galaxy Map on an atmospheric
    // world uploads just the filtered light: 7 Nov log, 23:17:54): keep the
    // unattenuated base, scaled with the kept channel so it follows the light's
    // drift. Rebuilt from them, the base would be the filtered colour, every
    // copy would lose its filter, and the first frame after the map (the base
    // lags a frame) would light the ship cyan-white. Only from a pure base: a
    // per-channel mix of two lights (hand-over) has every later colour as a
    // "filter" of it and would be held for good (review, 8 Nov).
    bool hold = l.base_valid && l.base_pure && !jumped;
    float scale = 0.f;
    for (const Rgb& v : variants) {
      if (!hold) break;
      const int k = FilteredChannel(v, l.base_colour);
      if (k < 0) hold = false;
      else scale = std::max(scale, Channel(v, k) / Channel(l.base_colour, k));
    }
    if (hold) {
      ++stat_base_held[i];
      if (scale != 1.f) l.base_colour = {l.base_colour.r * scale, l.base_colour.g * scale, l.base_colour.b * scale};
    } else {
      Rgb mx{0, 0, 0};
      for (const Rgb& v : variants) mx = {std::max(mx.r, v.r), std::max(mx.g, v.g), std::max(mx.b, v.b)};
      l.base_colour = mx;
      // pure: the max is (to drift) one of the variants, so no other light mixed in
      auto within = [](float a, float b) { return std::abs(a - b) <= std::max(a, b) * kKeptTolerance; };
      l.base_pure = std::any_of(variants.begin(), variants.end(),
                                [&](const Rgb& v) { return within(v.r, mx.r) && within(v.g, mx.g) && within(v.b, mx.b); });
    }
    l.base_valid = true;
  }
  if (experiment::Selected())  // test mode: its view uses this frame's unattenuated colour too
    for (int i = 0; i < 2; ++i)
      experiment::view[i].base_valid = lights[i].base_valid, experiment::view[i].base_colour = lights[i].base_colour,
      experiment::view[i].base_pure = lights[i].base_pure;
  prev_keys = std::move(frame_keys);
  for (auto& k : frame_keys) k.clear();
  jump_base = {};
  frame_gvd_uploads = 0;
  frame_gvd_luma = -1.f;  // next frame picks its own brightest upload
  discovery_budget = (frame_index % light_list::kDiscoveryPeriod == 0) ? light_list::kDiscoveryBytes : 0;

  if (scan_frames_left > 0 && --scan_frames_left == 0) {
    std::stringstream s;
    s << "starlight scan: finished, " << scan_buffers << " buffer writes / " << (scan_bytes >> 10)
      << " KB searched, " << scan_hits_logged << " hits logged, buffers with hits: " << scan_hit_handles.size()
      << ", hot kinds: " << hot_kinds.size();
    reshade::log::message(reshade::log::level::info, s.str().c_str());
  }
  stat_best_cos[0] = stat_best_cos[1] = -2.f;
}

// ---- journal teacher -------------------------------------------------------
inline std::filesystem::path JournalDir() {
  PWSTR p = nullptr;
  std::filesystem::path out;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &p)))
    out = std::filesystem::path(p) / "Frontier Developments" / "Elite Dangerous";
  CoTaskMemFree(p);
  return out;
}

inline std::string JsonField(const std::string& line, const char* key) {
  const std::string k = std::string("\"") + key + "\":\"";
  auto a = line.find(k);
  if (a == std::string::npos) return {};
  a += k.size();
  auto b = line.find('"', a);
  return b == std::string::npos ? std::string{} : line.substr(a, b - a);
}

inline double JsonNumber(const std::string& line, const char* key, double fallback) {
  const std::string k = std::string("\"") + key + "\":";
  const auto a = line.find(k);
  if (a == std::string::npos) return fallback;
  const char* p = line.c_str() + a + k.size();
  while (*p == ' ') ++p;
  char* end = nullptr;
  const double v = std::strtod(p, &end);
  return end == p ? fallback : v;
}

inline void JournalLoop() {
  const auto dir = JournalDir();
  std::filesystem::path file;
  std::streamoff pos = 0;
  std::string pending;
  while (journal_run) {
    // Folder errors (Saved Games on a network or sync drive dropping out) go
    // through the error codes below: a listing cut short skips the pass, and a
    // new journal whose size cannot be read keeps the old one; either way the
    // next pass, a second later, carries on from the same file and position.
    // The catch is the last resort for anything else (an allocation failure):
    // an exception escaping this thread would end the game (std::terminate).
    // It drops the pass, which the next pass re-reads from the same position.
    try {
      std::error_code ec;
      std::filesystem::path newest;
      std::filesystem::file_time_type t{};
      // increment(ec), not a range-for: the range-for's operator++ throws on an
      // I/O error part-way through the listing
      for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& e = *it;
        const auto n = e.path().filename().wstring();  // string() throws on a file name outside the code page
        if (n.rfind(L"Journal.", 0) != 0 || e.path().extension() != ".log") continue;
        std::error_code wt_ec;
        auto wt = e.last_write_time(wt_ec);
        if (newest.empty() || wt > t) newest = e.path(), t = wt;
      }
      // a listing cut short may have missed the newest file: switching to an
      // older one and back would skip the events written meanwhile
      if (ec) newest.clear();
      if (!newest.empty()) {
        if (newest != file) {  // start at the end of a new file: only live events teach
          std::error_code size_ec;
          const auto size = std::filesystem::file_size(newest, size_ec);
          // on an error keep the old file (size would be -1 and stall the reader)
          if (!size_ec) file = newest, pos = static_cast<std::streamoff>(size);
        }
        std::ifstream f(file, std::ios::binary);
        f.seekg(pos);
        std::string line;
        while (std::getline(f, line)) {
          if (line.find("\"event\":\"StartJump\"") != std::string::npos
              && line.find("\"JumpType\":\"Hyperspace\"") != std::string::npos) {
            pending = JsonField(line, "StarClass");
            StateLock lock;
            jump_start_time = std::chrono::steady_clock::now();
            hyperspace_jump = !pending.empty();  // FSDJump clears it only with a class pending
          } else if (line.find("\"event\":\"FSDJump\"") != std::string::npos && !pending.empty()) {
            StateLock lock;
            arrival_class = pending;
            ++arrival_seq;
            hyperspace_jump = false;
            arrival_frame = 0;
            pending.clear();
          }
        }
        if (f.eof()) {
          f.clear();
          f.seekg(0, std::ios::end);
        }
        if (auto p = f.tellg(); p >= 0) pos = p;
      }
    } catch (...) {
      static bool logged = false;  // once: a pass that keeps failing would flood the log
      if (!logged) {
        logged = true;
        reshade::log::message(reshade::log::level::warning, "starlight: journal reader error, pass skipped");
      }
    }
    // Status.json between journal passes, 4 times a second: is the scanner open
    // (the scanner hold in EndFrame). The game rewrites the file in place, so a
    // read without "Flags" and "GuiFocus" (half written, or the main menu)
    // changes nothing: a missing GuiFocus read as 0 would end a hold mid-zoom.
    for (int i = 0; i < 4 && journal_run; ++i) {
      try {
        // no Saved Games folder: no status (not a Status.json beside the game)
        std::ifstream f(dir.empty() ? std::filesystem::path() : dir / "Status.json", std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (text.find("\"Flags\"") != std::string::npos && text.find("\"GuiFocus\":") != std::string::npos) {
          StateLock lock;
          const double gui_focus = JsonNumber(text, "GuiFocus");
          scanner_open = gui_focus == 9.0;
          map_open = gui_focus >= 6.0 && gui_focus <= 8.0;
        }
      } catch (...) {  // as above: an exception must not end the game
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }
}

// ---- ReShade events --------------------------------------------------------
inline void OnInitResource(reshade::api::device*, const reshade::api::resource_desc& desc,
                           const reshade::api::subresource_data* initial, reshade::api::resource_usage,
                           reshade::api::resource resource) {
  if (in_state_lock) return;
  if (desc.type != reshade::api::resource_type::buffer) return;
  const uint64_t size = desc.buffer.size;
  const auto usage = static_cast<uint32_t>(desc.usage);
  const bool is_cb = (usage & static_cast<uint32_t>(reshade::api::resource_usage::constant_buffer)) != 0u;
  const bool is_gvd = is_cb && size >= gvd::kSize && size <= gvd::kMaxSize;
  if (!is_gvd) {
    StateLock lock;
    any_buffers[resource.handle] = {size, usage, nullptr};
  }
  if (!is_cb) return;
  if (!is_gvd && size > kSmallBufferMax) return;
  StateLock lock;
  auto& sh = shadows[resource.handle];
  sh = {};
  sh.size = size;
  sh.is_gvd = is_gvd;
  if (is_gvd) stat_gvd_size_seen = size;
  if (initial != nullptr && initial->data != nullptr && !is_gvd) {
    auto* p = static_cast<const uint8_t*>(initial->data);
    sh.bytes.assign(p, p + size);
  }
}

inline void OnDestroyResource(reshade::api::device* device, reshade::api::resource resource) {
  if (in_state_lock) return;
  StateLock lock;
  shadows.erase(resource.handle);
  any_buffers.erase(resource.handle);
  for (auto& p : probe)
    if (p.target.handle == resource.handle) p = {};
  for (auto& [cl, b] : bindings)
    if (b.rt0.handle == resource.handle) b.rt0 = {};
  (void)device;
}

inline void OnBindRenderTargets(reshade::api::command_list* cmd_list, uint32_t count,
                                const reshade::api::resource_view* rtvs, reshade::api::resource_view) {
  if (in_state_lock) return;
  reshade::api::resource rt{};
  if (count > 0 && rtvs != nullptr && rtvs[0].handle != 0u) rt = cmd_list->get_device()->get_resource_from_view(rtvs[0]);
  // The target the star was drawn into is being switched away: the star pass
  // is complete, copy the window out now (before anything reuses the target).
  StarProbe p;
  int light = -1;
  {
    StateLock lock;
    auto& b = bindings[reinterpret_cast<uint64_t>(cmd_list)];
    const auto previous = b.rt0;
    b.rt0 = rt;
    if (previous.handle != 0u && previous.handle != rt.handle && !readback.pending) {
      for (int i = 0; i < 2 && light < 0; ++i) {
        StarProbe& q = probe[i];
        if (!q.want || q.cmd_list != reinterpret_cast<uint64_t>(cmd_list) || q.target.handle != previous.handle) continue;
        q.want = false;
        if (q.frame != frame_index || frame_index - q.last_sampled < kProbePeriod) continue;
        p = q;
        light = i;
      }
    }
  }
  if (light >= 0) CopyStarWindow(cmd_list, p, light);
}

inline void OnMapBufferRegion(reshade::api::device*, reshade::api::resource resource, uint64_t offset, uint64_t,
                              reshade::api::map_access access, void** data) {
  if (in_state_lock) return;
  if (data == nullptr || *data == nullptr || offset != 0 || access == reshade::api::map_access::read_only) return;
  StateLock lock;
  auto it = shadows.find(resource.handle);
  if (it != shadows.end()) it->second.mapped = static_cast<uint8_t*>(*data);
  auto ab = any_buffers.find(resource.handle);
  if (ab != any_buffers.end() && latest_gvd_valid && WantScan(ab->second)) {
    ab->second.mapped = static_cast<uint8_t*>(*data);
  }
}

inline void OnUnmapBufferRegion(reshade::api::device*, reshade::api::resource resource) {
  if (in_state_lock) return;
  StateLock lock;
  auto it = shadows.find(resource.handle);
  if (it != shadows.end() && it->second.mapped != nullptr) {
    OnBufferData(it->second, it->second.mapped);
    it->second.mapped = nullptr;
  }
  auto ab = any_buffers.find(resource.handle);
  if (ab != any_buffers.end() && ab->second.mapped != nullptr) {
    ScanBuffer(resource.handle, ab->second, ab->second.mapped, ab->second.size, "map");
    ab->second.mapped = nullptr;
  }
}

inline bool OnUpdateBufferRegion(reshade::api::device* device, const void* data, reshade::api::resource dest,
                                 uint64_t dest_offset, uint64_t size) {
  if (in_state_lock) return false;
  if (in_own_update || data == nullptr) return false;
  std::vector<uint8_t> copy;
  bool changed = false;
  {
    StateLock lock;
    auto it = shadows.find(dest.handle);
    if (it != shadows.end() && dest_offset == 0) {
      const uint64_t n = size == UINT64_MAX ? it->second.size : size;
      if (n >= it->second.size) {
        copy.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + it->second.size);
        changed = OnBufferData(it->second, copy.data());
        size = copy.size();
      }
    }
    auto ab = any_buffers.find(dest.handle);
    if (ab != any_buffers.end()) {
      const uint64_t n = size == UINT64_MAX ? ab->second.size - dest_offset : size;
      if (n > 0 && n <= light_list::kScanMax) {
        if (copy.empty()) copy.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + n);
        changed = ScanBuffer(dest.handle, ab->second, copy.data(), copy.size(), "update") || changed;
      }
    }
    if (!changed) return false;
  }
  in_own_update = true;
  device->update_buffer_region(copy.data(), dest, dest_offset, copy.size());
  in_own_update = false;
  return true;
}

// Diagnostic: show where buffers holding light records are copied to.
inline bool OnCopyBufferRegion(reshade::api::command_list*, reshade::api::resource src, uint64_t src_offset,
                               reshade::api::resource dst, uint64_t dst_offset, uint64_t size) {
  if (in_state_lock) return false;
  StateLock lock;
  if (scan_frames_left <= 0 || !scan_hit_handles.contains(src.handle) || scan_hits_logged >= kScanLogCap) return false;
  ++scan_hits_logged;
  auto d = any_buffers.find(dst.handle);
  std::stringstream s;
  s << "starlight scan: copy " << std::hex << src.handle << std::dec << "+" << src_offset << " -> " << std::hex
    << dst.handle << std::dec << "+" << dst_offset << " (" << size << " bytes, dst size "
    << (d != any_buffers.end() ? d->second.size : 0) << " usage=0x" << std::hex
    << (d != any_buffers.end() ? d->second.usage : 0) << ")";
  reshade::log::message(reshade::log::level::info, s.str().c_str());
  return false;
}

inline bool OnCopyResource(reshade::api::command_list* cmd_list, reshade::api::resource src, reshade::api::resource dst) {
  if (in_state_lock) return false;
  return OnCopyBufferRegion(cmd_list, src, 0, dst, 0, UINT64_MAX);
}

inline void StartScan() {
  StateLock lock;
  scan_frames_left = 180;
  scan_hits_logged = 0;
  scan_buffers = 0;
  scan_bytes = 0;
  scan_seen.clear();
  scan_hit_handles.clear();
  std::stringstream s;
  s << "starlight scan: start. light 1 dir=(" << latest_gvd.dir[0][0] << "," << latest_gvd.dir[0][1] << ","
    << latest_gvd.dir[0][2] << ") col=(" << latest_gvd.colour[0][0] << "," << latest_gvd.colour[0][1] << ","
    << latest_gvd.colour[0][2] << ")  light 2 dir=(" << latest_gvd.dir[1][0] << "," << latest_gvd.dir[1][1] << ","
    << latest_gvd.dir[1][2] << ") col=(" << latest_gvd.colour[1][0] << "," << latest_gvd.colour[1][1] << ","
    << latest_gvd.colour[1][2] << ")";
  reshade::log::message(reshade::log::level::info, s.str().c_str());
}

inline void OnPushDescriptors(reshade::api::command_list* cmd_list, reshade::api::shader_stage stages,
                              reshade::api::pipeline_layout, uint32_t,
                              const reshade::api::descriptor_table_update& update) {
  if (in_state_lock) return;
  if (update.descriptors == nullptr) return;
  int stage = -1;
  if (stages == reshade::api::shader_stage::vertex) stage = 0;
  if (stages == reshade::api::shader_stage::pixel) stage = 1;
  if (stage < 0) return;
  if (update.type == reshade::api::descriptor_type::shader_resource_view) {
    if (stage != 1) return;
    const auto* views = static_cast<const reshade::api::resource_view*>(update.descriptors);
    StateLock lock;
    auto& b = bindings[reinterpret_cast<uint64_t>(cmd_list)];
    for (uint32_t i = 0; i < update.count; ++i) {
      const uint32_t slot = update.binding + i;
      if (slot < b.ps_srv.size()) b.ps_srv[slot] = views[i];
    }
    return;
  }
  if (update.type != reshade::api::descriptor_type::constant_buffer) return;
  const auto* ranges = static_cast<const reshade::api::buffer_range*>(update.descriptors);
  StateLock lock;
  auto& b = bindings[reinterpret_cast<uint64_t>(cmd_list)];
  for (uint32_t i = 0; i < update.count; ++i) {
    const uint32_t slot = update.binding + i;
    if (slot < 3) b.cb[stage][slot] = ranges[i];
  }
}

inline void OnPresent(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, const reshade::api::rect*,
                      const reshade::api::rect*, uint32_t, const reshade::api::rect*) {
  if (swapchain != nullptr && queue != nullptr) {
    const auto bb = swapchain->get_current_back_buffer();
    if (bb.handle != 0u) {
      const auto desc = queue->get_device()->get_resource_desc(bb);
      StateLock lock;
      backbuffer_width = desc.texture.width;
      backbuffer_height = desc.texture.height;
    }
  }
  if (queue != nullptr) RunStarReadback(queue);
  EndFrame();
}

// ---- settings UI -----------------------------------------------------------
inline int label_choice = 0;

inline std::vector<renodx::utils::settings::Setting*> Settings() {
  using renodx::utils::settings::Setting;
  using renodx::utils::settings::SettingValueType;
  return {
      new Setting{
          .key = "StarlightColour",  // renamed when the Saturation mode was dropped, so stored values do not shift
          .binding = &config.mode,
          .value_type = SettingValueType::INTEGER,
          .default_value = 1.f,
          .label = "Starlight Colour",
          .section = "Starlight",
          // Class Table (2) only in the dev build: its placeholder colours ended up
          // looking much like vanilla (owner, 5 Nov). The regular build still
          // reads renodx-starlight.ini, which Star Colour needs for its class
          // rules. A saved 2 is capped to the last label on load (Setting::
          // ReadFromConfig), so it comes back as Star Colour there.
          .tooltip = experiment::kTestModeBuilt
                         ? "Star Colour: tint each light with the colour of the star actually casting it.\n"
                           "Class Table: use renodx-starlight.ini for stars whose class has been learned."
                         : "Star Colour: tint each light with the colour of the star actually casting it.",
          .labels = experiment::kTestModeBuilt ? std::vector<std::string>{"Vanilla", "Star Colour", "Class Table"}
                                               : std::vector<std::string>{"Vanilla", "Star Colour"},
      },
#if RENODX_STARLIGHT_TEST_MODE  // dev build only (starlight_experiment.hpp)
      new Setting{
          .key = "StarlightDetection",
          .binding = &config.detection,
          .value_type = SettingValueType::INTEGER,
          .default_value = 0.f,
          .label = "Detection",
          .section = "Starlight",
          .tooltip = "How a light is tied to its star.\n"
                     "Star draws: the default.\n"
                     "Journal + engine (test): adds the journal (arrival class, the system's stars after a\n"
                     "discovery scan), the drawn star's radius and the engine's local star directions, and\n"
                     "writes renodx-starlight-detection.jsonl next to the game for analysis.",
          .labels = {"Star draws", "Journal + engine (test)"},
          .is_enabled = [] { return config.mode != 0.f; },
      },
#endif
      new Setting{
          .key = "StarlightStrength",
          .binding = &config.strength,
          .default_value = 100.f,
          .label = "Strength",
          .section = "Starlight",
          .max = 100.f,
          .is_enabled = [] { return config.mode != 0.f; },
          .parse = [](float v) { return v * 0.01f; },
      },
      new Setting{
          // 100 on the slider is a chroma multiplier of 0.5 (200 = the raw
          // star colour): the raw colours are more saturated than looks
          // natural in the lit scene. The owner first settled on 0.7, then on
          // 0.5 (2 Nov): G and K stars look most accurate there and SDR clips
          // far less colour. The key is renamed on each rescale so a value
          // saved by an older build is not reused (StarlightSaturation was a
          // percent of 1.0, StarlightChroma a percent of 0.7).
          .key = "StarlightTintChroma",
          .binding = &config.saturation,
          .default_value = 100.f,
          .label = "Saturation",
          .section = "Starlight",
          .tooltip = "Chroma of the tint. 100 is the natural look; above it the colour gets heavy quickly.",
          .max = 200.f,
          .is_enabled = [] { return config.mode != 0.f; },
          .parse = [](float v) { return v * (kNaturalChroma / 100.f); },
      },
      new Setting{
          .key = "StarlightAutoLearn",
          .binding = &config.auto_learn,
          .value_type = SettingValueType::BOOLEAN,
          .default_value = 1.f,
          .label = "Learn classes on arrival",
          .section = "Starlight",
          .tooltip = "After a hyperspace jump the arrival star is lighting you; its class from the\n"
                     "journal is attached to that star's colour signature. Identification itself\n"
                     "never uses the journal.",
      },
      new Setting{
          .key = "StarlightProbeLog",
          .binding = &config.probe_log,
          .value_type = SettingValueType::BOOLEAN,
          .default_value = 0.f,
          .label = "Probe log",
          .section = "Starlight",
          .tooltip = "Every 120 frames, write lights, matches and buffer stats to ReShade.log",
      },
      new Setting{
          .value_type = SettingValueType::BUTTON,
          .label = "Scan buffers for light data (3 s)",
          .section = "Starlight",
          .tooltip = "Searches everything the game uploads for this frame's light direction and colour\n"
                     "and writes the locations to ReShade.log. Expect a short stutter.",
          .on_change = [] { StartScan(); },
      },
      new Setting{
          .value_type = SettingValueType::BUTTON,
          .label = "Reload tables",
          .section = "Starlight",
          .tooltip = "Reads renodx-starlight.ini and renodx-starlight-signatures.ini again.",
          .on_change = [] { LoadTables(); },
      },
#if RENODX_STARLIGHT_TEST_MODE  // dev build only: tuning the shipped class rules
      new Setting{
          .value_type = SettingValueType::CUSTOM,
          .section = "Starlight",
          .on_draw = [] {
            if (!ImGui::CollapsingHeader("Class tuning (dev)")) return false;
            ImGui::TextWrapped(
                "Hue turns a class's tint (degrees). Compress pulls the hues of the class's stars that far "
                "towards Centre (0%% = as they are, 100%% = all on Centre); Centre starts at the class's table "
                "colour. Saturation is the class's chroma multiplier on top of the Saturation slider (100%% = "
                "unchanged); Min and Max sat hold each star's tint between those HSV saturations at slider 100 "
                "(0 and 1 = off; Max rounds off softly). Changes show at once and are written into "
                "renodx-starlight.ini as soon as you let go of the slider.");
            std::map<std::string, std::string> to_save;  // ini key -> value text, written after the lock
            {
              StateLock lock;
              std::set<std::string> lighting;  // classes lighting a light now, highlighted below
              for (int i = 0; i < 2; ++i) {
                const LightState& l = experiment::ActiveLight(i);
                if (l.known && !PolicyClass(l).empty()) lighting.insert(PolicyClass(l));
              }
              const auto mark = [](const std::string& key) {
                class_tuned_keys.insert(key);
                class_tuned_now = true;
                class_save_failed = false;
              };
              // One slider cell for "<cls>.<field>": the class's value (its own key,
              // a prefix fallback, else `unset`), shown times `scale`.
              const auto knob = [&](const std::string& cls, const char* field, std::map<std::string, float>* values,
                                    float unset, float scale, float lo, float hi, const char* format) {
                ImGui::TableNextColumn();
                const float* now = FindByClass(*values, cls);
                float shown = (now != nullptr ? *now : unset) * scale;
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::SliderFloat((std::string("##") + field).c_str(), &shown, lo, hi, format, ImGuiSliderFlags_AlwaysClamp)) {
                  (*values)[cls] = shown / scale;
                  mark(cls + "." + field);
                }
              };
              // Reset: back to "unchanged" where the class's value differs from it
              // (no key at all already is unchanged), so untouched keys are not saved.
              const auto reset = [&](const std::string& cls, const char* field, std::map<std::string, float>* values, float neutral) {
                const float* now = FindByClass(*values, cls);
                if (now != nullptr && *now != neutral) {
                  (*values)[cls] = neutral;
                  mark(cls + "." + field);
                }
              };
              if (ImGui::BeginTable("##starlight_classes", 9, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("Class", ImGuiTableColumnFlags_WidthFixed, 150.f);
                ImGui::TableSetupColumn("Hue");
                ImGui::TableSetupColumn("Centre");
                ImGui::TableSetupColumn("Compress");
                ImGui::TableSetupColumn("Saturation");
                ImGui::TableSetupColumn("Min sat");
                ImGui::TableSetupColumn("Max sat");
                ImGui::TableSetupColumn("Table colour", ImGuiTableColumnFlags_WidthFixed, 70.f);
                ImGui::TableSetupColumn("##reset", ImGuiTableColumnFlags_WidthFixed, 50.f);
                ImGui::TableHeadersRow();
                for (const std::string& cls : class_order) {
                  ImGui::PushID(cls.c_str());
                  ImGui::TableNextRow();
                  ImGui::TableNextColumn();
                  const bool lit = lighting.contains(cls);
                  const auto first = class_tuned_keys.lower_bound(cls + ".");
                  const bool changed = first != class_tuned_keys.end() && first->starts_with(cls + ".");
                  ImGui::Text("%s%s%s", cls.c_str(), changed ? " *" : "", lit ? "  (lighting you)" : "");
                  float center = 0.f;
                  ClassHueCenter(cls, &center);
                  knob(cls, "hue", &class_hue, 0.f, 1.f, -180.f, 180.f, "%+.0f deg");
                  knob(cls, "hue_center", &class_hue_center, center, 1.f, 0.f, 360.f, "%.0f deg");
                  knob(cls, "hue_compress", &class_hue_compress, 0.f, 100.f, 0.f, 100.f, "%.0f%%");
                  knob(cls, "saturation", &class_saturation, 1.f, 100.f, 0.f, 400.f, "%.0f%%");
                  // min below 1 and max above 0: see LoadTables
                  knob(cls, "min_saturation", &class_min_saturation, 0.f, 1.f, 0.f, 0.99f, "%.2f");
                  knob(cls, "max_saturation", &class_max_saturation, 1.f, 1.f, 0.05f, 1.f, "%.2f");
                  ImGui::TableNextColumn();
                  // The class table colour after these settings and the Saturation
                  // slider, display-encoded. Only "table" classes are lit with it;
                  // others take the star's own colour, turned and scaled the same way
                  // (Compress does not move it while it is the default Centre).
                  if (const Rgb* table = LookupClassColour(cls); table != nullptr) {
                    const Rgb turned = Chromaticity(RotateHue(*table, ClassHueFor(cls, *table)));
                    const Rgb tint = Saturate(turned, config.saturation * ClassSaturationFor(cls, turned));
                    const float peak = std::max({tint.r, tint.g, tint.b, 1e-6f});
                    const auto encode = [peak](float v) { return std::pow(std::clamp(v / peak, 0.f, 1.f), 1.f / 2.2f); };
                    ImGui::ColorButton("##swatch", ImVec4(encode(tint.r), encode(tint.g), encode(tint.b), 1.f),
                                       ImGuiColorEditFlags_NoTooltip, ImVec2(60.f, 0.f));
                  }
                  ImGui::TableNextColumn();
                  // Centre is left alone: it does nothing once Compress is back at 0.
                  if (ImGui::SmallButton("Reset")) {
                    reset(cls, "hue", &class_hue, 0.f);
                    reset(cls, "hue_compress", &class_hue_compress, 0.f);
                    reset(cls, "saturation", &class_saturation, 1.f);
                    reset(cls, "min_saturation", &class_min_saturation, 0.f);
                    reset(cls, "max_saturation", &class_max_saturation, 1.f);
                  }
                  ImGui::PopID();
                }
                ImGui::EndTable();
              }
              // Saved automatically once no slider is held: a drag is written when
              // it is let go, a typed value (Ctrl+click) when it is entered, a Reset
              // at once. Why (15 Nov, owner): a manual Save button lost an hour of
              // tuning when the game was closed without pressing it.
              if (class_save_failed) {
                ImGui::TextColored(ImVec4(1.f, 0.4f, 0.3f, 1.f),
                                   "Could not write renodx-starlight.ini (is it open elsewhere or read-only?). "
                                   "Changes are kept here; move any slider to try again.");
              } else if (!class_tuned_keys.empty() && !ImGui::IsAnyItemActive()) {
                for (const std::string& key : class_tuned_keys) {
                  const size_t dot = key.rfind('.');
                  const std::string cls = key.substr(0, dot), field = key.substr(dot + 1);
                  const std::map<std::string, float>& values = field == "hue"            ? class_hue
                                                               : field == "hue_center"     ? class_hue_center
                                                               : field == "hue_compress"   ? class_hue_compress
                                                               : field == "saturation"     ? class_saturation
                                                               : field == "min_saturation" ? class_min_saturation
                                                                                           : class_max_saturation;
                  std::ostringstream v;
                  // a marked key always has the class's own entry (knob and reset set it)
                  v << std::fixed << std::setprecision(field == "hue" || field == "hue_center" ? 1 : 2) << values.at(cls);
                  to_save[key] = v.str();
                }
                class_tuned_keys.clear();
              }
            }
            if (to_save.empty()) return false;
            std::vector<std::string> saving;  // the keys, put back if the write fails
            for (const auto& [key, value] : to_save) saving.push_back(key);
            // Rewrite the file line by line: a key already in it gets its new
            // value in place (its comment kept), the rest are appended, so the
            // owner's comments and layout survive. Written to a temporary file
            // first, so a failed write cannot leave half an ini.
            std::ifstream in(table_path, std::ios::binary);
            std::vector<std::string> lines;
            for (std::string line; std::getline(in, line);) lines.push_back(line);
            in.close();
            const bool crlf = !lines.empty() && lines.front().ends_with('\r');
            for (std::string& line : lines) {
              const size_t hash = line.find_first_of("#;"), eq = line.find('=');
              if (eq == std::string::npos || eq > hash) continue;
              std::string key = line.substr(0, eq);
              key.erase(0, key.find_first_not_of(" \t"));
              key.erase(key.find_last_not_of(" \t") + 1);
              const auto it = to_save.find(key);
              if (it == to_save.end()) continue;
              std::string comment = hash != std::string::npos ? "  " + line.substr(hash) : std::string(crlf ? "\r" : "");
              line = key + " = " + it->second + comment;
              to_save.erase(it);
            }
            if (!to_save.empty()) {
              // every save may append keys: the heading goes in once, the keys after it at the end
              const std::string heading = "# Set with the dev build's class tuning sliders";
              if (std::none_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.starts_with(heading); })) {
                lines.push_back(crlf ? "\r" : "");
                lines.push_back(heading + (crlf ? "\r" : ""));
              }
              for (const auto& [key, value] : to_save) lines.push_back(key + " = " + value + (crlf ? "\r" : ""));
            }
            std::filesystem::path temp = table_path;
            temp += ".tmp";
            bool written = false;
            {
              std::ofstream out(temp, std::ios::binary | std::ios::trunc);
              for (const std::string& line : lines) out << line << '\n';
              written = static_cast<bool>(out);
            }
            std::error_code ec;
            if (written) std::filesystem::rename(temp, table_path, ec);
            if (written && !ec) {
              reshade::log::message(reshade::log::level::info, "starlight: class tuning saved to renodx-starlight.ini");
            } else {
              reshade::log::message(reshade::log::level::warning, "starlight: could not save class tuning to renodx-starlight.ini");
              StateLock lock;
              class_tuned_keys.insert(saving.begin(), saving.end());
              class_save_failed = true;
            }
            return false;
          },
      },
#endif
      new Setting{
          .value_type = SettingValueType::CUSTOM,
          .section = "Starlight",
          .on_draw = [] {
            StateLock lock;
            ImGui::Text("GlobalViewData uploads %u (rejected %u, size %llu)   star draws %u (unbound %u)",
                        stat_gvd_uploads, stat_gvd_rejected, static_cast<unsigned long long>(stat_gvd_size_seen),
                        stat_star_draws, stat_star_unbound);
            for (int i = 0; i < 2; ++i) {
              const auto& l = lights[i];
              if (!l.active) {
                ImGui::Text("Light %d: off", i + 1);
                continue;
              }
              ImGui::Text("Light %d: game %.3f %.3f %.3f   unattenuated %.3f %.3f %.3f", i + 1, l.game_colour.r,
                          l.game_colour.g, l.game_colour.b, l.base_colour.r, l.base_colour.g, l.base_colour.b);
              if (l.known) {
                ImGui::Text("   star via %s  %.3f %.3f %.3f  cos %.5f%s  %u frames ago",
                            FxName(l.source), l.star_colour.r, l.star_colour.g, l.star_colour.b, l.match_cos,
                            "", l.frames_since_match);
                ImGui::Text("   %s  class: %s", l.signature.c_str(), l.cls.empty() ? "unlearned" : l.cls.c_str());
                if (l.measured_valid) {
                  const float s = l.measured_acc.r + l.measured_acc.g + l.measured_acc.b;
                  StarSource src;
                  Rgb chosen;
                  const Rgb* used = StarColourFor(l, chosen, &src);
                  ImGui::Text("   seen on screen: chroma %.3f %.3f %.3f  sat %.2f hue %.0f  (%u samples, %u of last %u used)",
                              l.measured_acc.r / s, l.measured_acc.g / s, l.measured_acc.b / s,
                              Saturation(l.measured_acc), Hue(l.measured_acc), l.measured_samples, l.measured_used, l.ring_count);
                  if (l.rolling) ImGui::TextUnformatted("   tint rolling over");
                  const float su = used != nullptr ? used->r + used->g + used->b : 1.f;
                  ImGui::Text("   policy for class %s (saturation x%.2f): %s%s%.3f %.3f %.3f",
                              PolicyClass(l).empty() ? "(unlearned)" : PolicyClass(l).c_str(),
                              l.applied_valid ? l.applied_sat : ClassSaturationFor(PolicyClass(l), used != nullptr ? *used : l.game_colour),
                              src == StarSource::Measured ? "measured" : src == StarSource::Table ? "class table"
                              : src == StarSource::Vanilla ? "vanilla" : "constant",
                              used != nullptr ? ", using chroma " : " (light left as the game made it) ",
                              used != nullptr ? used->r / su : 0.f, used != nullptr ? used->g / su : 0.f,
                              used != nullptr ? used->b / su : 0.f);
                } else {
                  ImGui::TextUnformatted("   seen on screen: not measured yet (using the star's constant)");
                }
              } else if (l.holding) {
                ImGui::TextUnformatted(l.fading ? "   star lost: its tint fades to the light's own colour"
                                                : "   star lost for a moment: keeping its tint");
              } else {
                ImGui::TextUnformatted("   star not identified yet (look towards it)");
              }
            }
            // manual labelling of light 1's star
            std::vector<const char*> names;
            for (auto& [k, v] : colour_table) names.push_back(k.c_str());
            if (!names.empty() && lights[0].known && !lights[0].signature.empty()) {
              label_choice = std::clamp(label_choice, 0, static_cast<int>(names.size()) - 1);
              ImGui::SetNextItemWidth(120);
              ImGui::Combo("##starlight_class", &label_choice, names.data(), static_cast<int>(names.size()));
              ImGui::SameLine();
              if (ImGui::Button("Label light 1's star")) {
                learned[lights[0].signature] = names[label_choice];
                lights[0].cls = names[label_choice];
                SaveSignatures();
              }
            }
            ImGui::Text("Light colour copies: %zu buffer kinds, %u patched%s",
                        hot_kinds.size(), stat_list_patched, scan_frames_left > 0 ? "  [scanning]" : "");
            ImGui::Text("GlobalViewData per frame: %u uploads, colour variants %u / %u",
                        stat_gvd_per_frame, stat_variants[0], stat_variants[1]);
            ImGui::Text("Learned signatures: %zu   star readbacks: %u (%u side-pass probes skipped)", learned.size(),
                        stat_readbacks, stat_probes_skipped);
            if (experiment::Selected()) experiment::DrawOverlay();
            return false;
          },
      },
  };
}

inline void Use(DWORD fdw_reason) {
  switch (fdw_reason) {
    case DLL_PROCESS_ATTACH: {
      wchar_t exe[MAX_PATH];
      GetModuleFileNameW(nullptr, exe, MAX_PATH);
      const auto dir = std::filesystem::path(exe).parent_path();
      table_path = dir / "renodx-starlight.ini";
      signatures_path = dir / "renodx-starlight-signatures.ini";
      LoadTables();
      reshade::register_event<reshade::addon_event::init_resource>(OnInitResource);
      reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::register_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::register_event<reshade::addon_event::update_buffer_region>(OnUpdateBufferRegion);
      reshade::register_event<reshade::addon_event::push_descriptors>(OnPushDescriptors);
      reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRenderTargets);
      reshade::register_event<reshade::addon_event::present>(OnPresent);
      reshade::register_event<reshade::addon_event::copy_buffer_region>(OnCopyBufferRegion);
      reshade::register_event<reshade::addon_event::copy_resource>(OnCopyResource);
      journal_run = true;
      journal_thread = std::thread(JournalLoop);
      experiment::Start(dir);  // dev build: idles until the test mode is selected; public build: does nothing
      break;
    }
    case DLL_PROCESS_DETACH:
      reshade::unregister_event<reshade::addon_event::init_resource>(OnInitResource);
      reshade::unregister_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::unregister_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::unregister_event<reshade::addon_event::update_buffer_region>(OnUpdateBufferRegion);
      reshade::unregister_event<reshade::addon_event::push_descriptors>(OnPushDescriptors);
      reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRenderTargets);
      reshade::unregister_event<reshade::addon_event::present>(OnPresent);
      reshade::unregister_event<reshade::addon_event::copy_buffer_region>(OnCopyBufferRegion);
      reshade::unregister_event<reshade::addon_event::copy_resource>(OnCopyResource);
      journal_run = false;
      if (journal_thread.joinable()) journal_thread.detach();  // never block in DllMain
      experiment::Stop();
      break;
  }
}

}  // namespace elitedangerous::starlight
