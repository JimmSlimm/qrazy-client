#pragma once
// Chromium hands each menu picture to the client on the GPU. On some drivers that "succeeds" with a picture of one
// flat colour (or none at all): the menu is invisible but takes clicks. The client then restarts itself with the next
// way of drawing, remembers it for this version (an update starts over), and when none works writes a report.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

namespace MenuFallback {
inline constexpr uint64_t CheckAfterLoadMs = 5000;
inline constexpr int SoftwareFps = 30; /* the CPU draws everything, the 3D view behind the menu included */
inline std::filesystem::path Marker(const std::filesystem::path& profile) { return profile / "menu-copy-paint"; }
/* A real menu has text on it: never one colour. */
inline bool Flat(const uint32_t* pixels, size_t count) {
  for (size_t i = 1; i < count; ++i) if (pixels[i] != pixels[0]) return false;
  return true;
}
/* In the order they are tried. CopyPaint and later copy each picture through memory. */
enum Stage { Shared = 0, CopyPaint, OtherAngle, Software, GiveUp };
struct State { int stage = Shared, attempts = 0; };
inline State Load(const std::filesystem::path& profile, const std::string& version) {
  std::ifstream file(Marker(profile)); std::string stored; std::getline(file, stored);
  State state;
  if (version.empty() || stored != version || !(file >> state.stage) || state.stage < Shared || state.stage > GiveUp) return State{};
  if (!(file >> state.attempts)) state.attempts = 0;
  return state;
}
inline bool Save(const std::filesystem::path& profile, const std::string& version, const State& state) {
  std::ofstream file(Marker(profile), std::ios::trunc); file << version << '\n' << state.stage << ' ' << state.attempts << '\n'; file.close();
  return !file.fail();
}
/* A client that already copies has nothing to gain from CopyPaint. */
inline int Next(int stage, bool always_copies) {
  if (stage == Shared && always_copies) return OtherAngle;
  return stage < GiveUp ? stage + 1 : GiveUp;
}
/* A way of drawing that twice never got as far as the picture check (crashed, would not start) is passed over. */
inline State Begin(State state, bool always_copies) {
  if (state.stage == Shared || state.stage == GiveUp) return state;
  if (state.attempts >= 2) state = {Next(state.stage, always_copies), 0};
  ++state.attempts;
  return state;
}

inline std::string Tail(const std::filesystem::path& file, size_t limit) {
  std::ifstream in(file, std::ios::binary | std::ios::ate);
  if (!in) return "(no " + file.filename().string() + ")\n";
  const auto size = static_cast<size_t>(in.tellg()), take = size < limit ? size : limit;
  std::string text(take, '\0'); in.seekg(static_cast<std::streamoff>(size - take)); in.read(&text[0], static_cast<std::streamsize>(take));
  return text;
}
inline std::filesystem::path History(const std::filesystem::path& profile) { return profile / "menu-report-history.txt"; }
/* The launcher starts a new log for each restart: keep what each way of drawing logged. A new ladder starts afresh. */
inline void KeepLog(const std::filesystem::path& profile, int stage, bool first) {
  std::ofstream out(History(profile), first ? std::ios::trunc : std::ios::app);
  out << "\n===== drawing method " << stage << " =====\n" << Tail(profile / "launch.log", 120000);
}
inline bool WriteReport(const std::filesystem::path& target, const std::string& header, const std::filesystem::path& profile) {
  std::ofstream out(target, std::ios::trunc | std::ios::binary);
  out << header << Tail(History(profile), 600000) << "\n===== last run =====\n" << Tail(profile / "launch.log", 200000)
      << "\n===== chromium =====\n" << Tail(profile / "chromium.log", 100000);
  out.close();
  return !out.fail();
}
}
