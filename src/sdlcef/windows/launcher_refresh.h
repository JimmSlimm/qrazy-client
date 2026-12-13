#pragma once
#include "updater_control.h"
#include <fstream>
#include <sstream>

namespace Production {
inline bool SameLauncherFile(const std::filesystem::path& a,const std::filesystem::path& b) {
  std::error_code error;
  if(std::filesystem::file_size(a,error)!=std::filesystem::file_size(b,error)||error)return false;
  std::ifstream first(a,std::ios::binary),second(b,std::ios::binary);
  std::ostringstream x,y;x<<first.rdbuf();y<<second.rdbuf();
  return x.str()==y.str();
}
// The launcher sits outside the runtime folder that updates replace, so a newer one
// ships inside the runtime and is swapped in here. A running exe can be renamed.
inline void RefreshLauncher(const std::filesystem::path& base,const std::filesystem::path& runtime) {
  std::error_code error;
  const auto fresh=runtime/L"Qrazy-launcher.exe",live=base/L"Qrazy.exe",staged=base/L"Qrazy.exe.new",previous=base/L"Qrazy.exe.old";
  if(!NoLinks(fresh)||!NoLinks(live)||!NoLinks(staged)||!NoLinks(previous)||
     !std::filesystem::is_regular_file(fresh,error)||!std::filesystem::is_regular_file(live,error)||
     SameLauncherFile(fresh,live))return;
  std::filesystem::remove(previous,error);if(error)return;
  std::filesystem::remove(staged,error);if(error)return;
  std::filesystem::copy_file(fresh,staged,std::filesystem::copy_options::overwrite_existing,error);
  if(error)return;
  std::filesystem::rename(live,previous,error);
  if(error){std::filesystem::remove(staged,error);return;}
  std::filesystem::rename(staged,live,error);
  if(error){std::error_code undo;std::filesystem::rename(previous,live,undo);std::filesystem::remove(staged,undo);}
}

}
