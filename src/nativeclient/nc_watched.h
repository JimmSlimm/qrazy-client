#pragma once
// The followed player's inventory (the hub's "inv" message) turned into the HUD's numbers, in place of the local sim's.
#include "nc_hud.h"
#include "nc_json.h"
#include <cmath>
#include <cstdlib>
#include <limits>

namespace nc {

struct WatchedInv {
  int follow = 0;                       // whose it is, 0 = none yet
  uint32_t owns = 0, glow = 0;          // bits by weapon id / quad 1, battle suit 2, haste 4
  double ammo[16] = {}, health = 0, armor = 0, left[5] = {}, at = 0;   // left: haste, quad, enviro, regen, invis at time `at`
  bool infinite = false, timed = false;

  bool read(const J& m, int followed, double now) {
    const J* w = m.get("w"); const J* a = m.get("a");
    if (!w || w->t != J::Arr || !a || a->t != J::Obj) return false;
    *this = WatchedInv{};
    follow = followed; at = now;
    for (const J& e : w->a) if (e.t == J::Num && e.n > 0 && e.n < 16) owns |= 1u << int(e.n);
    for (const auto& kv : a->o) { const int id = atoi(kv.first.c_str()); if (id > 0 && id < 16 && kv.second.t == J::Num) ammo[id] = kv.second.n; }
    const J* i = m.get("i"); infinite = i && i->t == J::Bool && i->b;
    health = m.num("h", 0); armor = m.num("ar", 0); glow = uint32_t(m.num("g", 0)) & 7u;
    if (const J* p = m.get("p"); p && p->t == J::Arr && p->a.size() == 5) { timed = true; for (int k = 0; k < 5; ++k) left[k] = p->a[k].n; }
    return true;
  }

  // held: the weapon id in the followed player's hand. finiteMask: the weapons the map keeps finite under infinite ammo.
  void apply(HudNumbers& n, int followed, int held, uint32_t finiteMask, double now) const {
    static constexpr int BAR[9] = {1, 2, 3, 4, 5, 7, 8, 9, 10};   // the core's bar order (hud_frame.hpp HUD_BAR)
    const double inf = std::numeric_limits<double>::infinity();
    const bool have = follow == followed;
    const auto ammoOf = [&](int id) {
      if (id == 1 || id == 10 || (infinite && !(finiteMask & (1u << id))) || ammo[id] == -1) return inf;
      return ammo[id];
    };
    n.health = have ? health : 0; n.armor = have ? armor : 0; n.ammo = -1; n.held = -1; n.barOwned = 0;
    for (int i = 0; i < 9; ++i) {
      const int id = BAR[i];
      const bool owned = id == held || (have && (owns & (1u << id)));   // the weapon in hand can arrive before the inventory
      n.barAmmo[i] = owned && have ? ammoOf(id) : 0;
      if (owned) n.barOwned |= 1u << i;
      if (id == held) { n.held = i; if (have && ammoOf(id) != inf) n.ammo = ammoOf(id); }
    }
    n.selected = n.weaponInHand = held; n.weaponState = 0; n.cooldownMs = 0;
    n.puCount = 0;
    if (!have) return;
    // HUD powerup table order: quad 0, haste 1, regen 2, enviro 3, flight 4, invisibility 5
    static constexpr uint32_t INDEX[5] = {1, 0, 3, 2, 5}, GLOW[5] = {4, 1, 2, 0, 0};
    for (int k = 0; k < 5; ++k) {
      const double s = timed ? left[k] - (now - at) : (glow & GLOW[k]) ? inf : 0;
      if (!(s > 0)) continue;
      int j = int(n.puCount++);
      for (; j > 0 && n.puLeft[j - 1] < s; --j) { n.puLeft[j] = n.puLeft[j - 1]; n.puIndex[j] = n.puIndex[j - 1]; }   // longest first
      n.puLeft[j] = s; n.puIndex[j] = INDEX[k];
    }
  }
};

}  // namespace nc
