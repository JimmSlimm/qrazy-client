// What the client itself does with the player's settings. Live matches and replays share it.
#pragma once
#include "nc_audio.h"
#include "nc_hud.h"
#include "nc_json.h"
#include "nc_world.h"
#include "qrazy_core_api.h"
#include <string>
#include <utility>
#include <vector>

namespace nc {

// The values read from the core: once at the start and after each change.
inline void applyValues(const QcSettings& s, Audio* audio, World* world, Hud* hud, double speedMax) {
  if (audio) audio->setVolume((float)s.volume, (float)s.footstepVolume, (float)s.ambient);
  if (world) { world->fxSetMarkTime(s.markTime); world->setMirrors(s.mirrors != 0); world->setRender(s.sortTranslucent != 0, s.volumeFog != 0, s.fastSky != 0); }
  if (hud) { hud->setConsoleLook(s.conHeight, s.conOpacity, s.conScale); hud->setSpeedometer((uint32_t)s.speedometer, speedMax); }
}

inline void applyHookStyle(const J* host, Audio* audio) {
  if (audio) audio->setWebHook(host && host->str("hookStyle") == "web");
}

// The settings message's "host" object: what only the page can work out.
inline void applyPageHost(const J* host, Audio* audio, Hud* hud, double& speedMax) {
  applyHookStyle(host, audio);
  const J* layout = host ? host->get("hud") : nullptr;
  if (layout && layout->t == J::Obj) {
    speedMax = layout->num("speedBarMax", 1200);
    if (hud) {
      std::vector<std::pair<std::string, double>> fields;
      for (const auto& entry : layout->o)
        if (entry.second.t == J::Num) fields.emplace_back(entry.first, entry.second.n);
      hud->setLayout(fields);
    }
  }
  const double dpr = host ? host->num("dpr", 0) : 0;
  if (hud && dpr > 0) hud->setUiScale((float)dpr);
}

}  // namespace nc
