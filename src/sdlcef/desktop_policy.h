#pragma once
#include <algorithm>
#include <cmath>
#include <string>
namespace DesktopPolicy {
inline bool ShutdownReady(bool requested,bool completed){return requested&&completed;}
inline bool AllowCloseAction(bool closing,bool recovery,bool loading,bool captured,bool focused,bool hidden){
  return !closing&&!recovery&&!loading&&!captured&&focused&&!hidden;
}
// The page copies text during a match too (/viewpos), so a captured mouse or a shown match does not refuse it; the window must have the keyboard focus.
inline bool AllowClipboardWrite(bool closing,bool recovery,bool loading,bool window_focused,bool hidden,const std::string& text){
  return !closing&&!recovery&&!loading&&window_focused&&!hidden&&text.size()<=1048576&&text.find('\0')==std::string::npos;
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
