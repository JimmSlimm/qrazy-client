#include "nc_coreload.h"
#include "nc_http.h"
#include "nc_json.h"
#include "nc_sha256.h"
#include "nc_vk.h"
#include "nc_platform.h"
#include "nc_coretable.h"
#include "nc_coreupdate.h"
#include "core_records.h"
#include "nc_gpuexec.h"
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
static decltype(&core_frame) g_coreFrame = nullptr;
bool coreFrameExchange(const uint8_t* records, uint32_t len, uint8_t* out, uint32_t cap, uint32_t& outLen) {
  outLen = 0;
  const CoreDispatch& core = currentCoreDispatch();
  const auto frame = !core.module || core.module == g_module ? g_coreFrame : core.frame;
  if (!frame) return false;
  const uint32_t n = frame(records, len, out, cap);
  outLen = n < cap ? n : cap;
  return true;
}
bool coreLiveExchange(const uint8_t* records, uint32_t len, uint8_t* out, uint32_t cap, uint32_t& outLen) {
  const uint32_t n = g_coreFrame ? g_coreFrame(records, len, out, cap) : 0;
  outLen = n < cap ? n : cap;
  return outLen != 0;
}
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

static bool bindReplayCore(void* module, ReplayCore& out) {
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
        bindSymbol(module, candidate.pointer, "text_hud_replay_pointer") &&
        bindSymbol(module, candidate.strip, "text_hud_replay_strip") &&
        bindSymbol(module, candidate.beginTrack, "qc_rp_begin_track") &&
        bindSymbol(module, candidate.reproduces, "qc_rp_reproduces"))) return false;
  out = candidate;
  return true;
}

static void announceRecords(decltype(&core_capabilities) caps);

#if !defined(NC_WINDOWS)
// Every replay core loads into this one namespace. libstdc++ never unloads, so a namespace per replay leaves its system libraries behind
// until glibc's static TLS runs out. The libc handle is kept for good: it holds the namespace while no replay is open.
static void* openReplayModule(const char* path) {
  static Lmid_t space = LM_ID_NEWLM;
  if (space == LM_ID_NEWLM) {
    void* anchor = dlmopen(LM_ID_NEWLM, "libc.so.6", RTLD_NOW | RTLD_LOCAL);
    Lmid_t made;
    if (!anchor || dlinfo(anchor, RTLD_DI_LMID, &made) != 0) {
      const char* why = dlerror();
      logf("replay: no library namespace for the game core (%s)", why ? why : "unknown error");
      if (anchor) dlclose(anchor);
      return nullptr;
    }
    space = made;
  }
  void* module = dlmopen(space, path, RTLD_NOW | RTLD_LOCAL);
  if (!module) {
    const char* why = dlerror();
    logf("replay: the game core copy did not load (%s)", why ? why : "unknown error");
  }
  return module;
}
#endif

ReplayCoreInstance::~ReplayCoreInstance() { close(); }

bool ReplayCoreInstance::open() {
  if (module_) return true;
  if (!g_module) return false;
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
    module_ = openReplayModule(path.c_str());
  unlink(path.c_str());
#endif
  std::string missing;
  decltype(&core_capabilities) caps = nullptr;
  if (bindReplayCore(module_, api_) && loadCoreDispatch(module_, missing, dispatch_) &&
      bindSymbol(module_, setup_.settings, "qc_ses_settings") &&
      bindSymbol(module_, setup_.voice, "qc_sim_set_voice") &&
      bindSymbol(module_, setup_.soundOptions, "qc_sim_set_sound_options") &&
      bindSymbol(module_, setup_.startWeapons, "qc_sim_set_start_weapons") &&
      bindSymbol(module_, setup_.mode, "qc_sim_set_mode") &&
      bindSymbol(module_, setup_.weaponPhysics, "qc_sim_set_weapon_physics") &&
      bindSymbol(module_, setup_.runway, "qc_sim_load_runway") &&
      bindSymbol(module_, setup_.map, "qc_sim_load_map") &&
      bindSymbol(module_, dispatch_.frame, "core_frame") && bindSymbol(module_, caps, "core_capabilities")) {
    announceRecords(caps);
    return true;
  }
  logf("replay: the private copy of the game core could not be used%s%s", missing.empty() ? "" : ", it lacks ", missing.c_str());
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

int matchOp(QcMatchOp op, double a, double b, double c, std::string_view text) {
  const double in[4] = {a, b, c, 0};
  return text.size() <= 255 ? qc_ses_match(op, in, text.data(), int(text.size())) : -1;
}

// Windows loads a module once per file, so the second instance is a copy under another name; Linux gives it a link namespace of its own.
static void* openSecondModule() {   // for pageCoreExchange
#if defined(NC_WINDOWS)
  HMODULE core = g_module ? (HMODULE)g_module : GetModuleHandleW(L"qrazy_core.dll"); if (!core) return nullptr;
  wchar_t source[32768]; const DWORD n = GetModuleFileNameW(core, source, 32768); if (!n || n >= 32768) return nullptr;
  std::error_code ec; const fs::path dir = fs::temp_directory_path(ec); if (ec) return nullptr;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))   // copies of earlier runs (one still in use stays)
    if (it->path().filename().wstring().rfind(L"qrazy-core-", 0) == 0) { std::error_code e2; fs::remove(it->path(), e2); }
  const fs::path copy = dir / (L"qrazy-core-" + std::to_wstring(GetCurrentProcessId()) + L"-page.dll");
  ec.clear(); if (!fs::copy_file(source, copy, fs::copy_options::overwrite_existing, ec)) return nullptr;
  return LoadLibraryExW(copy.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#else
  Dl_info info; void* symbol = g_module ? dlsym(g_module, "qc_interface_version") : nullptr; if (!symbol || !dladdr(symbol, &info) || !info.dli_fname) return nullptr;
  return dlmopen(LM_ID_NEWLM, info.dli_fname, RTLD_NOW | RTLD_LOCAL);
#endif
}
static void announceRecords(decltype(&core_capabilities) caps) {   // the record types/versions this client runs, once per loaded instance
  if (!caps) return;
  uint8_t list[256] = {CR_TIMER_STATUS, 0, 1, 0}; uint32_t listLen = 4;
  for (uint16_t t : {CR_TEXT_STATE, CR_TEXT_EVENT}) { list[listLen++] = (uint8_t)t; list[listLen++] = (uint8_t)(t >> 8); list[listLen++] = 1; list[listLen++] = 0; }   // nc_text.cpp
  gpuExecutorCaps(list, listLen, (uint32_t)sizeof list);   // CR_LOG + the generic GPU executor's record types (nc_gpuexec.cpp)
  uint8_t rec[CORE_RECORD_HEADER + sizeof list]; uint32_t n = 0;
  if (core_record_put(rec, (uint32_t)sizeof rec, &n, CR_CAPABILITY, 1, list, listLen)) caps(rec, n);
}

// The page's messages arrive on the host's thread while the render thread owns the live core, so they are read by an instance only the host's thread calls. It never loads a map or renders.
bool pageCoreExchange(const uint8_t* records, uint32_t len, uint8_t* out, uint32_t cap, uint32_t& outLen) {
  outLen = 0;
  if (!g_module) return false;
  static const std::thread::id owner = std::this_thread::get_id();
  static decltype(&core_frame) frame = nullptr;
  static bool tried = false;
  if (std::this_thread::get_id() != owner) return false;
  if (!tried) {
    tried = true;
    if (void* module = openSecondModule()) {
      decltype(&core_capabilities) caps = nullptr;
      if (bindSymbol(module, caps, "core_capabilities") && bindSymbol(module, frame, "core_frame")) announceRecords(caps);
    }
  }
  const uint32_t n = frame ? frame(records, len, out, cap) : 0;
  outLen = n < cap ? n : cap;
  return outLen != 0;
}

static bool readPlan(std::string_view message, CrPageAnswer& plan) {
  const uint64_t at = uint64_t(uintptr_t(message.data()));
  const uint32_t size = uint32_t(message.size());
  uint8_t record[CORE_RECORD_HEADER + 12], answer[CORE_RECORD_HEADER + 128];
  uint8_t payload[12];
  std::memcpy(payload, &at, 8);
  std::memcpy(payload + 8, &size, 4);
  uint32_t n = 0, got = 0;
  if (message.size() > 0xffffffffu || !core_record_put(record, sizeof record, &n, CR_PAGE_INPUT, 1, payload, sizeof payload) ||
      !pageCoreExchange(record, n, answer, sizeof answer, got)) return false;
  CoreRecordReader reader = {answer, got, 0};
  CoreRecord c;
  while (core_record_next(&reader, &c))
    if (c.type == CR_PAGE_PLAN && c.version == 1 && c.size >= sizeof plan) {
      std::memcpy(&plan, c.payload, sizeof plan);
      return true;
    }
  return false;
}

bool pagePlan(std::string_view message, CrPageAnswer& plan) {
  const bool core = readPlan(message, plan);
  logCoreState("page messages", core, core ? "CR_PAGE_PLAN" : "CR_PAGE_INPUT", "the core did not answer (or not the host's thread)");
  return core;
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
    g_coreFrame = reinterpret_cast<decltype(g_coreFrame)>(symbol("core_frame"));
    announceRecords(reinterpret_cast<decltype(&core_capabilities)>(symbol("core_capabilities")));
    logf("game core: %s, build %lld, interface %d, SHA-256 %s",
         name.c_str(), build, interfaceVersion, sha.c_str());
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
