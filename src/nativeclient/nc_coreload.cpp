#include "nc_coreload.h"
#include "nc_http.h"
#include "nc_json.h"
#include "nc_sha256.h"
#include "nc_vk.h"
#include "nc_platform.h"
#include "nc_coretable.h"
#include "nc_coreupdate.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <thread>
#include <type_traits>

#if defined(NC_WINDOWS)
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace nc {
namespace fs = std::filesystem;

static void* g_module = nullptr;
static std::string g_used;
static CoreNet g_net;
const CoreNet& coreNet() { return g_net; }
static double (*g_followEventTime)(int, double) = nullptr;
double followSoundTime(int slot, double receivedAt) {
  return g_followEventTime ? g_followEventTime(slot, receivedAt) : receivedAt;
}
static decltype(&qc_ses_match) g_match = nullptr;
static decltype(&qc_ses_hud) g_hud = nullptr;
static decltype(&qc_ses_hud_keys) g_hudKeys = nullptr;
static int (*g_raceFlags)(RaceFlag*, int) = nullptr;
static void (*g_chatSpacing)(uint32_t) = nullptr;
void chatLineSpacing(uint32_t percent) { if (g_chatSpacing) g_chatSpacing(percent); }
int raceFlags(RaceFlag* out, int capacity) { return g_raceFlags ? g_raceFlags(out, capacity) : 0; }
static decltype(&rc_set_physics_mode) g_physicsMode = nullptr;
static decltype(&rc_set_physics_visible) g_physicsVisible = nullptr;
static ReliefV1 g_relief = nullptr;
static BatchSpriteReader g_batchSprite = nullptr;
static const double* (*g_viewGunLook)(double) = nullptr;
static long long g_build = 0;
static constexpr size_t kMaxCoreBytes = 64 * 1024 * 1024;
#if defined(NC_WINDOWS)
static constexpr const char* kCoreExtension = ".dll";
#else
static constexpr const char* kCoreExtension = ".so";
#endif
void* coreModule() { return g_module; }
template <typename Function>
static bool bindSymbol(void* module, Function& function, const char* name) {
#if defined(NC_WINDOWS)
  function = reinterpret_cast<Function>(GetProcAddress(static_cast<HMODULE>(module), name));
#else
  function = reinterpret_cast<Function>(dlsym(module, name));
#endif
  return function != nullptr;
}

template <typename Function>
static Function selectedRenderSymbol(Function live, const char* name) {
  void* module = currentCoreDispatch().module;
  if (!module || module == g_module) return live;
  Function result = nullptr;
  bindSymbol(module, result, name);
  return result;
}

ReliefV1 reliefReader() {
  return selectedRenderSymbol(g_relief, "rc_relief_live_v1");
}
BatchSpriteReader batchSpriteReader() {
  return selectedRenderSymbol(g_batchSprite, "rc_batch_sprite");
}
const double* viewGunLook(double drawGun) {
  const auto look = selectedRenderSymbol(g_viewGunLook, "rc_viewgun_look");
  return look ? look(drawGun) : nullptr;
}
bool renderPhysicsSupported() {
  return selectedRenderSymbol(g_physicsMode, "rc_set_physics_mode") != nullptr;
}
bool renderPhysicsInstant() {
  return renderPhysicsSupported() && selectedRenderSymbol(g_physicsVisible, "rc_set_physics_visible");
}
void setRenderPhysicsMode(bool vql) {
  if (auto set = selectedRenderSymbol(g_physicsMode, "rc_set_physics_mode"))
    set(renderPhysicsInstant() ? 3 : vql ? 2 : 1);
}
void setRenderPhysicsVisible(bool vql) {
  if (auto set = selectedRenderSymbol(g_physicsVisible, "rc_set_physics_visible"))
    if (renderPhysicsSupported()) set(vql ? 2 : 1);
}

bool bindReplayCore(void* module, ReplayCore& out) {
  if (!module) return false;
  ReplayCore candidate;
  if (!(bindSymbol(module, candidate.log, "qc_rp_log") &&
        bindSymbol(module, candidate.begin, "qc_rp_begin") &&
        bindSymbol(module, candidate.step, "qc_rp_step") &&
        bindSymbol(module, candidate.info, "qc_rp_info") &&
        bindSymbol(module, candidate.apply, "qc_rp_apply") &&
        bindSymbol(module, candidate.apply_cues, "qc_rp_apply_cues") &&
        bindSymbol(module, candidate.preload, "qc_rp_preload") &&
        bindSymbol(module, candidate.preload_cues, "qc_rp_preload_cues") &&
        bindSymbol(module, candidate.fx_commands, "qc_rp_fx_commands") &&
        bindSymbol(module, candidate.shots, "qc_rp_shots") &&
        bindSymbol(module, candidate.end, "qc_rp_end") &&
        bindSymbol(module, candidate.bar, "text_hud_replay_bar") &&
        bindSymbol(module, candidate.hit, "text_hud_replay_hit") &&
        bindSymbol(module, candidate.strip, "text_hud_replay_strip"))) return false;
  bindSymbol(module, candidate.beginTrack, "qc_rp_begin_track");
  bindSymbol(module, candidate.reproduces, "qc_rp_reproduces");
  out = candidate;
  return true;
}

bool coreHasReplay() {
  ReplayCore probe;
  return bindReplayCore(coreModule(), probe);
}

bool coreHasReplayTracks() {
  ReplayCore probe;
  return bindReplayCore(coreModule(), probe) && probe.beginTrack;
}

ReplayCoreInstance::~ReplayCoreInstance() { close(); }

bool ReplayCoreInstance::open() {
  if (module_) return true;
  if (!coreHasReplay()) return false;
  std::error_code ec;
  const fs::path directory = fs::temp_directory_path(ec);
  if (ec) return false;
#if defined(NC_WINDOWS)
  wchar_t path[MAX_PATH];
  if (!GetTempFileNameW(directory.c_str(), L"qrp", 0, path)) return false;
  copy_ = path;
  if (fs::copy_file(fs::path(g_used), fs::path(copy_), fs::copy_options::overwrite_existing, ec))
    module_ = LoadLibraryExW(copy_.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#else
  std::string path = (directory / "qrazy-replay-XXXXXX").string();
  const int file = mkstemp(path.data());
  if (file < 0) return false;
  ::close(file);
  if (fs::copy_file(g_used, path, fs::copy_options::overwrite_existing, ec))
    module_ = dlmopen(LM_ID_NEWLM, path.c_str(), RTLD_NOW | RTLD_LOCAL);
  unlink(path.c_str());
#endif
  std::string missing;
  if (bindReplayCore(module_, api_) && loadCoreDispatch(module_, missing, dispatch_) &&
      bindSymbol(module_, setup_.settings, "qc_ses_settings") &&
      bindSymbol(module_, setup_.voice, "qc_sim_set_voice") &&
      bindSymbol(module_, setup_.soundOptions, "qc_sim_set_sound_options") &&
      bindSymbol(module_, setup_.startWeapons, "qc_sim_set_start_weapons") &&
      bindSymbol(module_, setup_.mode, "qc_sim_set_mode") &&
      bindSymbol(module_, setup_.weaponPhysics, "qc_sim_set_weapon_physics") &&
      bindSymbol(module_, setup_.runway, "qc_sim_load_runway") &&
      bindSymbol(module_, setup_.map, "qc_sim_load_map")) return true;
  close();
  return false;
}

void ReplayCoreInstance::close() {
  if (module_) {
#if defined(NC_WINDOWS)
    FreeLibrary(static_cast<HMODULE>(module_));
#else
    dlclose(module_);
#endif
  }
  module_ = nullptr;
  api_ = {};
  setup_ = {};
  dispatch_ = {};
#if defined(NC_WINDOWS)
  if (!copy_.empty()) {
    DeleteFileW(copy_.c_str());
    copy_.clear();
  }
#endif
}

bool coreHasMatchHud() { return g_match && g_hud; }
int matchOp(QcMatchOp op, double a, double b, double c, std::string_view text) {
  const double in[4] = {a, b, c, 0};
  return coreHasMatchHud() && text.size() <= 255 ? g_match(op, in, text.data(), int(text.size())) : -1;
}
int matchHud(QcHudFrame& out) { return coreHasMatchHud() ? g_hud(&out) : -1; }
int matchHudKeys(int followed) { return g_hudKeys ? g_hudKeys(followed) : -1; }

// Windows loads a module once per file, so the second instance is a copy under another name; Linux gives it a link namespace of its own.
static void* openClipModule(bool replay) {
#if defined(NC_WINDOWS)
  HMODULE core = g_module ? (HMODULE)g_module : GetModuleHandleW(L"qrazy_core.dll"); if (!core) return nullptr;
  wchar_t source[32768]; const DWORD n = GetModuleFileNameW(core, source, 32768); if (!n || n >= 32768) return nullptr;
  std::error_code ec; const fs::path dir = fs::temp_directory_path(ec); if (ec) return nullptr;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))   // copies of earlier runs (one still in use stays)
    if (it->path().filename().wstring().rfind(L"qrazy-clips-", 0) == 0) { std::error_code e2; fs::remove(it->path(), e2); }
  const fs::path copy = dir / (L"qrazy-clips-" + std::to_wstring(GetCurrentProcessId()) + (replay ? L"-replay.dll" : L".dll"));
  ec.clear(); if (!fs::copy_file(source, copy, fs::copy_options::overwrite_existing, ec)) return nullptr;
  return LoadLibraryExW(copy.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#else
  (void)replay;
  Dl_info info; void* symbol = g_module ? dlsym(g_module, "rc_clips_load") : nullptr; if (!symbol || !dladdr(symbol, &info) || !info.dli_fname) return nullptr;
  return dlmopen(LM_ID_NEWLM, info.dli_fname, RTLD_NOW | RTLD_LOCAL);
#endif
}
template <bool Replay>
static const ClipCore* clipPlayer() {
  static ClipCore core; static const bool ready = [] {
    void* m = openClipModule(Replay);
    const auto bind = [m](auto& out, const char* name) {
#if defined(NC_WINDOWS)
      out = m ? reinterpret_cast<std::remove_reference_t<decltype(out)>>(GetProcAddress((HMODULE)m, name)) : nullptr;
#else
      out = m ? reinterpret_cast<std::remove_reference_t<decltype(out)>>(dlsym(m, name)) : nullptr;
#endif
      return out != nullptr;
    };
    const bool ok = bind(core.reset, "rc_reset") && bind(core.alloc, "rc_alloc") && bind(core.load, "rc_clips_load") && bind(core.restart, "rc_clips_reset") && bind(core.fired, "rc_clips_fired") &&
                    bind(core.emptied, "rc_clips_emptied") && bind(core.update, "rc_clips_update") && bind(core.out, "rc_clips_out");
    if (!ok) logf("weapon animations unavailable: no second core instance");
    return ok;
  }();
  return ready ? &core : nullptr;
}

const ClipCore* clipCore() {
  const auto module = currentCoreDispatch().module;
  return module && module != g_module ? clipPlayer<true>() : clipPlayer<false>();
}

// qrazy_core-<digits>-<64 lowercase hex>.<dll|so>
static bool parseName(const std::string& n, CoreCandidate& c) {
  const std::string pre = "qrazy_core-"; if (n.compare(0, pre.size(), pre) != 0) return false;
  size_t i = pre.size(), d = i; while (i < n.size() && n[i] >= '0' && n[i] <= '9') ++i; if (i == d || i - d > 15 || i >= n.size() || n[i] != '-') return false;
  const long long build = atoll(n.substr(d, i - d).c_str()); ++i; if (n.size() < i + 64) return false;
  const std::string sha = n.substr(i, 64); for (char ch : sha) if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
  const std::string ext = n.substr(i + 64); if (build <= 0 || ext != kCoreExtension) return false;
  c.name = n; c.build = build; c.sha = sha; return true;
}

std::vector<CoreCandidate> listCores(const std::vector<std::string>& dirs) {
  std::vector<CoreCandidate> out;
  for (const std::string& d : dirs) {
    if (d.empty()) continue;
    std::error_code ec; for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
      std::error_code e2; if (!fs::is_regular_file(it->symlink_status(e2))) continue; CoreCandidate c; if (!parseName(it->path().filename().string(), c)) continue; c.path = it->path().string(); out.push_back(c);
    }
  }
  std::stable_sort(out.begin(), out.end(), [](const CoreCandidate& a, const CoreCandidate& b) { return a.build > b.build; });
  return out;
}

// load `path`, check its interface version; null and a reason on failure
static void* openCore(const std::string& path, int want, std::string& why, bool bind = true) {
#if defined(NC_WINDOWS)
  HMODULE m = LoadLibraryExA(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS); if (!m) { why = "could not be loaded"; return nullptr; }
  typedef int (*Ver)(); Ver v = (Ver)GetProcAddress(m, "qc_interface_version");
  if (!v) { FreeLibrary(m); why = "is not a game core"; return nullptr; }
  if (v() != want) { FreeLibrary(m); why = "speaks another interface version"; return nullptr; }
  std::string missing; if (!bindCoreTable(m, missing, bind)) { FreeLibrary(m); why = "lacks the function " + missing; return nullptr; }
  return m;
#else
  void* m = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL); if (!m) { why = "could not be loaded"; return nullptr; }
  typedef int (*Ver)(); Ver v = (Ver)dlsym(m, "qc_interface_version");
  if (!v || v() != want) { dlclose(m); why = "speaks another interface version"; return nullptr; }
  std::string missing; if (!bindCoreTable(m, missing, bind)) { dlclose(m); why = "lacks the function " + missing; return nullptr; }
  return m;
#endif
}

bool loadCore(const std::vector<std::string>& dirs, const std::string& devPath, int interfaceVersion, std::string& used, std::string& why) {
  why.clear(); std::string last;
  if (g_module) { used = g_used; return true; }
  const auto accept = [&](void* module, const std::string& name, const std::string& sha, long long build) {
    g_module = module; g_used = used = name; g_build = build;
#if defined(NC_WINDOWS)
    const auto symbol = [module](const char* key) { return GetProcAddress((HMODULE)module, key); };
#else
    const auto symbol = [module](const char* key) { return dlsym(module, key); };
#endif
    g_match = reinterpret_cast<decltype(g_match)>(symbol("qc_ses_match"));
    g_hud = reinterpret_cast<decltype(g_hud)>(symbol("qc_ses_hud"));
    g_hudKeys = reinterpret_cast<decltype(g_hudKeys)>(symbol("qc_ses_hud_keys"));
    g_raceFlags = reinterpret_cast<decltype(g_raceFlags)>(symbol("qc_ses_race_flags"));
    g_chatSpacing = reinterpret_cast<decltype(g_chatSpacing)>(symbol("text_chat_line_spacing"));
    g_physicsMode = reinterpret_cast<decltype(g_physicsMode)>(symbol("rc_set_physics_mode"));
    g_physicsVisible = reinterpret_cast<decltype(g_physicsVisible)>(symbol("rc_set_physics_visible"));
    g_relief = reinterpret_cast<ReliefV1>(symbol("rc_relief_live_v1"));
    g_batchSprite = reinterpret_cast<BatchSpriteReader>(symbol("rc_batch_sprite"));
    g_viewGunLook = reinterpret_cast<decltype(g_viewGunLook)>(symbol("rc_viewgun_look"));
    bindSymbol(module, g_followEventTime, "qc_peer_follow_event_time");
    CoreNet net;
    net.in = reinterpret_cast<decltype(net.in)>(symbol("qc_ses_net_in"));
    net.out = reinterpret_cast<decltype(net.out)>(symbol("qc_ses_net_out"));
    net.state = reinterpret_cast<decltype(net.state)>(symbol("qc_ses_net_state"));
    net.fact = reinterpret_cast<decltype(net.fact)>(symbol("qc_ses_net_fact"));
    net.effect = reinterpret_cast<decltype(net.effect)>(symbol("qc_ses_net_effect"));
    if (net) g_net = net;
    logf("game core: %s, build %lld, interface %d, SHA-256 %s, match HUD %s, native multiplayer %s",
         name.c_str(), build, interfaceVersion, sha.c_str(), coreHasMatchHud() ? "available" : "legacy", coreNet() ? "available" : "legacy");
    return true;
  };
  for (const CoreCandidate& c : listCores(dirs)) {
    std::error_code ec;
    if (fs::file_size(c.path, ec) > kMaxCoreBytes || ec || sha256File(c.path) != c.sha) { logf("core %s skipped: SHA-256 mismatch", c.name.c_str()); last = "The game core file is damaged."; continue; }
    const auto path = fs::absolute(c.path).string();
    std::string w; void* m = openCore(path, interfaceVersion, w); if (!m) { logf("core %s skipped: %s", c.name.c_str(), w.c_str()); last = "The game core " + w + "."; continue; }
    return accept(m, path, c.sha, c.build);
  }
  std::error_code ec;
  if (!devPath.empty() && fs::is_regular_file(devPath, ec)) {
    const auto path = fs::absolute(devPath).string();
    std::string reason;
    if (void* module = openCore(path, interfaceVersion, reason))
      return accept(module, path, sha256File(path), 0);
    last = "The game core " + reason + ".";
  }
  why = (last.empty() ? "No compatible game core was found." : last) + std::string(" Reinstall Qrazy or check your connection and start again.");
  return false;
}

static std::thread g_updater;
static std::atomic<long long> g_listed{0};
static std::atomic<size_t> g_listedSize{0};
static std::atomic<bool> g_downloading{false}, g_updateDone{false};

static void runUpdate(std::string cacheDir, std::vector<std::string> installed, bool staging, int iface) {
  struct Done { ~Done() { g_updateDone = true; } } done;
  try {
    const std::string directory = staging ? "/native/staging/" : "/native/";
    const std::string manifest = directory + "core-manifest-" + std::to_string(iface) + ".json";
    std::vector<uint8_t> body;
    std::string error;
    if (!httpGet(manifest, staging, body, 1 << 20, error, 4000)) {
      logf("core update: manifest not read (%s)", error.c_str());
      return;
    }
#if defined(NC_WINDOWS)
    constexpr const char* platform = "win32-x64";
#else
    constexpr const char* platform = "linux-x64";
#endif
    CoreRelease release;
    const char* why = "";
    if (!parseCoreManifest(std::string(body.begin(), body.end()), iface, platform, kCoreExtension, kMaxCoreBytes, release, why)) {
      logf("core update: %s", why);
      return;
    }
    g_listedSize = release.size;
    g_listed = release.build;
    for (const CoreCandidate& c : listCores(installed)) {
      std::error_code ec;
      if (coreCovers(c.build, c.sha, release) && fs::file_size(c.path, ec) <= kMaxCoreBytes && !ec && sha256File(c.path) == c.sha) return;
    }
    const std::string file = "qrazy_core-" + std::to_string(release.build) + "-" + release.sha + kCoreExtension;
    g_downloading = true;
    if (!httpGet(directory + release.siteFile, staging, body, release.size, error, 20000, true)) {
      logf("core update: download failed (%s)", error.c_str());
      return;
    }
    if (body.size() != release.size || sha256Hex(body.data(), body.size()) != release.sha) {
      logf("core update: download rejected (size or hash)");
      return;
    }

    const auto cache = fs::absolute(cacheDir);
    fs::create_directories(cache);
    if (fs::is_symlink(fs::symlink_status(cache))) return;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto incoming = cache / (".incoming-" + std::to_string(stamp));
    if (!fs::create_directory(incoming)) return;
    const auto part = incoming / file;
    struct Cleanup {
      fs::path part, directory;
      ~Cleanup() {
        std::error_code ec;
        fs::remove(part, ec);
        fs::remove(directory, ec);
      }
    } cleanup{part, incoming};

    FILE* output = fopen(part.string().c_str(), "wb");
    if (!output) return;
    const bool written = fwrite(body.data(), 1, body.size(), output) == body.size();
    if (fclose(output) != 0 || !written) return;

    // Validate without touching the Linux dispatch table: the cached core may be loading if the launch stopped waiting.
    void* module = openCore(part.string(), iface, error, false);
    if (!module) {
      logf("core update: download rejected (%s)", error.c_str());
      return;
    }
#if defined(NC_WINDOWS)
    FreeLibrary(static_cast<HMODULE>(module));
#else
    dlclose(module);
#endif
    std::error_code ec;
    fs::rename(part, cache / file, ec);
    if (ec) {
      logf("core update: could not store %s (%s)", file.c_str(), ec.message().c_str());
      return;
    }
    logf("core update: %s stored", file.c_str());
  } catch (const std::exception& error) {
    logf("core update: failed (%s)", error.what());
  }
}

void startCoreUpdate(const std::string& cacheDir, const std::vector<std::string>& installed, bool staging, int interfaceVersion) {
  if (g_updater.joinable() || cacheDir.empty() || interfaceVersion != QC_INTERFACE_VERSION) return;
  try {
    g_updater = std::thread(runUpdate, cacheDir, installed, staging, interfaceVersion);
  } catch (const std::exception& error) {
    g_updateDone = true;
    logf("core update: could not start (%s)", error.what());
  }
}
CoreUpdateStatus coreUpdateStatus() { return {g_listed, g_listedSize, g_downloading, g_updateDone || !g_updater.joinable()}; }
long long loadedCoreBuild() { return g_module ? g_build : 0; }
void waitCoreUpdate() { if (g_updater.joinable()) g_updater.join(); }

}  // namespace nc
