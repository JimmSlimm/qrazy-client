#pragma once
// Which keys the client acts on itself, decided once for Windows and Linux. No SDL and no Chromium here: each event source fills in a Key.
namespace Shortcuts {
struct Key {
  int code = 0;   // Windows virtual key code, also on Linux
  bool down = false, repeat = false, ctrl = false, alt = false, super = false;
  bool FirstPress() const { return down && !repeat; }
};
enum class Window { None, Close, Fullscreen };
// Alt+F4 and Alt+Enter. The client keeps every edge of these from the page and acts on the first press.
inline Window ForWindow(const Key& key) {
  if (key.alt && !key.ctrl && key.code == 0x73) return Window::Close;
  if (key.alt && key.code == 0x0d) return Window::Fullscreen;
  return Window::None;
}
enum class Clipboard { None, Copy, Cut, Paste };
// Ctrl+C, Ctrl+X and Ctrl+V. Without a selection in the page, copy and cut belong to the page: the console's selection is drawn by the game, not by Chromium.
inline Clipboard ForClipboard(const Key& key, bool page_has_keyboard, bool has_selection) {
  if (!key.FirstPress() || !key.ctrl || key.alt || key.super || !page_has_keyboard) return Clipboard::None;
  if (key.code == 'V') return Clipboard::Paste;
  if (key.code == 'C' && has_selection) return Clipboard::Copy;
  if (key.code == 'X' && has_selection) return Clipboard::Cut;
  return Clipboard::None;
}
}
