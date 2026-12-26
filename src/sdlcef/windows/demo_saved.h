/* Windows: every file the game saves (demo, cfg, HUD json) goes straight to the Downloads folder, with no "Save as" window (on some PCs that window froze the whole game, cause unknown).
   Afterwards a message says where the file is and offers to open the folder. */
#pragma once
#include <string>
#include <windows.h>
#include <shellapi.h>
#include <SDL3/SDL.h>

namespace DemoSaved {
/* A free path in Downloads ("name (2).ext" when taken, never overwriting); empty when there is no such folder. name: a plain file name with an extension. */
inline std::string Path(const std::string& name) {
  const char* folder=SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
  const auto dot=name.rfind('.');
  if(!folder||dot==std::string::npos)return {};
  const std::string base=name.substr(0,dot),extension=name.substr(dot);
  std::string path=std::string(folder)+name;
  for(int n=2;n<1000&&SDL_GetPathInfo(path.c_str(),nullptr);++n)path=std::string(folder)+base+" ("+std::to_string(n)+")"+extension;
  return path;
}
/* Explorer with the file selected, started as its own process. */
inline void OpenFolder(const std::string& path) {
  const int size=MultiByteToWideChar(CP_UTF8,0,path.c_str(),-1,nullptr,0);
  if(size<=1)return;
  std::wstring wide(static_cast<size_t>(size),L'\0');
  MultiByteToWideChar(CP_UTF8,0,path.c_str(),-1,&wide[0],size);
  wide.pop_back();
  const std::wstring arguments=L"/select,\""+wide+L"\"";
  ShellExecuteW(nullptr,L"open",L"explorer.exe",arguments.c_str(),nullptr,SW_SHOWNORMAL);
}
/* Main thread. path empty = the save failed. */
inline void Show(SDL_Window* window,const std::string& path) {
  const std::string text=path.empty()?std::string("The file could not be saved to your Downloads folder."):"Saved to:\n"+path;
  const SDL_MessageBoxButtonData buttons[]={{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT|SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT,0,"OK"},{0,1,"Open folder"}};
  const SDL_MessageBoxData box{path.empty()?SDL_MESSAGEBOX_ERROR:SDL_MESSAGEBOX_INFORMATION,window,"Qrazy",text.c_str(),path.empty()?1:2,buttons,nullptr};
  int chosen=0;
  if(SDL_ShowMessageBox(&box,&chosen)&&chosen==1)OpenFolder(path);
}
}
