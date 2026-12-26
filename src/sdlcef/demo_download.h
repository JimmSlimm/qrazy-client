#pragma once
#include <atomic>
#include <cctype>
#include <memory>
#include <string>
#include <thread>
#include "include/cef_task.h"
#include "include/cef_download_handler.h"
#include <SDL3/SDL.h>

namespace DemoDownload {
inline bool TrustedBlob(const std::string& url,const std::string& origin) {
  const std::string prefix="blob:"+origin;  /* page origin, e.g. http://localhost:5173/ under --localhost */
  return url.size()>prefix.size() && url.compare(0,prefix.size(),prefix)==0;
}
inline bool ExportName(const std::string& name) {
  const auto dot=name.rfind('.');
  const auto extension=dot==std::string::npos?std::string():name.substr(dot);
  return dot!=std::string::npos && dot>0 && name.size()<=128 && (extension==".qdemo" || extension==".cfg" || extension==".json") &&
    name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-")==std::string::npos;
}
inline std::atomic<bool> active{false};
inline void (*log)(const char*)=nullptr;  /* save-step diagnostics; unset = silent */
inline std::atomic<unsigned> serial{0};
inline std::atomic<Uint64> beat{0};  /* last main-loop pass, ms */
inline void Note(const std::string& text){if(log)log(("export save: "+text).c_str());}
/* A save that never returns: say whether the main loop is still running or stuck with it. */
inline void Watch(unsigned id){
  if(!log)return;
  std::thread([id]{for(int seconds=3;seconds<=30;seconds*=10){
    SDL_Delay(seconds==3?3000:27000);
    if(!active||serial!=id)return;
    Note("dialog not returned after "+std::to_string(seconds)+" s, main loop last ran "+std::to_string(SDL_GetTicks()-beat.load())+" ms ago");
  }}).detach();
}
inline std::atomic<bool> boxed{false};  /* the "Saved to" message is up: the main loop waits on it, that is not a freeze */
/* For 30 s after a save starts: one line when the main loop stops running. */
inline void WatchLoop(){
  if(!log)return;
  const unsigned id=++serial;beat=SDL_GetTicks();
  std::thread([id]{for(int i=0;i<30;++i){
    SDL_Delay(1000);
    if(serial!=id)return;
    const Uint64 quiet=SDL_GetTicks()-beat.load();
    if(!boxed&&quiet>3000){Note("main loop has not run for "+std::to_string(quiet)+" ms");return;}
  }}).detach();
}
class SaveTask final : public CefTask {
 public:
  CefRefPtr<CefBeforeDownloadCallback> callback;
  std::string path;
  std::string extension;
  explicit SaveTask(CefRefPtr<CefBeforeDownloadCallback> value):callback(value){}
  void Execute() override {if(!path.empty()){callback->Continue(path,false);Note("path handed to the download");}active=false;}
 private:
  IMPLEMENT_REFCOUNTING(SaveTask);
};
inline void SDLCALL Chosen(void* userdata,const char* const* files,int) {
  std::unique_ptr<CefRefPtr<SaveTask>> task(static_cast<CefRefPtr<SaveTask>*>(userdata));
  Note(!files?std::string("dialog failed: ")+SDL_GetError():files[0]?"dialog returned a file":"dialog cancelled");
  if(files&&files[0]) {
    auto& path=(*task)->path;
    const auto& extension=(*task)->extension;
    path=files[0];
    bool has=path.size()>extension.size();
    for(size_t i=0;has&&i<extension.size();++i)
      has=std::tolower(static_cast<unsigned char>(path[path.size()-extension.size()+i]))==std::tolower(static_cast<unsigned char>(extension[i]));
    if(!has)path+=extension;
  }
  if(!CefPostTask(TID_UI,*task)){active=false;Note("could not post the result");}
}
inline void Save(SDL_Window* window,const std::string& name,CefRefPtr<CefBeforeDownloadCallback> callback) {
  if(active.exchange(true)){Note("refused, another save dialog is open");return;}
  auto task=new CefRefPtr<SaveTask>(new SaveTask(callback));
  (*task)->extension=name.substr(name.rfind('.'));
  static const SDL_DialogFileFilter filter{"Qrazy exports","qdemo;cfg;json"};
  beat=SDL_GetTicks();Note("dialog requested");Watch(++serial);
  SDL_ShowSaveFileDialog(Chosen,task,window,&filter,1,name.c_str());
  Note("dialog call returned to the client");
}
}
