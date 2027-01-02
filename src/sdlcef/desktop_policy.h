#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
namespace DesktopPolicy {
inline bool ShutdownReady(bool requested,bool completed){return requested&&completed;}
// The player's own click, Enter or Space in the page, seen by the client itself: what a page cannot make up. It counts once, for 2 seconds.
class PlayerAction {
  std::atomic<std::uint64_t> at_{0};
 public:
  void Note(std::uint64_t now_ns){at_=now_ns;}
  void Forget(){at_=0;}
  bool Take(std::uint64_t now_ns){const auto at=at_.exchange(0);return at&&now_ns-at<=2'000'000'000ull;}
};
// The client at the moment the page asks for an op.
struct Situation {
  bool closing=false,recovering=false,loading=false;
  bool window_focused=false;   // the game window has the keyboard, whatever it shows
  bool page_input=false;       // and the page gets that input with a free mouse: no captured mouse, no native match or replay in front
  bool dialog=false;           // a file window is open
  bool hidden=false;           // the Linux self-check without a visible window
  bool dev=false;              // a development build or --localhost
  bool player_acted=false;     // PlayerAction, taken for an op that NeedsPlayer
};
// Closes Qrazy, so a page can never do it by itself.
inline bool NeedsPlayer(const std::string& op){return op=="update-install"||op=="restart-game";}
// Whether the page may close Qrazy now. Asked again when an installation is prepared, which takes seconds: the player may be somewhere else by then.
inline bool MayClose(const Situation& now){return !now.closing&&!now.recovering&&!now.loading&&!now.hidden&&now.page_input;}
// `code` is for the website, which words the message itself (desktop-host.js there); `text` is for a website that does not know the code. Codes never change.
struct Refused {
  const char* code=nullptr; const char* text=nullptr;
  explicit operator bool() const {return code!=nullptr;}
};
/* Whether an op may run now: every permission check of the page's ops, the same on Windows and Linux. Safety only: whether an action makes sense in the menu,
   in a match or during a replay is the website's decision. Not here: the mouse capture (`capture`). */
inline Refused Refusal(const std::string& op,const Situation& now){
  constexpr Refused not_ready{"not-ready","Qrazy is loading or closing; try again"};
  if(now.dev&&op.rfind("update-",0)==0)return {"dev-build","Updates are disabled in the development client"};
  const bool dialog=op=="file.pick"||op=="file.save";
  // Acts on the player's desktop: only for the page that is shown, in the window in front.
  if(dialog||op=="clipboard-write"||op=="open-folder"||op=="fullscreen-toggle"||NeedsPlayer(op)){
    if(now.closing||now.recovering||now.loading)return not_ready;
    if(!now.window_focused||now.hidden)return {"no-focus","Click the Qrazy window and try again"};
  }
  if(dialog&&now.dialog)return {"window-open","Another file window is already open"};
  if(NeedsPlayer(op)&&!(now.player_acted&&MayClose(now)))return {"no-player-action","Click the button in Qrazy to continue"};
  if(op=="refresh-game"&&(now.closing||now.loading||now.hidden))return not_ready;   // also from the card of a failed load
  if(op=="steam-start"&&now.closing)return not_ready;
  if(now.hidden&&op.size()>4&&op.compare(op.size()-4,4,"-set")==0)return not_ready;   // the self-check keeps the player's settings
  return {};
}
// Text the page sends: at most 1 MiB, no NUL.
inline bool ValidText(const std::string& text){return text.size()<=1048576&&text.find('\0')==std::string::npos;}
inline bool ValidSteamCode(const std::string& code){
  return code.size()>=32&&code.size()<=64&&std::all_of(code.begin(),code.end(),[](char c){
    return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_';});
}
// How many arguments an asset operation takes; -1: no such operation. The worker checks the arguments themselves.
inline int AssetArguments(const std::string& operation){
  static const std::map<std::string,int> operations={{"has",2},{"hasMaps",1},{"openRead",2},{"readChunk",1},{"readBinary",1},{"closeRead",1},{"beginWrite",1},{"writeChunk",2},{"finishWrite",1},{"abortWrite",1}};
  const auto it=operations.find(operation);
  return it==operations.end()?-1:it->second;
}
// A status report from the page. Only size and characters count: the client acts on phase "error" alone (it frees the mouse), any other word is harmless.
// Lengths count UTF-16 units, as the page does.
inline bool ValidStatus(const std::u16string& phase,const std::u16string& stage,const std::u16string& recovery,
                        const std::u16string& message,const std::u16string& code,const std::u16string& details){
  const auto text=[](const std::u16string& value,size_t limit){
    return value.size()<=limit&&std::none_of(value.begin(),value.end(),[](char16_t c){return (c<0x20&&c!=u'\t'&&c!=u'\n'&&c!=u'\r')||c==0x7f;});
  };
  return text(phase,32)&&text(stage,32)&&text(recovery,32)&&text(message,500)&&text(code,80)&&text(details,2000);
}
struct RecoveryState {
  bool recovering=false,loading=true;
  void BeginLoad(){recovering=false;loading=true;}
  void FailLoad(){recovering=true;loading=false;}
  bool FinishLoad(bool trusted,int code){
    if(!trusted||!loading||recovering||code>=400)return false;
    loading=false;return true;
  }
};
struct Bounds {int x,y,width,height;};
inline Bounds RestoreBounds(Bounds saved,Bounds display) {
  saved.width=std::min(std::clamp(saved.width,640,8192),std::max(1,display.width));
  saved.height=std::min(std::clamp(saved.height,480,8192),std::max(1,display.height));
  saved.x=std::clamp(saved.x,display.x,display.x+std::max(0,display.width-saved.width));
  saved.y=std::clamp(saved.y,display.y,display.y+std::max(0,display.height-saved.height));
  return saved;
}
inline float PixelScale(int logical,int pixels) {
  return logical>0&&pixels>0?static_cast<float>(pixels)/logical:1.f;
}
inline bool AllowInput(bool closing,bool recovery,bool loading) {return !closing&&!recovery&&!loading;}
}
