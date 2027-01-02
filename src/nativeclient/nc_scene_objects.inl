// Step 4 (qlrace2 research/FROZEN-CLIENT-PLAN.md): what the game shows besides the map, made and drawn from the core's records (SC_OP_OBJECT, interface/core_records.h "Objects"; the fields each request
// reads are in qlrace2 render-core/NATIVE-CLIENT.md 12.9). The World:: methods forward what happened; the core owns models, materials, scene nodes and effects and answers with group 3's new rows, which
// nc_scene.inl turns into GPU objects.

static std::vector<uint8_t> g_iconSheet; static int g_iconSheetW = 0, g_iconSheetH = 0;   // hud-icons.png, for the ammo box icons
static bool coreObjects(const World::Impl& w) { return w.scene && w.scene->objects; }
static ScObjectIn objectIn(uint32_t what, int handle) { ScObjectIn in = {}; in.what = what; in.handle = handle; return in; }

// New rows into GPU objects: replaced images, then everything past the rows already made, then replaced sets, then the new buffers' addresses to the core. Throws.
static void syncObjects(World::Impl& w, const gpu::SceneTables& t) {
  auto& s = *w.scene; auto& g = *s.groups[SC_OBJECTS]; Recoverable guard; ResourceScope scope(&g.res);
  const size_t images = g.image.size(), sets = g.set.size(), buffers = g.buffer.size(); World::Impl::Scene::appendRows(g, t); std::vector<uint32_t> again;
  for (uint32_t i = 0; i < t.count(SC_REDO); ++i) { const ScRedo& r = t.row<ScRedo>(SC_REDO, i); if (r.kind != SC_IMAGE || r.index >= images || std::find(again.begin(), again.end(), r.index) != again.end()) continue; g.images[r.index] = t.row<ScImage>(SC_IMAGE, r.index); s.dropImage(g, r.index); again.push_back(r.index); }
  s.stageImages(g, again); s.create(w, g, nullptr, nullptr);
  for (uint32_t i = 0; i < t.count(SC_REDO); ++i) {
    const ScRedo& r = t.row<ScRedo>(SC_REDO, i); if (r.kind != SC_SET || r.index >= sets) continue; const ScSet& set = g.sets[r.index]; if ((uint64_t)set.writeFirst + set.writeCount > g.writes.size()) throw std::runtime_error("SC_REDO: rows out of range");
    for (uint32_t k = set.writeFirst; k < set.writeFirst + set.writeCount; ++k) g.writes[k] = t.row<ScWrite>(SC_WRITE, k); s.writeSet(g, r.index);
  }
  s.writeSets(g, nullptr);
  if (g.buffer.size() != buffers) { gpu::SceneTables answer; if (!s.tell(w, SC_OBJECTS, SC_BUILT, answer)) throw std::runtime_error("SC_OP_READY: " + sceneReason(answer)); }
}
static void objectsFailed(World::Impl& w, const std::string& why) {
  auto& s = *w.scene; if (!s.failed.empty()) return; s.failed = why; logCoreState(GROUP_NAME[SC_OBJECTS], false, "SC_OP_OBJECT", "failed in use (next line)"); logf("objects: %s", why.c_str());
}
// Kinds that need nothing from a map or a player's files: the core refusing one means its path is broken. The others can be refused for what they are (no such mesh, a bad file, no room).
static bool mustExist(uint32_t what) { return what == SC_OBJ_PICKUP || what == SC_OBJ_MODEL || what == SC_OBJ_BOARD || what == SC_OBJ_PLATE || what == SC_OBJ_BODY || what == SC_OBJ_FLAG || what == SC_OBJ_GUN; }
// One request. The result is a handle or count; -1 = there is no such object, no world, or the path failed (then s.failed says why).
static int objectCall(World::Impl& w, ScObjectIn& in, ScObject* out) {
  if (out) *out = ScObject(); if (!coreObjects(w)) return SC_OBJ_NONE; auto& s = *w.scene; if (!s.failed.empty()) return SC_OBJ_NONE;
  in.revision = s.revision; gpu::SceneTables t;
  if (!sceneCall(SC_OP_OBJECT, &in, sizeof in, t) || t.status || !t.count(SC_OBJECT)) { objectsFailed(w, "SC_OP_OBJECT " + std::to_string(in.what) + ": " + sceneReason(t)); return SC_OBJ_NONE; }
  const ScObject made = t.row<ScObject>(SC_OBJECT, 0); if (out) *out = made;
  if (made.result == SC_OBJ_NONE && made.data && made.dataCount) logf("objects: request %u refused: %.*s", in.what, (int)std::min(made.dataCount, 300u), (const char*)(uintptr_t)made.data);
  if (made.revision != s.revision) { try { syncObjects(w, t); s.revision = made.revision; } catch (const std::exception& e) { objectsFailed(w, "SC_OP_OBJECT " + std::to_string(in.what) + ": " + e.what()); return SC_OBJ_NONE; } }
  if (made.result == SC_OBJ_NONE && mustExist(in.what)) logCoreState("object request", false, "SC_OP_OBJECT", "refused, that object is missing (the reason is in the line above)");
  return made.result;
}
static void placeObject(World::Impl& w, int handle, const double pos[3], double yaw, bool visible, double haloY) {
  if (handle < 0 || !coreObjects(w)) return; ScPlace p = {}; p.handle = handle; p.visible = visible; for (int k = 0; k < 3; ++k) p.position[k] = pos[k]; p.yaw = yaw; p.haloY = haloY; w.scene->places.push_back(p);
}
static void placeObjects(World::Impl& w) {   // every pickup placed since the last frame, in one request
  auto& s = *w.scene; if (s.places.empty()) return; ScObjectIn in = objectIn(SC_OBJ_PLACE, -1); in.a[0] = (uint64_t)(uintptr_t)s.places.data(); in.n[0] = (uint32_t)s.places.size(); objectCall(w, in, nullptr); s.places.clear();
}
static void sendIconSheet(World::Impl& w) {
  if (!coreObjects(w) || g_iconSheet.empty()) return; ScObjectIn in = objectIn(SC_OBJ_ICONS, -1); in.i[0] = g_iconSheetW; in.i[1] = g_iconSheetH; in.a[0] = (uint64_t)(uintptr_t)g_iconSheet.data(); in.n[0] = (uint32_t)g_iconSheet.size(); objectCall(w, in, nullptr);
}

void World::setIconSheet(std::vector<uint8_t> rgba, int w, int h) { g_iconSheet = std::move(rgba); g_iconSheetW = w; g_iconSheetH = h; sendIconSheet(*m); }

// After the map's (or the runway's) tables: group 3. False = the world is not loaded.
static bool startObjects(World::Impl& w) {
  const char* const NAME = GROUP_NAME[SC_OBJECTS];
  auto& s = *w.scene; const char* record = "SC_OP_GROUP";
  try {
    Recoverable guard; ScGroupIn in = {}; in.group = SC_OBJECTS; gpu::SceneTables t; if (!sceneCall(SC_OP_GROUP, &in, sizeof in, t) || t.status || !t.count(SC_OBJECT)) throw std::runtime_error(sceneReason(t));
    const uint32_t revision = t.row<ScObject>(SC_OBJECT, 0).revision; record = "CR_SCENE_TABLES"; s.start(w, SC_OBJECTS); auto& g = *s.groups[SC_OBJECTS]; syncObjects(w, t); g.state = World::Impl::Scene::Group::ACTIVE;
    s.revision = revision; s.objects = true; s.places.reserve(4096); sendIconSheet(w); if (!s.failed.empty()) throw std::runtime_error(s.failed);
    logCoreState(NAME, true, "SC_OP_OBJECT", ""); return true;
  } catch (const std::exception& e) {
    logCoreState(NAME, false, record, "see the next line"); logf("objects: %s: %s", record, e.what());
    s.objects = false; s.failed.clear(); gpu::SceneTables t; s.release(SC_OBJECTS); s.tell(w, SC_OBJECTS, SC_RETIRED, t); return false;
  }
}
// The runway: no map, so group 0 has no tables, only the block buffers the core writes its frames into. Without the core's objects there is nothing to draw.
static bool startRunway(World::Impl& w) {
  const char* const NAME = GROUP_NAME[0];
  try {
    Recoverable guard; gpu::SceneTables t; const ScWorldIn in = worldIn(w.c); if (!sceneCall(SC_OP_RUNWAY, &in, sizeof in, t) || t.status) throw std::runtime_error("SC_OP_RUNWAY: " + sceneReason(t));
    w.scene = std::make_unique<World::Impl::Scene>(); w.scene->start(w, 0); if (!w.scene->tell(w, 0, SC_BUILT, t)) throw std::runtime_error("SC_OP_READY: " + sceneReason(t)); w.scene->groups[0]->state = World::Impl::Scene::Group::ACTIVE;
    if (!startObjects(w)) throw std::runtime_error("the core's objects are not available");
    logCoreState(NAME, true, "SC_OP_RUNWAY", ""); return true;
  } catch (const std::exception& e) {
    logCoreState(NAME, false, "SC_OP_RUNWAY", "see the next line"); logf("world drawing (runway): %s", e.what()); releaseScene(w); return false;
  }
}

// The end of a load: every effect slot and spare room made now, the uploads finished, and every object drawable.
static void warmObjects(World::Impl& w, bool replay) {
  if (!coreObjects(w)) return; auto& s = *w.scene; if (!s.failed.empty()) return; ScObjectIn in = objectIn(SC_OBJ_WARM, -1); in.i[0] = replay; if (objectCall(w, in, nullptr) < 0) { objectsFailed(w, "SC_OBJ_WARM: the effects could not be made"); return; }
  placeObjects(w); in = objectIn(SC_OBJ_CHECK, -1); ScObject out; const int undrawable = objectCall(w, in, &out); if (!s.failed.empty()) return;
  auto& g = *s.groups[SC_OBJECTS]; { Recoverable guard; ResourceScope scope(&g.res); try { s.flushStaged(g); } catch (const std::exception& e) { objectsFailed(w, e.what()); return; } } s.warmed = true;
  if (undrawable > 0) { objectsFailed(w, "SC_OBJ_CHECK: " + std::to_string(undrawable) + " objects cannot be drawn with the core's rows"); return; }
  logf("objects: %zu programs, %zu pipelines, %zu images, %zu sets, %zu buffers; %d programs compiled from text", g.programs.size(), g.pipelines.size(), g.images.size(), g.sets.size(), g.buffers.size(), g.compiled);
}

// ---- view weapon clips: the core plays them and poses the nodes
static int gunCall(World::Impl& w, ScObjectIn& in, ScObject* answer) {
  ScObject out; const int handle = objectCall(w, in, &out); if (answer) *answer = out;
  if (handle >= 0 && (out.flags & SC_OBJ_FIRE_CLIP)) w.scene->fireClips.push_back(handle);
  return handle;
}
static void playClips(World::Impl& w, int handle, int action, double dt, bool attacking) {
  if (handle < 0) return; ScObjectIn in = objectIn(SC_OBJ_CLIPS, handle); in.i[0] = action; in.i[1] = attacking; in.d[0] = dt; objectCall(w, in, nullptr);
}
static bool coreGunFires(const World::Impl& w, int handle) { if (!w.scene) return false; const auto& f = w.scene->fireClips; return std::find(f.begin(), f.end(), handle) != f.end(); }

