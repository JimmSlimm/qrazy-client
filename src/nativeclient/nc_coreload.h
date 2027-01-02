// Choosing, loading and updating the game core library (qrazy_core.dll / libqrazy_core.so).
// Candidates are the cache folder (copies the site served) and the bundled folder (installed with the client). A file's name carries its own metadata: qrazy_core-<build>-<sha256>.<ext>.
// Downloaded candidates are staged only after verification against the HTTPS manifest.
#pragma once
#include "nc_coretable.h"
#include "qrazy_core_api.h"
#include "core_records.h"
#include "render_core.h"
#include "text_api.h"
#include <string>
#include <string_view>
#include <vector>

namespace nc {
struct CoreCandidate { std::string path, name, sha; long long build = 0; };

// Every well-named file in `dirs`, best (highest build) first. Does not check hashes.
std::vector<CoreCandidate> listCores(const std::vector<std::string>& dirs);

// Tries installed and staged builds in descending order, validating the digest and interface.
// On success `used` names what is loaded. On failure `why` says what to tell the player.
bool loadCore(const std::vector<std::string>& dirs, const std::string& devPath, int interfaceVersion, std::string& used, std::string& why);
void* coreModule();   // the loaded library (windows: HMODULE), for the delay-load hook
// The replay exports, called on a private copy of the core (ReplayCoreInstance).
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
  decltype(&text_hud_replay_pointer) pointer = nullptr;   // never called: a core without it does not answer the pointer in a replay (CR_POINTER), so this client does not load it
  decltype(&text_hud_replay_strip) strip = nullptr;
};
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
bool coreFrameExchange(const uint8_t* records, uint32_t len, uint8_t* out, uint32_t cap, uint32_t& outLen);   // core_frame of the core this thread uses now (the live one, or the open replay's copy); false = no answer
// The same on the live core whichever core the renderer uses (a replay has its own): the hub and the match go on behind it. False = no answer. Only from the thread that owns the live core.
bool coreLiveExchange(const uint8_t* records, uint32_t len, uint8_t* out, uint32_t cap, uint32_t& outLen);
bool pageCoreExchange(const uint8_t* records, uint32_t len, uint8_t* out, uint32_t cap, uint32_t& outLen);   // on the host thread's own instance of the core; false = none, another thread, or no answer
bool pagePlan(std::string_view message, CrPageAnswer& plan);   // what a message of the page asks for (core_records.h, CR_PAGE_*); its rows stay valid until the next call. False as above
int matchOp(QcMatchOp op, double a = 0, double b = 0, double c = 0, std::string_view text = {});

// Background retrieval of a newer core from the selected channel.
void startCoreUpdate(const std::string& cacheDir, const std::vector<std::string>& installed, bool staging, int interfaceVersion);
struct CoreUpdateStatus { long long listed = 0; size_t size = 0; bool downloading = false, done = false; };
CoreUpdateStatus coreUpdateStatus();   // of the update started this launch
long long loadedCoreBuild();           // 0: nothing loaded, or an unnumbered (dev) core
void waitCoreUpdate();   // joins the background thread (tests, shutdown)

}  // namespace nc
