// Choosing, loading and updating the game core library (qrazy_core.dll / libqrazy_core.so).
// Candidates are the cache folder (copies the site served) and the bundled folder (installed with the client). A file's name carries its own metadata: qrazy_core-<build>-<sha256>.<ext>.
// Downloaded candidates are staged only after verification against the HTTPS manifest.
#pragma once
#include "nc_coretable.h"
#include "qrazy_core_api.h"
#include "render_core.h"
#include "text_api.h"
#include <string>
#include <string_view>
#include <vector>

namespace nc {
struct CoreNet {
  decltype(&qc_ses_net_in) in = nullptr;
  decltype(&qc_ses_net_out) out = nullptr;
  decltype(&qc_ses_net_state) state = nullptr;
  decltype(&qc_ses_net_fact) fact = nullptr;
  decltype(&qc_ses_net_effect) effect = nullptr;
  explicit operator bool() const { return in && out && state && fact && effect; }
};
const CoreNet& coreNet();
double followSoundTime(int slot, double receivedAt);
struct RaceFlag { double origin[3]; int32_t kind, taken, expected, reserved; };
int raceFlags(RaceFlag* out, int capacity);
using BatchSpriteReader = const float* (*)(int);
using ReliefV1 = decltype(&rc_relief_live_v1);
ReliefV1 reliefReader();
BatchSpriteReader batchSpriteReader();
bool renderPhysicsSupported();
void setRenderPhysicsMode(bool vql);
bool renderPhysicsInstant();   // the core builds both modes into one world and only switches what it shows
void setRenderPhysicsVisible(bool vql);   // after the world is prepared; nothing with a core without that   // before the world is batched; nothing with a core that lacks the optional export

struct CoreCandidate { std::string path, name, sha; long long build = 0; };

// Every well-named file in `dirs`, best (highest build) first. Does not check hashes.
std::vector<CoreCandidate> listCores(const std::vector<std::string>& dirs);

// Tries installed and staged builds in descending order, validating the digest and interface.
// On success `used` names what is loaded. On failure `why` says what to tell the player.
bool loadCore(const std::vector<std::string>& dirs, const std::string& devPath, int interfaceVersion, std::string& used, std::string& why);
void* coreModule();   // the loaded library (windows: HMODULE), for the delay-load hook
// A second instance of the loaded core, used only as the view weapon's clip player (rc_clips_*: one player per instance). Null when it cannot be opened. First use loads it.
struct ClipCore {
  decltype(&rc_reset) reset; decltype(&rc_alloc) alloc; decltype(&rc_clips_load) load; decltype(&rc_clips_reset) restart;
  decltype(&rc_clips_fired) fired; decltype(&rc_clips_emptied) emptied; decltype(&rc_clips_update) update; decltype(&rc_clips_out) out;
};
const ClipCore* clipCore();
// Optional interface-14 replay exports. The live core is probed without loading a copy.
struct ReplayCore {
  decltype(&qc_rp_log) log = nullptr;
  decltype(&qc_rp_begin) begin = nullptr;
  decltype(&qc_rp_begin_track) beginTrack = nullptr;
  decltype(&qc_rp_reproduces) reproduces = nullptr;
  decltype(&qc_rp_step) step = nullptr;
  decltype(&qc_rp_info) info = nullptr;
  decltype(&qc_rp_apply) apply = nullptr;
  decltype(&qc_rp_apply_cues) apply_cues = nullptr;
  decltype(&qc_rp_preload) preload = nullptr;
  decltype(&qc_rp_preload_cues) preload_cues = nullptr;
  decltype(&qc_rp_fx_commands) fx_commands = nullptr;
  decltype(&qc_rp_shots) shots = nullptr;
  decltype(&qc_rp_end) end = nullptr;
  decltype(&text_hud_replay_bar) bar = nullptr;
  decltype(&text_hud_replay_hit) hit = nullptr;
  decltype(&text_hud_replay_strip) strip = nullptr;
};
bool coreHasReplay();
bool coreHasReplayTracks();
bool bindReplayCore(void* module, ReplayCore& out);
struct ReplaySetup {
  decltype(&qc_ses_settings) settings = nullptr;
  decltype(&qc_sim_set_voice) voice = nullptr;
  decltype(&qc_sim_set_sound_options) soundOptions = nullptr;
  decltype(&qc_sim_set_start_weapons) startWeapons = nullptr;
  decltype(&qc_sim_set_mode) mode = nullptr;
  decltype(&qc_sim_set_weapon_physics) weaponPhysics = nullptr;
  decltype(&qc_sim_load_runway) runway = nullptr;
  decltype(&qc_sim_load_map) map = nullptr;
};

// Owns a private copy of the loaded core. Open only when playback is requested.
class ReplayCoreInstance {
public:
  ReplayCoreInstance() = default;
  ~ReplayCoreInstance();
  ReplayCoreInstance(const ReplayCoreInstance&) = delete;
  ReplayCoreInstance& operator=(const ReplayCoreInstance&) = delete;
  bool open();
  void close();
  void* module() const { return module_; }
  const ReplayCore& api() const { return api_; }
  const ReplaySetup& setup() const { return setup_; }
  const CoreDispatch& dispatch() const { return dispatch_; }

private:
  void* module_ = nullptr;
  ReplayCore api_;
  ReplaySetup setup_;
  CoreDispatch dispatch_;
#if defined(_WIN32)
  std::wstring copy_;
#endif
};
bool coreHasMatchHud();
const double* viewGunLook(double drawGun);   // rc_viewgun_look: 8 doubles, or nullptr with a core without the optional export (no override)
void chatLineSpacing(uint32_t percent);   // nothing with a core without the optional export
int matchOp(QcMatchOp op, double a = 0, double b = 0, double c = 0, std::string_view text = {});
int matchHud(QcHudFrame& out);
int matchHudKeys(int followed);  // -1 if the optional core export is unavailable.

// Background retrieval of a newer core from the selected channel.
void startCoreUpdate(const std::string& cacheDir, const std::vector<std::string>& installed, bool staging, int interfaceVersion);
struct CoreUpdateStatus { long long listed = 0; size_t size = 0; bool downloading = false, done = false; };
CoreUpdateStatus coreUpdateStatus();   // of the update started this launch
long long loadedCoreBuild();           // 0: nothing loaded, or an unnumbered (dev) core
void waitCoreUpdate();   // joins the background thread (tests, shutdown)

}  // namespace nc
