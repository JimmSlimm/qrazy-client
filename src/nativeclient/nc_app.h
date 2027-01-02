// The client application loop. Standalone: host = null (own window, Esc quits). Embedded: host = the CEF host's main window; hostVisible says when the native view is the one showing, hostStop ends the loop.
#pragma once
#include "nc_vk.h"
#include "nc_replay.h"
#include "nc_page_object.h"
#include <atomic>
#include <memory>
#include <string>

#if defined(NC_WINDOWS)
typedef HWND NativeWindow;
#else
struct SDL_Window; union SDL_Event;
typedef SDL_Window* NativeWindow;
int appPointerEvent(SDL_Window* window, const SDL_Event& e, bool replay = false);   // a mouse event for the HUD, before appOnSdlEvent: as appPointer (an event that is not the mouse's: 0)
void appOnSdlEvent(const SDL_Event& e);   // the host forwards its keyboard / mouse / focus events (any thread)
void appInputService();                   // Linux embedded: every host loop pass, on the thread that calls appOnSdlEvent
bool appCaptureWanted();                  // the native view wants relative mouse mode: the host applies it on its main thread
bool appTextInputWanted();                // a text box is open: the host runs SDL_StartTextInput (else SDL_StopTextInput) on its main thread
#endif

void appSetProgramDir(const std::string& dir);   // dev action only: the standalone program's folder, where F10 writes world-report.txt (the embedded client never sets it)
void appSetAssetsDir(const std::string& dir);   // the folder with fonts/ and hud/ (the client's own files); standalone uses the dev paths
void appSetMenuFrame(void (*callback)(const uint8_t*, int, int));
void appSetMenuRequest(void (*f)());                                // embedded: called (on the render thread) when the player presses Esc; the host shows the page's menu
void appSetTabCallback(void (*f)(bool down));                      // embedded: Tab went down / up in the native view; the host passes it to the page, which reports the information board
void appSetBoard(const std::string& json);                          // embedded: the page's information board message (any thread): {"held":bool,"snap":{...}}
bool appTakePoseRequest();   // embedded: true once after the page asked for the pose (op "pose"); the host then pushes qrazyNativePose at once
bool appGetPose(double out[14]);   // as of the last frame, false before the first: eye x, y, z, view yaw, pitch (radians, the sim's axes), feet x, y, z, velocity x, y, z, on ground (0/1), crouched (0/1), held weapon
bool appPoseScript(std::string& js);   // the window.qrazyNativePose(...) call for that frame, with its movers; false before the first
void appClearOps();      // drop ops of an earlier match; call before starting one
bool appTakeStarted();   // true once after the match loaded its map
#if !defined(_WIN32)
bool appSurfaceHeld();   // true while the match may own the host window's Vulkan surface, any thread
#endif
uint32_t appPresentCount();   // frames presented so far, any thread
bool appHudFeed();
bool appAudioFeed();
void appHudReady();
void appSetSettings(const std::string& json);   // embedded: the player's settings from the page (qrazyNativeSettings), any thread
bool appCursor();   // the mouse is free (chat / console open, or a clickable element on screen)
void appSetPageHud(const std::string& json);    // embedded: chat lines and the typing line from the page (qrazyNativeHud), any thread
void appSetSimOut(void (*f)(const char* json));   // embedded: the sim events the page may want for its HUD texts (pickups, deaths, run events ...): {"t": timerMs, "events": [...]}
int appPointer(int kind, int button, double px, double py, unsigned mods, double notches);   // the free mouse on the HUD, for the core (kind: CR_POINTER_* 0 down, 1 move, 2 up, 3 wheel, 4 left; framebuffer px). 1: on something clickable, a press is not the game's
void appGive(std::shared_ptr<nc::PageObject> object);   // embedded: something the page gave the running match, also behind the menu; any thread
void appSimOp(const std::string& json);   // embedded: an op of the page for the running sim (respawn, mode, cmd ...), any thread; applied before the next tick
bool appTyping();   // a text box (chat / console) is open: the page takes the keyboard
// The core's text field (chat / team chat / console). Text input reaches it from the host window's thread; the keys come from raw input on the render thread.
void appSetJsOut(void (*f)(const char* js));   // scripts for the hidden page: qrazyNativeTextState({open,mode,reason}), qrazyNativeTextSubmit({mode,text}), qrazyNativeTextEscapeReleased()
void appTextUnit(unsigned utf16Unit);          // WM_CHAR (any thread; surrogates combined)
void appTextCommit(const char* utf8);          // an IME result
void appTextPreedit(const char* utf8, unsigned curFrom, unsigned curTo, unsigned ulFrom, unsigned ulTo);   // the IME composition (UTF-8 byte offsets); empty ends it
bool appTextComposing();
bool appCaretRect(float out[4]);               // the caret in framebuffer px (valid while composing), false before the first draw
int appRun(int argc, char** argv, NativeWindow host, const std::atomic<bool>* hostVisible, const std::atomic<bool>* hostStop, std::atomic<int>* hostFrameCap = nullptr, const std::atomic<int>* hostBackgroundCap = nullptr);

namespace nc { struct FileSource; }
// The host owns view visibility. These operations are consumed by the render thread.
void appOpenReplay(nc::ReplayOpen replay, nc::FileSource files);
void appClockReplay(int id, nc::ReplayClock clock);
void appCloseReplay(int id = 0);
void appResetReplay();
bool appReplayActive();
bool appReplayHand();
void appReplayPointer(int kind, int button, double x, double y, unsigned mods = 0, double wheel = 0);   // as appPointer, but for the replay's copy of the core: all of the free mouse, it says what it means
void appReplayKey(int action, double seekBy = 0);
void appReplayTextKey(int scan, bool down, bool repeat);   // the console key, and every key while appTyping()
// A key (platform scan code), mouse button (1000 + DOM button) or wheel notch (1100 up, 1101 down) the replay has no use for: goes to the page.
// True: taken (false while a text box is open, or for a release whose press the page never got).
bool appReplayPageKey(int code, bool down, bool repeat);
void appReplayReleasePageKeys();   // focus lost
void appReplayText(int id, bool team);   // the page's {op:'text'}
void appReplaySettings(int id, std::string settings);   // the page's settings while a replay is open
void appReplayLog(int id, std::string json);   // {log:[[view,op,...]]} for the replay's console
