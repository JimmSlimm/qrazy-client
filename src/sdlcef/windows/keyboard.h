#include "../keyboard.h"
int NativeKeyCode(const SDL_KeyboardEvent& event) {
  return event.raw ? event.raw : static_cast<int>(MapVirtualKeyW(PageKeys::VirtualKey(event.scancode),MAPVK_VK_TO_VSC_EX));
}
int MouseModifiers() {
  int mod = PageKeys::Modifiers(SDL_GetModState()); Uint32 buttons = SDL_GetMouseState(nullptr,nullptr);
  if (buttons & SDL_BUTTON_LMASK) mod |= EVENTFLAG_LEFT_MOUSE_BUTTON;
  if (buttons & SDL_BUTTON_RMASK) mod |= EVENTFLAG_RIGHT_MOUSE_BUTTON;
  if (buttons & SDL_BUTTON_MMASK) mod |= EVENTFLAG_MIDDLE_MOUSE_BUTTON;
  return mod;
}
void Keyboard(Client* client, const SDL_KeyboardEvent& event) {
  if (!client->browser) return;
  const bool down = event.type == SDL_EVENT_KEY_DOWN;
  if (PageKeys::TakeWindowShortcut(event, window, [&] { client->Release("shortcut-close"); closing = true; })) return;
  if(client->recovering){if(down&&!event.repeat&&event.scancode==SDL_SCANCODE_R)client->Retry();return;}
  if(client->loading)return;
  if(native_window)return; // the CEF child window receives keys itself
  // SDL can receive focus before the asynchronous browser exists. Reconcile
  // CEF focus when a real foreground keyboard event reaches the host.
  if(!Focused())return;
  client->browser->GetHost()->SetFocus(true);
  if(PageKeys::TakeClipboardShortcut(event,client->browser,!captured&&Focused(),client->selection))return;
  // CEF 154 converts native_key_code directly through NativeKeycodeToDomCode.
  // Windows expects the hardware scan code (including E0/E1), not WM_KEY LPARAM.
  PageKeys::Send(client->browser->GetHost(),event,NativeKeyCode(event));
}
