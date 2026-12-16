#pragma once
// The browser's rule for animated map shaders whose stage images cannot be found (qlrace2 shader-animation.js coreScriptDef
// and lostAlphaTest). The core parses text and cannot know which images the host can load, so the text is settled first:
// - a stage without its image is dropped, instead of drawing a placeholder over the surface
// - a cutout (alphaFunc) stage without its image hides the surface
// - a shader left with no image at all is untouched and keeps the placeholder
#include <cctype>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace nc {

// Blanks the map lines in place. `shaders` holds the lowercase names the map uses.
inline void dropMissingStages(std::vector<uint8_t>& text, const std::set<std::string>& shaders,
                              const std::function<bool(const std::string&)>& imageExists) {
  struct Span { size_t at, end; };
  struct Stage { std::vector<Span> images; std::string map; bool special = false, animMap = false, alphaTest = false; };
  const size_t size = text.size();
  const auto space = [](uint8_t c) { return c <= 0x7f && std::isspace(c); };
  const auto lowered = [](std::string s) { for (char& c : s) c = (char)std::tolower((unsigned char)c); return s; };

  std::string name;
  std::vector<Stage> stages;
  Stage stage;
  bool animated = false, excluded = false, blockComments = true;
  int depth = 0;

  const auto finishShader = [&] {
    if (!animated || excluded || !shaders.count(name)) return;
    std::vector<const Stage*> lost;
    bool drawable = false, hidden = false;
    for (const Stage& s : stages) {
      if (s.images.empty()) continue;
      if (s.special || s.animMap || s.map.empty() || imageExists(s.map)) { drawable = true; continue; }
      lost.push_back(&s);
      hidden |= s.alphaTest;
    }
    if (lost.empty() || (!drawable && !hidden)) return;
    const auto blank = [&](const Stage& s) { for (const Span& i : s.images) for (size_t k = i.at; k < i.end; ++k) text[k] = ' '; };
    if (hidden) for (const Stage& s : stages) blank(s);
    else for (const Stage* s : lost) blank(*s);
  };

  const auto line = [&](size_t at, size_t end) {
    for (size_t k = at; k + 1 < end; ++k) if (text[k] == '/' && text[k + 1] == '/') { end = k; break; }
    while (at < end && space(text[at])) ++at;
    while (end > at && space(text[end - 1])) --end;
    if (at == end) return;
    const std::string whole(text.begin() + at, text.begin() + end);
    if (whole == "{") {
      if (depth == 0) { stages.clear(); animated = excluded = false; depth = 1; }
      else if (depth == 1) { stage = Stage(); depth = 2; }
      return;
    }
    if (whole == "}") {
      if (depth == 2) { stages.push_back(stage); depth = 1; }
      else if (depth == 1) { finishShader(); name.clear(); depth = 0; }
      return;
    }
    if (depth == 0) { name = lowered(whole); return; }
    std::string word[3];
    size_t p = 0;
    for (std::string& w : word) {
      while (p < whole.size() && space((uint8_t)whole[p])) ++p;
      while (p < whole.size() && !space((uint8_t)whole[p])) w += whole[p++];
    }
    const std::string key = lowered(word[0]), value = lowered(word[1]);
    if (depth == 1) {
      if (key == "deformvertexes") animated = true;
      else if (key == "skyparms" || key == "portal") excluded = true;
      return;
    }
    if (key == "map" || key == "clampmap") {
      stage.images.push_back({at, end});
      stage.special = value == "$lightmap" || value == "$whiteimage";
      if (value.empty() || value[0] != '$') stage.map = value;
    } else if (key == "animmap") {
      stage.images.push_back({at, end});
      stage.animMap = animated = true;
    } else if (key == "tcmod" || ((key == "rgbgen" || key == "alphagen") && value == "wave")) animated = true;
    else if (key == "alphafunc") stage.alphaTest = !value.empty();
  };

  // Lines as the core splits them: a closed block comment also ends the line.
  for (size_t at = 0; at < size;) {
    size_t end = at, next = size;
    for (; end < size; ++end) {
      if (text[end] == '\n') { next = end + 1; break; }
      if (!blockComments || text[end] != '/' || end + 1 >= size || text[end + 1] != '*') continue;
      size_t close = end + 2;
      while (close + 1 < size && !(text[close] == '*' && text[close + 1] == '/')) ++close;
      if (close + 1 < size) { next = close + 2; break; }
      blockComments = false;
    }
    line(at, end);
    at = next;
  }
}

}  // namespace nc
