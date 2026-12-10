// Included by nc_world.cpp after the object side: the weapon effects the sim reports as events. Impact marks, sparks, explosions, projectiles and the rail beam are nodes of the object scene with their own material
// blocks (so each can fade); nothing here decides what happens, the sim does. Looks and numbers are the page's (marks.js, main.js blastStyle / showProjectile).

namespace {
struct Rgba { float r, g, b, a; };
struct Stop { float at; Rgba c; };

// the radial canvas gradients of marks.js, 128 x 128 straight-alpha RGBA
static std::vector<uint8_t> radialTexture(const std::vector<Stop>& stops, int size = 128) {
  const float radius = size * .5f;
  std::vector<uint8_t> px((size_t)size * size * 4);
  for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) {
    const float dx = x + .5f - radius, dy = y + .5f - radius;
    const float d = std::min(1.f, std::sqrt(dx * dx + dy * dy) / radius); Rgba c = stops.back().c;
    for (size_t k = 0; k + 1 < stops.size(); ++k) if (d <= stops[k + 1].at) { const float t = stops[k + 1].at > stops[k].at ? (d - stops[k].at) / (stops[k + 1].at - stops[k].at) : 0.f; const Rgba& a = stops[k].c; const Rgba& b = stops[k + 1].c; c = {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; break; }
    uint8_t* p = &px[((size_t)y * size + x) * 4]; p[0] = (uint8_t)(c.r + .5f); p[1] = (uint8_t)(c.g + .5f); p[2] = (uint8_t)(c.b + .5f); p[3] = (uint8_t)(std::min(1.f, c.a) * 255.f + .5f);
  }
  return px;
}

static void quatFromUnitVectors(double fx, double fy, double fz, double tx, double ty, double tz, double q[4]) {   // scene-builder.js setQuatFromUnitVectors
  double x, y, z, w = fx * tx + fy * ty + fz * tz + 1;
  if (w < 2.2e-16) { w = 0; if (fabs(fx) > fabs(fz)) { x = -fy; y = fx; z = 0; } else { x = 0; y = -fz; z = fy; } } else { x = fy * tz - fz * ty; y = fz * tx - fx * tz; z = fx * ty - fy * tx; }
  const double l = sqrt(x * x + y * y + z * z + w * w); if (l == 0) { q[0] = q[1] = q[2] = 0; q[3] = 1; return; } q[0] = x / l; q[1] = y / l; q[2] = z / l; q[3] = w / l;
}
static void quatMul(const double a[4], const double b[4], double o[4]) {   // a * b
  o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1]; o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0]; o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3]; o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
static void quatFromRows(const double R[3][3], double q[4]) {   // a rotation matrix (row r, column c) as a unit quaternion
  const double tr = R[0][0] + R[1][1] + R[2][2];
  if (tr > 0) { const double s = sqrt(tr + 1.0) * 2; q[3] = 0.25 * s; q[0] = (R[2][1] - R[1][2]) / s; q[1] = (R[0][2] - R[2][0]) / s; q[2] = (R[1][0] - R[0][1]) / s; }
  else if (R[0][0] > R[1][1] && R[0][0] > R[2][2]) { const double s = sqrt(1.0 + R[0][0] - R[1][1] - R[2][2]) * 2; q[3] = (R[2][1] - R[1][2]) / s; q[0] = 0.25 * s; q[1] = (R[0][1] + R[1][0]) / s; q[2] = (R[0][2] + R[2][0]) / s; }
  else if (R[1][1] > R[2][2]) { const double s = sqrt(1.0 + R[1][1] - R[0][0] - R[2][2]) * 2; q[3] = (R[0][2] - R[2][0]) / s; q[0] = (R[0][1] + R[1][0]) / s; q[1] = 0.25 * s; q[2] = (R[1][2] + R[2][1]) / s; }
  else { const double s = sqrt(1.0 + R[2][2] - R[0][0] - R[1][1]) * 2; q[3] = (R[1][0] - R[0][1]) / s; q[0] = (R[0][2] + R[2][0]) / s; q[1] = (R[1][2] + R[2][1]) / s; q[2] = 0.25 * s; }
}
static double srgbToLinear(double c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
}  // namespace

struct FxState {
  struct MarkStyle { double radius; bool additive; std::vector<Stop> stops; int cap; };
  struct Slot { int model = -1, node = -1; double age = 0, life = 0; bool on = false; };
  std::vector<MarkStyle> styles; std::vector<std::vector<Slot>> marks; std::vector<size_t> next;   // marks[style]: a ring of slots
  double markClip[QC_MARK_CLIP_DOUBLES];
  struct Spark { int node = -1; double age = 0, life = 0, v[3] = {}, p[3] = {}, size = 1; bool on = false; };
  std::vector<Spark> sparks; size_t sparkNext = 0; int sparkModel = -1;
  struct Blast { int model = -1, node = -1, smodel = -1, snode = -1; double age = 0, life = 0, radius = 1, at[3] = {}, normal[3] = {}; bool on = false, splash = false, hasNormal = false, ghost = false; };   // sphere (model/node) or the plasma splash (smodel/snode, the core's rc_splash_pose)
  std::vector<Blast> blasts; size_t blastNext = 0;
  struct Proj { int node = -1; int weapon = 0; bool ghost = false; };
  std::vector<std::pair<int, Proj>> projs; std::map<int, std::vector<int>> freeProj;
  bool replayPools = false;   // live projectiles by id; nodes to reuse per weapon
  struct Beam { std::vector<int> model, node; std::vector<float> base; std::vector<bool> spiral; double age = 0, life = 0; bool on = false; };   // one model + node per mesh of the core's beam record
  std::vector<Beam> beams; size_t beamNext = 0;
  struct HookSet { std::vector<int> links; int head = -1; bool on = false; }; std::vector<HookSet> hooks;   // the hook cables (slot 0 = the player's, one more for each other player): a node per chain link and the head
  struct Spray { int id = 0, mover = 0, model = -1, node = -1; double pos[3] = {}; unsigned long long order = 0; };
  std::vector<Spray> sprays; unsigned long long sprayOrder = 0;
  double markTime = 5.0; unsigned rng = 12345;
  double rnd() { rng = rng * 1664525u + 1013904223u; return (rng >> 8) / 16777216.0; }
  FxState() {
    auto S = [](float at, float r, float g, float b, float a) { return Stop{at, {r, g, b, a * 1.f}}; };
    styles = {   // 0 bullet, 1 railBurn, 2 railGlow, 3 scorch (the radius is the blast's), 4 plasma, 5 plasmaBurn
      {2.5, false, {S(0, 0, 0, 0, 1), S(.35f, 10, 10, 10, .95f), S(.5f, 120, 110, 95, .6f), S(.75f, 40, 38, 35, .35f), S(1, 0, 0, 0, 0)}, 96},
      {7, false, {S(0, 0, 0, 0, .95f), S(.45f, 0, 15, 20, .7f), S(1, 0, 0, 0, 0)}, 16},
      {10, true, {S(0, 0, 0, 0, 0), S(.35f, 40, 200, 255, .2f), S(.55f, 120, 240, 255, .9f), S(.7f, 40, 160, 255, .4f), S(1, 0, 0, 0, 0)}, 16},
      {10, false, {S(0, 0, 0, 0, .85f), S(.35f, 8, 6, 4, .65f), S(.7f, 15, 12, 10, .3f), S(1, 0, 0, 0, 0)}, 48},
      {9, true, {S(0, 170, 220, 255, 1), S(.3f, 60, 130, 255, .85f), S(.7f, 20, 50, 200, .35f), S(1, 0, 0, 0, 0)}, 16},
      {7.5, false, {S(0, 0, 5, 25, .8f), S(.6f, 0, 10, 40, .4f), S(1, 0, 0, 0, 0)}, 16}};
    marks.resize(styles.size()); next.assign(styles.size(), 0); for (size_t i = 0; i < styles.size(); ++i) marks[i].resize((size_t)styles[i].cap);
    sparks.resize(96); blasts.resize(8); beams.resize(4);
  }
};

static FxState& fxOf(World::Impl& w) { if (!w.fxp) w.fxp = std::make_shared<FxState>(); return *static_cast<FxState*>(w.fxp.get()); }
static void fxNode(World::Impl& w, int handle, const double* pos, const double* quat, double sx, double sy, double sz, bool visible) {
  if (handle < 0) return;
  const int node = w.obj->insts[handle].node; double* p = (double*)rc_scene_array(A_POS); double* q = (double*)rc_scene_array(A_QUAT); double* s = (double*)rc_scene_array(A_SCALE); uint32_t* fl = (uint32_t*)rc_scene_array(A_FLAGS);
  if (pos) for (int k = 0; k < 3; ++k) p[node * 3 + k] = pos[k]; if (quat) for (int k = 0; k < 4; ++k) q[node * 4 + k] = quat[k]; s[node * 3] = sx; s[node * 3 + 1] = sy; s[node * 3 + 2] = sz;
  if (visible) fl[node] |= 2u; else fl[node] &= ~2u;
}

static void fxNodeHide(World::Impl& w, int handle) { const double away[3] = {0, -1e5, 0}; fxNode(w, handle, away, nullptr, 1, 1, 1, false); }   // a new node starts visible at the origin: hidden until it is posed

static void fxMarkImpl(World::Impl& w, int style, const double pos[3], const double normal[3], double radius, bool runway) {
  FxState& fx = fxOf(w);
  if (style < 0 || style >= (int)fx.styles.size()) return;
  const FxState::MarkStyle& st = fx.styles[style];
  const double r = radius > 0 ? radius : st.radius;
  const double len = std::hypot(normal[0], normal[1], normal[2]);
  if (!std::isfinite(len) || len < 1e-9) return;
  const double n[3] = {normal[0] / len, normal[1] / len, normal[2] / len};
  constexpr int vertices = QC_MARK_CLIP_VERTICES;
  constexpr int indexOffset = 1 + vertices * 5;
  constexpr int maxIndices = QC_MARK_CLIP_DOUBLES - indexOffset;
  const bool clipped = r > 4;
  int indexCount = 6;
  if (clipped) {
    const int written = qc_dry_mark_clip(pos, n, r, runway, fx.markClip, QC_MARK_CLIP_DOUBLES);
    if (written <= indexOffset) return;
    indexCount = static_cast<int>(fx.markClip[0]);
    if (indexCount <= 0 || indexCount > maxIndices || indexCount != written - indexOffset) return;
  }

  auto& ring = fx.marks[style];
  FxState::Slot& s = ring[fx.next[style]];
  fx.next[style] = (fx.next[style] + 1) % ring.size();
  if (s.node < 0) return;
  ObjModel& model = w.obj->models[s.model];
  auto* indices = reinterpret_cast<uint32_t*>(model.ib.ptr);
  auto* vertexBuffer = reinterpret_cast<float*>(model.vb.ptr);
  const Prog& program = w.progs[model.prog];
  double q[4] = {0, 0, 0, 1};
  double at[3] = {pos[0], pos[1], pos[2]};
  if (clipped) {
    float points[vertices * 3], uv[vertices * 2];
    for (int i = 0; i < vertices * 3; ++i) points[i] = static_cast<float>(fx.markClip[1 + i] - pos[i % 3]);
    for (int i = 0; i < vertices * 2; ++i) uv[i] = static_cast<float>(fx.markClip[1 + vertices * 3 + i]);
    for (int i = 0; i < indexCount; ++i) indices[i] = static_cast<uint32_t>(fx.markClip[indexOffset + i]);
    objWriteBasicVertices(program, vertexBuffer, points, uv, vertices);
  } else {
    const float points[] = {-1, 1, 0, 1, 1, 0, -1, -1, 0, 1, -1, 0}, uv[] = {0, 0, 1, 0, 0, 1, 1, 1};
    const uint32_t quad[] = {0, 1, 2, 2, 1, 3};
    std::copy(std::begin(quad), std::end(quad), indices);
    objWriteBasicVertices(program, vertexBuffer, points, uv, 4);
    double facing[4];
    quatFromUnitVectors(0, 0, 1, n[0], n[1], n[2], facing);
    const double roll = fx.rnd() * 3.141592654;
    const double spin[4] = {0, 0, sin(roll), cos(roll)};
    quatMul(facing, spin, q);
    for (int i = 0; i < 3; ++i) at[i] += n[i] * 0.1;
  }
  model.parts[0].count = indexCount;
  const int node = w.obj->insts[s.node].node;
  auto* sphere = static_cast<double*>(rc_scene_array(A_SPHERE));
  sphere[node * 4 + 3] = clipped ? 2 * r : 2;
  const double scale = clipped ? 1 : r;
  fxNode(w, s.node, at, q, scale, scale, scale, true);
  if (model.opacityPtr) *model.opacityPtr = 1.f;
  s.age = 0;
  s.life = fx.markTime;
  s.on = true;
}

// A spray's node: at its place, or carried by its mover's pose (pos + euler of the BSP model; at rest without poses).
static void sprayPlace(World::Impl& w, const FxState::Spray& s, const uint8_t* poses, int nPoses) {
  double at[3] = {s.pos[0], s.pos[1], s.pos[2]}, q[4] = {0, 0, 0, 1};
  if (s.mover > 0 && poses && s.mover < nPoses) {
    rc::fp::Pose m; memcpy(&m, poses + (size_t)s.mover * sizeof m, sizeof m);
    if (m.reserved) {
      for (int k = 0; k < 3; ++k) {   // x then y then z (a mover turns about one axis only)
        double axis[4] = {0, 0, 0, cos(m.euler[k] / 2)}, out[4]; axis[k] = sin(m.euler[k] / 2); quatMul(q, axis, out); memcpy(q, out, sizeof q); }
      const double* v = s.pos;
      const double t[3] = {2 * (q[1] * v[2] - q[2] * v[1]), 2 * (q[2] * v[0] - q[0] * v[2]), 2 * (q[0] * v[1] - q[1] * v[0])};
      const double turned[3] = {v[0] + q[3] * t[0] + q[1] * t[2] - q[2] * t[1], v[1] + q[3] * t[1] + q[2] * t[0] - q[0] * t[2], v[2] + q[3] * t[2] + q[0] * t[1] - q[1] * t[0]};
      for (int k = 0; k < 3; ++k) at[k] = m.pos[k] + turned[k];
    }
  }
  fxNode(w, s.node, at, q, 1, 1, 1, true);
}

static void sprayRemoveImpl(World::Impl& w, int id) {
  if (!w.fxp) return;
  for (auto& s : fxOf(w).sprays) if (s.id && (!id || s.id == id)) { s.id = 0; fxNodeHide(w, s.node); }
}

// Called between frames (the previous one's fence is waited for): a reused slot's texture and buffers are not in use.
static bool sprayImpl(World::Impl& w, const World::SprayIn& in) {
  if (in.id <= 0 || in.w < 1 || in.h < 1 || in.w > 256 || in.h > 256 || in.rgba.size() != (size_t)in.w * in.h * 4 || !(in.size > 0) || in.size > 1024) return false;
  const size_t cut = in.verts.size() / 2;
  if (in.verts.size() % 2 || cut % 3 || cut > (size_t)World::SPRAY_VERTICES) return false;
  for (int k = 0; k < 3; ++k) if (!std::isfinite(in.pos[k]) || !std::isfinite(in.normal[k]) || !std::isfinite(in.right[k]) || !std::isfinite(in.up[k])) return false;
  FxState& fx = fxOf(w);
  sprayRemoveImpl(w, in.id);
  FxState::Spray* slot = nullptr;
  for (auto& s : fx.sprays) if (!s.id) { slot = &s; break; }
  if (!slot && fx.sprays.size() < (size_t)World::SPRAY_SLOTS) { fx.sprays.emplace_back(); slot = &fx.sprays.back(); }
  if (!slot) for (auto& s : fx.sprays) if (!slot || s.order < slot->order) slot = &s;
  FxState::Spray& s = *slot;
  if (s.model < 0) {
    const double white[3] = {1, 1, 1};
    s.model = objBasicModel(w, std::vector<float>((size_t)World::SPRAY_VERTICES * 3), {}, std::vector<uint32_t>(World::SPRAY_VERTICES), in.rgba.data(), in.w, in.h, white, 1, true, nullptr, nullptr, true);
    s.node = objAddNode(w, s.model, 2.0 * in.size, 3);
  } else {
    ObjModel& model = w.obj->models[s.model]; Image& tex = model.parts[0].tex;
    vkDestroyImageView(w.c.dev, tex.view, nullptr); vkDestroyImage(w.c.dev, tex.img, nullptr); vkFreeMemory(w.c.dev, tex.mem, nullptr);
    tex = makeTexture(w.c, in.rgba.data(), in.w, in.h, false, true);
    for (auto& u : w.progs[model.prog].slots) {
      if (u.block != BLK_SAMPLER) continue;
      const std::vector<VkDescriptorImageInfo> ii(u.count ? u.count : 1, VkDescriptorImageInfo{w.samp, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
      VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}; wr.dstSet = model.sets[0]; wr.dstBinding = u.binding; wr.descriptorCount = (uint32_t)ii.size(); wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = ii.data();
      vkUpdateDescriptorSets(w.c.dev, 1, &wr, 0, nullptr);
    }
  }
  if (s.node < 0) return false;
  // the whole square as two triangles facing the normal (right x up)
  const float square[12] = {-.5f, .5f, -.5f, -.5f, .5f, .5f, .5f, .5f, -.5f, -.5f, .5f, -.5f};
  const float* xy = cut ? in.verts.data() : square; const size_t nv = cut ? cut : 6;
  std::vector<float> points(nv * 3), uv(nv * 2);
  for (size_t i = 0; i < nv; ++i) {
    const float x = xy[i * 2], y = xy[i * 2 + 1];
    for (int k = 0; k < 3; ++k) points[i * 3 + k] = (float)((in.right[k] * x + in.up[k] * y) * in.size + in.normal[k] * .15);
    uv[i * 2] = x + .5f; uv[i * 2 + 1] = .5f - y;
  }
  ObjModel& model = w.obj->models[s.model];
  auto* indices = reinterpret_cast<uint32_t*>(model.ib.ptr); for (size_t i = 0; i < nv; ++i) indices[i] = (uint32_t)i;
  objWriteBasicVertices(w.progs[model.prog], reinterpret_cast<float*>(model.vb.ptr), points.data(), uv.data(), nv);
  model.parts[0].count = (uint32_t)nv;
  static_cast<double*>(rc_scene_array(A_SPHERE))[w.obj->insts[s.node].node * 4 + 3] = 2.0 * in.size;
  s.id = in.id; s.mover = in.mover; s.order = ++fx.sprayOrder; for (int k = 0; k < 3; ++k) s.pos[k] = in.pos[k];
  sprayPlace(w, s, nullptr, 0);
  return true;
}

static void sprayPoses(World::Impl& w, const uint8_t* poses, int nPoses) {
  if (!w.fxp) return;
  for (const auto& s : fxOf(w).sprays) if (s.id && s.mover > 0) sprayPlace(w, s, poses, nPoses);
}

static void fxSparksImpl(World::Impl& w, const double pos[3], const double n[3]) {
  FxState& fx = fxOf(w);
  const double len = sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]); const double nn[3] = {len > 0 ? n[0] / len : 0, len > 0 ? n[1] / len : 1, len > 0 ? n[2] / len : 0};
  for (int k = 0; k < 3; ++k) {   // SPARKS_PER_HIT 3, marks.js addSparks
    FxState::Spark& p = fx.sparks[fx.sparkNext]; fx.sparkNext = (fx.sparkNext + 1) % fx.sparks.size(); const double sp = 60 + fx.rnd() * 120;
    p.v[0] = nn[0] * sp + (fx.rnd() - .5) * 140; p.v[1] = nn[1] * sp + (fx.rnd() - .5) * 140 + 30; p.v[2] = nn[2] * sp + (fx.rnd() - .5) * 140;
    p.age = 0; p.life = .18 + fx.rnd() * .2; p.size = 1.3 + fx.rnd() * .9; p.on = true; for (int c = 0; c < 3; ++c) p.p[c] = pos[c] + nn[c] * .5;
  }
}

static void fxBlastImpl(World::Impl& w, int weapon, const double pos[3], double radius, const double* normal, bool ghost) {   // ghost: another player's blast, grey and fainter (demo-viewer.js makeBlastMesh)
  FxState& fx = fxOf(w); FxState::Blast& b = fx.blasts[fx.blastNext]; fx.blastNext = (fx.blastNext + 1) % fx.blasts.size(); const double away[3] = {0, -1e5, 0};
  if (b.snode >= 0) fxNode(w, b.snode, away, nullptr, 1, 1, 1, false); if (b.node >= 0) fxNode(w, b.node, away, nullptr, 1, 1, 1, false);
  const bool plasma = weapon == 8, bfg = weapon == 9; const uint32_t hex = plasma ? 0x66c8ff : ghost ? 0xb8bcc4 : bfg ? 0x7dff4d : 0xffa040; b.ghost = ghost;
  if (plasma) {   // main.js spawnBlast: the plasma splash (plasma-splash.js), the core's plane and pose; it faces the surface normal, else the camera
    if (b.smodel >= 0 && b.snode >= 0) { b.splash = true; b.life = .12; b.age = 0; b.on = true; b.hasNormal = normal != nullptr; for (int c = 0; c < 3; ++c) { b.at[c] = pos[c]; b.normal[c] = normal ? normal[c] : 0; } return; }
  }
  b.splash = false;
  if (b.model < 0 || b.node < 0) return;
  if (w.obj->models[(size_t)b.model].diffusePtr) for (int c = 0; c < 3; ++c) w.obj->models[(size_t)b.model].diffusePtr[c] = (float)srgbToLinear(((hex >> (16 - 8 * c)) & 255) / 255.0);
  b.life = .25; b.radius = radius * .6; b.age = 0; b.on = true; const double s = b.radius * .3; const double q[4] = {0, 0, 0, 1};
  fxNode(w, b.node, pos, q, s, s, s, true); if (w.obj->models[(size_t)b.model].opacityPtr) *w.obj->models[(size_t)b.model].opacityPtr = ghost ? .35f : .8f;
}

static void fxProjectileImpl(World::Impl& w, int id, int weapon, const double pos[3], const double vel[3], bool spawn) {
  FxState& fx = fxOf(w); auto it = std::lower_bound(fx.projs.begin(), fx.projs.end(), id,
      [](const auto& entry, int key) { return entry.first < key; });
  if (it == fx.projs.end() || it->first != id) {
    if (!spawn && weapon == 0) return; FxState::Proj p; p.weapon = weapon; p.ghost = id >= World::PEER_PROJECTILE_BASE && id < World::WATCHED_PROJECTILE_BASE; auto& fl = fx.freeProj[weapon + (p.ghost ? 100 : 0)];   // another player's projectile is a ghost: its own transparent model, faint
    if (!fl.empty()) { p.node = fl.back(); fl.pop_back(); }
    else { if (fx.replayPools) return; static const char* names[16] = {}; const char* nm = weapon == 5 ? "rocket" : weapon == 4 ? "grenade" : weapon == 8 ? "plasma" : weapon == 9 ? "bfg" : nullptr; (void)names; if (!nm) return;
      const int model = objAddCoreModel(w, 12, false, 0, nullptr, nullptr, nm, nullptr, p.ghost ? 1 : 0, p.ghost ? QC_PS_TRANSPARENT : -1); if (model < 0) return;
      if (p.ghost) for (float* o : w.obj->models[(size_t)model].opacityPtrs) *o = .35f;
      if (p.ghost && w.obj->models[(size_t)model].diffusePtr) for (int c = 0; c < 3; ++c) w.obj->models[(size_t)model].diffusePtr[c] = (float)srgbToLinear(((0xb8bcc4u >> (16 - 8 * c)) & 255) / 255.0);   // another player's missile is grey, not the weapon's own colour
      p.node = objAddNode(w, model, 30.0, w.obj->models[(size_t)model].transparent ? (p.ghost ? 6 : 2) : 1); }
    it = fx.projs.emplace(it, id, p);
  }
  double q[4] = {0, 0, 0, 1}; if (weapon == 5 || it->second.weapon == 5) { const double l = sqrt(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]); if (l > 1e-6) quatFromUnitVectors(0, 1, 0, vel[0] / l, vel[1] / l, vel[2] / l, q); }   // the rocket's body (a cylinder along +y) points along its flight
  fxNode(w, it->second.node, pos, q, 1, 1, 1, true);
}
static void fxProjectileEndImpl(World::Impl& w, int id) {
  FxState& fx = fxOf(w); auto it = std::lower_bound(fx.projs.begin(), fx.projs.end(), id,
      [](const auto& entry, int key) { return entry.first < key; }); if (it == fx.projs.end() || it->first != id) return; const double away[3] = {0, -1e5, 0}; fxNode(w, it->second.node, away, nullptr, 1, 1, 1, false); fx.freeProj[it->second.weapon + (it->second.ghost ? 100 : 0)].push_back(it->second.node); fx.projs.erase(it);
}

static void fxBeamEnd(World::Impl& w, FxState::Beam& b) {   // The slot keeps its mapped buffers and material sets for the next shot.
  const double away[3] = {0, -1e5, 0}; for (size_t k = 0; k < b.node.size(); ++k) fxNode(w, b.node[k], away, nullptr, 1, 1, 1, false); b.on = false;
}
// Warmed beam slots keep their GPU buffers and material. A shot only rewrites
// the positions and indices from the core's new model record.
static bool updateBeamMesh(World::Impl& w, ObjModel& model, const uint8_t* record,
                           const uint8_t* mesh, const uint8_t* material) {
  const size_t vertices = rd32(mesh + 16), indexed = rd32(mesh + 20);
  const size_t indices = indexed ? indexed : vertices;
  const auto& program = w.progs[model.prog];
  if (model.parts.size() != 1 || vertices * program.stride > model.vb.size ||
      indices * sizeof(uint32_t) > model.ib.size) return false;
  const uint8_t* blob = record + rd32(record + 32) - rd32(record + 28);
  const auto* positions = reinterpret_cast<const float*>(blob + rd32(mesh + 24));
  const auto* normals = reinterpret_cast<const float*>(blob + rd32(mesh + 28));
  const auto* uv = reinterpret_cast<const float*>(blob + rd32(mesh + 32));
  const uint32_t normalKind = rd32(mesh + 40);
  double matrix[16];
  memcpy(matrix, record + 40 + 280 * rd32(mesh + 8) + 152, sizeof matrix);
  auto* output = reinterpret_cast<float*>(model.vb.ptr);
  for (size_t v = 0; v < vertices; ++v) {
    double normal[3]{};
    if (normalKind == 1) {
      for (int c = 0; c < 3; ++c)
        for (int axis = 0; axis < 3; ++axis) normal[c] += matrix[4 * axis + c] * normals[v * 3 + axis];
      const double length = std::hypot(normal[0], normal[1], normal[2]);
      if (length > 0) for (double& value : normal) value /= length;
    }
    for (const auto& input : program.inputs) for (int c = 0; c < input.second; ++c) {
      float value = 0;
      if (input.first == "position") {
        double coordinate = matrix[12 + c];
        for (int axis = 0; axis < 3; ++axis) coordinate += matrix[4 * axis + c] * positions[v * 3 + axis];
        value = static_cast<float>(coordinate);
      } else if (input.first == "normal") value = static_cast<float>(normal[c]);
      else if (input.first == "uv" && rd32(mesh + 44)) value = uv[v * 2 + c];
      else if (input.first == "color") value = normalKind == 2 && c < 3 ? normals[v * 3 + c] : 1;
      *output++ = value;
    }
  }
  auto* outIndices = reinterpret_cast<uint32_t*>(model.ib.ptr);
  if (indexed) memcpy(outIndices, blob + rd32(mesh + 36), indexed * sizeof(uint32_t));
  else for (size_t i = 0; i < indices; ++i) outIndices[i] = uint32_t(i);
  model.parts[0].count = uint32_t(indices);
  double opacity;
  memcpy(&opacity, material + 72, sizeof opacity);
  if (model.opacityPtr) *model.opacityPtr = static_cast<float>(opacity);
  return true;
}

static void fxBeamImpl(World::Impl& w, const double from[3], const double to[3]) {
  // the page (marks.js railBeam): the core's beam record, rc_beam_build(from, to): core / glow / halo tubes and the helix line, each its own material, faded by age (core and glow k^2, spiral k)
  FxState& fx = fxOf(w); FxState::Beam& b = fx.beams[fx.beamNext]; fx.beamNext = (fx.beamNext + 1) % fx.beams.size();
  fxBeamEnd(w, b);
  const int len = rc_beam_build(from[0], from[1], from[2], to[0], to[1], to[2]); if (len <= 0) return;
  const uint8_t* rp = rc_model_ptr();
  if (fx.replayPools) {
    const uint32_t count = rd32(rp + 16);
    const auto* meshes = rp + 40 + 280 * rd32(rp + 12);
    const auto* materials = meshes + 48 * count;
    const uint32_t stride = rd32(rp + 4) >= 2 ? 104 : 88;
    const double origin[3]{};
    for (uint32_t i = 0; i < count && i < b.model.size(); ++i) {
      const auto* mesh = meshes + 48 * i;
      const auto* material = materials + stride * rd32(mesh + 12);
      if (updateBeamMesh(w, w.obj->models[b.model[i]], rp, mesh, material))
        fxNode(w, b.node[i], origin, nullptr, 1, 1, 1, true);
    }
    b.age = 0;
    b.life = .6;
    b.on = true;
    return;
  }
  const std::vector<uint8_t> rec(rp, rp + rd32(rp + 32)); const uint32_t nMeshes = rd32(rec.data() + 16), nNodes = rd32(rec.data() + 12), nMaterials = rd32(rec.data() + 20); const uint8_t* mshs = rec.data() + 40 + 280 * nNodes; const uint8_t* mats = mshs + 48 * nMeshes; const uint32_t matStride = rd32(rec.data() + 4) >= 2 ? 104 : 88; (void)nMaterials;
  const double zero[3] = {0, 0, 0};
  for (uint32_t k = 0; k < nMeshes; ++k) {
    const std::string id = "beam-" + std::to_string(fx.beamNext) + "-" + std::to_string(k);
    const int previous = k < b.model.size() ? b.model[k] : -1;
    const auto readMesh = [&](int reuse) {
      return objModelFromRecord(w, id, "beam", 1.0, false, false, nullptr, 0, nullptr, nullptr,
        nullptr, nullptr, (int)k, rec.data(), {}, -1, false, false, -1, reuse);
    };
    int model = readMesh(previous);
    if (previous >= 0) {
      if (model < 0) {
        model = readMesh(-1);
        if (model < 0) continue;
        objReleaseModel(w, previous);
        b.model[k] = model;
        w.obj->insts[b.node[k]].model = model;
        w.obj->modelOfObjectId[b.node[k]] = model;
      }
      fxNode(w, b.node[k], zero, nullptr, 1, 1, 1, true);
      continue;
    }
    if (model < 0) break;
    const int h = objAddNode(w, model, 1e5, 5);
    if (h < 0) break;
    b.model.push_back(model); b.node.push_back(h); b.spiral.push_back(rd32(mats + matStride * rd32(mshs + 48 * k + 12) + 40) == 4);
    const float* op = w.obj->models[(size_t)model].opacityPtr; b.base.push_back(op ? *op : 1.f); fxNode(w, h, zero, nullptr, 1, 1, 1, true);
  }
  b.age = 0; b.life = .6; b.on = true;
}

// The hook cable (hook-model.js): rc_hook_cable gives the chain links' matrices and the head's pose from the muzzle to the hook; each link is a node of the "link" shape, the head a node of the "head" shape.
static void fxHookImpl(World::Impl& w, const double from[3], const double to[3], double time, bool attached, int slot) {
  FxState& fx = fxOf(w); if (slot < 0 || slot > 63) return; if ((int)fx.hooks.size() <= slot) fx.hooks.resize((size_t)slot + 1); FxState::HookSet& hs = fx.hooks[(size_t)slot];
  if (hs.head < 0) {
    const int lm = objAddCoreModel(w, 8, false, 0, nullptr, nullptr, "link", nullptr, 0), hm = objAddCoreModel(w, 8, false, 0, nullptr, nullptr, "head", nullptr, 0); if (lm < 0 || hm < 0) return;
    hs.head = objAddNode(w, hm, 40.0, 1); for (int k = 0; k < 64; ++k) hs.links.push_back(objAddNode(w, lm, 40.0, 1));
  }
  const int count = rc_hook_cable(from[0], from[1], from[2], to[0], to[1], to[2], time, attached ? 1 : 0); const double* h = rc_hook_cable_head(); const float* L = rc_hook_cable_links(); const double away[3] = {0, -1e5, 0};
  fxNode(w, hs.head, h, h + 3, 1, 1, 1, true);
  for (int k = 0; k < 64; ++k) {
    if (k >= count) { fxNode(w, hs.links[(size_t)k], away, nullptr, 1, 1, 1, false); continue; }
    const float* m = L + k * 16; const double p[3] = {m[12], m[13], m[14]}; double sx = sqrt((double)m[0] * m[0] + (double)m[1] * m[1] + (double)m[2] * m[2]), sy = sqrt((double)m[4] * m[4] + (double)m[5] * m[5] + (double)m[6] * m[6]), sz = sqrt((double)m[8] * m[8] + (double)m[9] * m[9] + (double)m[10] * m[10]);
    if (sx < 1e-9) sx = 1; if (sy < 1e-9) sy = 1; if (sz < 1e-9) sz = 1;
    const double R[3][3] = {{m[0] / sx, m[4] / sy, m[8] / sz}, {m[1] / sx, m[5] / sy, m[9] / sz}, {m[2] / sx, m[6] / sy, m[10] / sz}}; double q[4]; quatFromRows(R, q);
    fxNode(w, hs.links[(size_t)k], p, q, sx, sy, sz, true);
  }
  hs.on = true;
}
static void fxHookEndImpl(World::Impl& w, int slot) {
  FxState& fx = fxOf(w); if (slot < 0 || slot >= (int)fx.hooks.size() || !fx.hooks[(size_t)slot].on) return; FxState::HookSet& hs = fx.hooks[(size_t)slot]; const double away[3] = {0, -1e5, 0}; fxNode(w, hs.head, away, nullptr, 1, 1, 1, false); for (int n : hs.links) fxNode(w, n, away, nullptr, 1, 1, 1, false); hs.on = false;
}

// Allocate effect pools on the gameplay device. Slots retain separate writable geometry and opacity.
// QRAZY_TRACE_MAP_LOAD: time and new pipelines since the previous warm-up lap.
struct WarmLap {
  const World::Impl& w;
  const bool on = getenv("QRAZY_TRACE_MAP_LOAD") != nullptr;
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  int pipelines = (int)w.st.pipelines;
  void operator()(const char* part) {
    if (!on) return;
    const auto now = std::chrono::steady_clock::now();
    logf("map-load warm=%s ms=%.1f pipelines=%d", part,
         std::chrono::duration<double, std::milli>(now - start).count(), (int)w.st.pipelines - pipelines);
    start = now;
    pipelines = (int)w.st.pipelines;
  }
};

static void prepareWeaponEffects(World::Impl& w) {
  FxState& fx = fxOf(w);
  if (fx.sparkModel >= 0) return;
  WarmLap lap{w};
  const double white[3] = {1, 1, 1};
  const std::vector<float> positions(QC_MARK_CLIP_VERTICES * 3);
  const std::vector<uint32_t> indices(QC_MARK_CLIP_DOUBLES - 1 - QC_MARK_CLIP_VERTICES * 5);
  for (size_t style = 0; style < fx.styles.size(); ++style) {
    const auto& spec = fx.styles[style];
    const auto pixels = radialTexture(spec.stops);
    const Image texture = makeTexture(w.c, pixels.data(), 128, 128, false);
    for (auto& slot : fx.marks[style]) {
      slot.model = objBasicModel(w, positions, {}, indices, nullptr, 0, 0, white, 1, true, nullptr, &texture);
      slot.node = objAddNode(w, slot.model, 2, spec.additive ? 4 : 3);
      fxNodeHide(w, slot.node);
    }
  }
  lap("marks");
  {
    const std::vector<uint8_t> tex = radialTexture({{0, {255, 255, 220, 1}}, {.3f, {255, 200, 80, .9f}}, {.7f, {255, 110, 20, .3f}}, {1, {0, 0, 0, 0}}});
    const std::vector<float> pos4 = {-1, 1, 0, 1, 1, 0, -1, -1, 0, 1, -1, 0}, uv4 = {0, 0, 1, 0, 0, 1, 1, 1}; const std::vector<uint32_t> idx = {0, 1, 2, 2, 1, 3};
    fx.sparkModel = objBasicModel(w, pos4, uv4, idx, tex.data(), 128, 128, white, 1.0, true);
    for (auto& sp : fx.sparks) { sp.node = objAddNode(w, fx.sparkModel, 2.0, 5); fxNodeHide(w, sp.node); }   // one shared model and material: sparks do not fade by opacity, they shrink
  }
  lap("sparks");
  for (size_t i = 0; i < fx.blasts.size(); ++i) {
    auto& blast = fx.blasts[i];
    blast.model = objAddCoreModel(w, 12, false, 0, nullptr, nullptr, "blast", nullptr, (int)i + 1);
    blast.smodel = objAddCoreModel(w, 15, false, 0, nullptr, nullptr, "splash", nullptr, (int)i + 101);
    if (blast.model >= 0) blast.node = objAddNode(w, blast.model, 2, 2);
    if (blast.smodel >= 0) blast.snode = objAddNode(w, blast.smodel, 2, 5);
    fxNodeHide(w, blast.node);
    fxNodeHide(w, blast.snode);
  }
  lap("blasts");
  const double origin[3] = {}, end[3] = {8192, 0, 0};
  for (int weapon : {4, 5, 8, 9}) {
    fxProjectileImpl(w, 0, weapon, origin, end, true);
    fxProjectileEndImpl(w, 0);
  }
  fxHookImpl(w, origin, end, 0, false, 0);
  fxHookEndImpl(w, 0);
  for (auto& beam : fx.beams) {
    fxBeamImpl(w, origin, end);
    fxBeamEnd(w, beam);
  }
  lap("projectiles-hook-beams");
}

static void fxUpdateImpl(World::Impl& w, double dt, const CameraIn& cam) {
  if (!w.fxp || !w.obj) return; FxState& fx = fxOf(w); const double away[3] = {0, -1e5, 0};
  for (size_t si = 0; si < fx.marks.size(); ++si) for (auto& s : fx.marks[si]) { if (!s.on) continue; s.age += dt;
    if (s.age >= s.life) { s.on = false; fxNode(w, s.node, away, nullptr, 1, 1, 1, false); continue; }
    if (float* op = w.obj->models[(size_t)s.model].opacityPtr) *op = (float)std::min(1.0, (s.life - s.age) / std::min(1.5, s.life / 2)); }   // marks.js: fades out over the last 1.5 s
  double R[3][3]; for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) R[r][c] = cam.view[r * 4 + c];   // the camera's world rotation: the transpose of the view's 3 x 3
  double cq[4]; quatFromRows(R, cq);
  for (auto& p : fx.sparks) { if (!p.on) continue; p.age += dt; if (p.age >= p.life) { p.on = false; fxNode(w, p.node, away, nullptr, 1, 1, 1, false); continue; }
    p.v[1] -= 700.0 * dt; for (int c = 0; c < 3; ++c) p.p[c] += p.v[c] * dt; const double k = p.size * (1 - p.age / p.life); fxNode(w, p.node, p.p, cq, k, k, k, true); }   // SPARK_GRAVITY 700, shrinking sprites facing the camera
  for (auto& b : fx.blasts) { if (!b.on) continue; b.age += dt; const double t = b.age / b.life;
    if (t >= 1) { b.on = false; fxNode(w, b.splash ? b.snode : b.node, away, nullptr, 1, 1, 1, false); continue; }
    if (b.splash) { const double* p = rc_splash_pose(b.at[0], b.at[1], b.at[2], b.normal[0], b.normal[1], b.normal[2], b.hasNormal ? 1 : 0, t, cq[0], cq[1], cq[2], cq[3]); const double pp[3] = {p[0], p[1], p[2]}, qq[4] = {p[3], p[4], p[5], p[6]};
      fxNode(w, b.snode, pp, qq, p[7], p[7], p[7], true); if (float* op = w.obj->models[(size_t)b.smodel].opacityPtr) *op = (float)p[8]; continue; }
    const double s = b.radius * (.3 + .7 * t); const int node = w.obj->insts[b.node].node; double* sc = (double*)rc_scene_array(A_SCALE); sc[node * 3] = sc[node * 3 + 1] = sc[node * 3 + 2] = s; if (float* op = w.obj->models[(size_t)b.model].opacityPtr) *op = (float)((b.ghost ? .35 : .8) * (1 - t)); }
  for (auto& b : fx.beams) { if (!b.on) continue; b.age += dt; const double k = 1 - b.age / b.life; if (k <= 0) { fxBeamEnd(w, b); continue; }
    for (size_t c = 0; c < b.model.size(); ++c) if (float* op = w.obj->models[(size_t)b.model[c]].opacityPtr) *op = (float)(b.base[c] * (b.spiral[c] ? k : k * k)); }
}
