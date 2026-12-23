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
inline void applyValues(const QcSettings& s, World* world, Hud* hud) {
  if (world) { world->fxSetMarkTime(s.markTime); }
  if (hud) { hud->setConsoleLook(s.conHeight, s.conOpacity, s.conScale); hud->setSpeedometer((uint32_t)s.speedometer); }
}

// The settings message's "host" object: what only the page can work out.
inline void applyPageHost(const J* host, Audio* audio, Hud* hud) {
  if (audio) audio->setHost(host);
  const J* layout = host ? host->get("hud") : nullptr;
  if (layout && layout->t == J::Obj) {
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
