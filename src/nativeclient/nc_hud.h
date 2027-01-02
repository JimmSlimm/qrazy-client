// The in-match HUD: the render core's text engine writes one 2D draw list per frame (hud_list.hpp, NATIVE-CLIENT.md section 9) and this executor draws it with Vulkan.
// The executor reads only the list's bytes: rectangles, quads, rotated quads, triangles, glyph runs from the engine's dynamic R8 atlas, scissor and circle clips, three blend modes.
// What is shown, where, and what a click on it does is the core's to decide (CR_HUD_*, CR_POINTER, CR_UI_ACTION; NATIVE-CLIENT.md 12.10): this class sends it changes, raw facts and the pointer, and draws its answer.
#pragma once
#include "nc_vk.h"
#include "core_records.h"
#include <cstdint>
#include <string>
#include <vector>

namespace nc {
class ReplaySession;

// The game numbers one HUD frame needs. The sim fills them (hud_frame.hpp).
struct HudNumbers {
  double health = 100, armor = 0, ammo = -1;
  double barAmmo[16] = {};     // per bar weapon (core order: gauntlet, mg, sg, gl, rl, rg, pg, bfg, grapple): ammo, infinity = infinite, 0 when not owned
  double puLeft[8] = {};       // per drawn powerup: seconds left, infinity = no countdown
  int timerMs = -1, held = -1, speed = 0;
  uint32_t barOwned = 0, puCount = 0, puIndex[8] = {};
  int weaponInHand = 0, selected = 0, weaponState = 0; double cooldownMs = 0;   // the sim's weapon state: the weapon id drawn now, the wanted one, 0 ready / 1 firing / 2 dropping / 3 raising, ms to ready
};

// The core text field (text_tf_*, CORE-TEXT-FIELD-DESIGN.md 4.2): chat, team chat and the console. Keys come from the render thread's raw input; characters and IME text from the host window's message thread (queued).
namespace tf {
void setJsOut(void (*f)(const char* js));            // where the page messages (qrazyNativeTextState / qrazyNativeTextSubmit / qrazyNativeTextEscapeReleased) go: a script for the hidden page
// One key as a fact for the core (CR_TEXT_OP_KEY): `code` = its DOM name, plain / shifted = what the active layout makes of it, held = the modifiers really down (255 = not known), rate 0 = the system repeats keys itself.
struct Key { const char* code; bool down, repeat; uint8_t use, held; uint32_t plain, shifted, delayMs; float rate; };
void afterPointer();                                 // render thread: the core's HUD took pointer events, some may have been the field's
uint32_t key(const Key& key);                        // render thread: CR_TEXT_A_* bits
void keysUp();                                       // any thread: the keyboard was lost
void queueChar(uint32_t codepoint);                 // any thread: WM_CHAR (surrogates already combined) / the toolkit's text input
void queueCommit(const std::string& utf8);           // any thread: an IME result
void queuePreedit(const std::string& utf8, uint32_t curFrom, uint32_t curTo, uint32_t ulFrom, uint32_t ulTo);   // any thread: the IME composition (byte offsets); empty ends it
bool open(uint32_t mode, uint32_t hostId);           // render thread: the page's openText op
void close(uint32_t reason);
void frame(double dtMs);                             // render thread, once a frame: queued text input, events, the drag tick
uint32_t state();                                    // TF_STATE_* bits as of the last call (any thread)
bool composing();
void caretRect(float out[4]);                        // any thread: the caret in framebuffer px, as of the last draw
void reset();                                        // a new match: closed, queues empty
void hideView();                                     // closed; an open console and its unsent line are remembered (the view is going away: map change)
void restoreConsole();                               // render thread, view shown: opens the remembered console again
void setCaret(float x, float y, float w, float h);   // the Hud keeps the caret rect (framebuffer px) for the host
void pageClick(int element, int index);              // render thread: the core says a click was the page's: window.qrazyNativeClick({element,index})
void pageClick(int element, int index, double value);   // the same with x: how far along it
}

class Hud {
 public:
  Hud();
  ~Hud();
  // fontDir: Arimo.ttf, NotoSansArabic.ttf, NotoSansSymbols.ttf, JetBrainsMono.ttf, ArchivoBlack.ttf. assetsDir: hud-quads.table.bin and the PNG sheets it names (crosshairs, icons).
  bool init(const Context& c, VkRenderPass renderPass, const std::string& fontDir, const std::string& assetsDir, float pixelDensity = 1.f, bool privateText = false);   // pixelDensity: framebuffer pixels per window unit (Linux; Windows asks the system DPI)
  // Once per frame OUTSIDE the render pass: builds the list for this framebuffer size and applies its atlas data (page copies are transfer commands).
  // f: the caller fills in what the player's view is (CrHudFacts: yaw to minimap); size, time, numbers and the settings this class was given are added here. The arrays f points to must stay valid through the call.
  void prepare(VkCommandBuffer cb, int fbW, int fbH, const HudNumbers& n, CrHudFacts& f);
  bool restart();   // the core's HUD state starts over (a replay is opened)
  // The replay core has written the HUD frame block and its own elements (qc_rp_apply).
  void prepareReplay(VkCommandBuffer cb, int fbW, int fbH, ReplaySession& replay, double speed);
  // A loading frame (no match yet): only the loading screen, text + bar (fraction 0..1, < 0 no bar). Same call order as prepare / record; endLoading clears the element.
  void prepareLoading(VkCommandBuffer cb, int fbW, int fbH, const std::string& text, double fraction);
  void endLoading();
  void setLoading(const std::string& text, double fraction);
  // Inside the render pass, after everything else is drawn.
  void record(VkCommandBuffer cb, int fbW, int fbH);
  // The fading chat feed (box closed): lines joined by newlines (oldest first, in the game's chatLineText form: 0x01 + RRGGBB colour escapes, QL colour codes), drawn bottom-left. Empty = nothing drawn.
  void setChat(const std::string& joined);
  void setChatHistory(bool on);   // the '+chat held' view (page flag history): the lines in the engine's dark history box instead of the fading feed
  // The player's HUD layout from the page (its numbers by name; the core owns the names and the value rules) and the window's pixel ratio (the page's devicePixelRatio, 0 = keep).
  void setLayout(const std::vector<std::pair<std::string, double>>& fields);
  void setUiScale(float scale);
  void setPixelDensity(float density);   // Linux, render thread: the window moved to another desktop scale; glyphs are rasterised anew
  float uiScale() const;   // layout pixels -> framebuffer pixels (the page's devicePixelRatio)
  void setTimerStatus(const std::string& text);   // the timer's status line text from the page (runState)
  void setConsoleLook(double height, double opacity, double scale);   // con_height (0.1-1 of the picture), con_opacity, con_scale

  // The page's text elements (pickup, records, notices, players, race, clock, spectator / vote bars ... ): the engine owns them (text_hud_el_*); the page says what an element shows or that it is gone. `until` is on the clock of nowMs() (0 = until cleared).
  struct Element { int element = 0; uint32_t kind = 0, color = 0, color2 = 0, flags = 0, aux = 0; double elX = -1, elY = -1, elScale = 0, num = 0, d0 = 0, d1 = 0, d2 = 0, until = 0; std::string text; std::vector<std::string> links; };
  static double nowMs();
  void setElement(const Element& e);
  void clearElement(int element);
  void clearAllElements();
  // The pointer (CR_POINTER_*: down, move, up, wheel, leave), whenever the mouse is free: queued from any thread, sent to the core with the next frame. px / py in framebuffer pixels, wheel in notches (+ = up), mods 1 shift, 2 ctrl, 4 alt.
  // What a click meant comes back on the render thread and goes to the page (tf::pageClick) or opens a web address.
  void pointer(int kind, int button, double px, double py, uint32_t mods, double wheel);
  bool over() const;           // render thread: the same for this HUD's last frame (a replay has its own)
  static bool pointerOver();   // any thread: as of the last frame the pointer is on something clickable: a press there is not the game's
  bool minimapBox(float out[4]) const;   // framebuffer pixels, after prepare()
  uint32_t minimapWanted(bool& rotate) const;   // what the minimap needs this frame: 1 the view, 2 the trail
  void setSpeedometer(uint32_t mode);   // "speedometer": 0 off, 1-3 QL cg_speedometer styles (the engine draws them), 4 the Qrazy one (part of the core HUD)
  // The hold-Tab information board is the core's (text_tab_*): the page's JSON, and a clear (render thread). It is drawn by prepare, last.
  void tabSetJson(const std::string& json);
  void tabClear();
  // The log views: the open chat box (view 0) and the console (view 1) are the engine's scrollable, selectable text views. The page's operations arrive in order (render thread): 'c' clear, 'a' append (text, rgba, flags, group), 'r' repeat (n), 'p' pop, 'g' collapse (group, n = collapsed).
  void logOp(int view, char op, const std::string& text, uint32_t rgba, uint32_t flags, uint32_t group, uint32_t n);
  // Clippy (the page decides when: its qrazyNativeHud "clippy":{ms,text}): ms since he appeared, < 0 = not shown; text = the bubble (only sent when it changes; empty keeps the last).
  void setClippy(double ms, const std::string& text);
  uint32_t listBytes() const;
  uint32_t drawCount() const;
 private:
  struct Impl;
  Impl* m;
};

}  // namespace nc
