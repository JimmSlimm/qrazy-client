#pragma once
// What the client lets the page (and links on it) do, decided once for Windows and Linux.
#include <cctype>
#include <string>
#include <vector>
#include "include/cef_frame.h"
#include "include/cef_parser.h"
namespace PageRules {
// The one address the game page may come from. PrivateDev and PlainDev: --localhost with and without the private https profile (Linux always has it).
enum class Site { Live, PrivateDev, PlainDev };
inline bool Trusted(const CefString& url, Site site) {
  CefURLParts parts;
  if (!CefParseURL(url, parts) || !CefString(&parts.username).empty() || !CefString(&parts.password).empty()) return false;
  if (site == Site::PrivateDev)
    return CefString(&parts.scheme) == "https" && CefString(&parts.host) == "qrazy.localhost" &&
      CefString(&parts.port) == "5173";
  if (site == Site::PlainDev)
    return CefString(&parts.scheme) == "http" && CefString(&parts.host) == "localhost" &&
      CefString(&parts.port) == "5173";
  return CefString(&parts.scheme) == "https" && CefString(&parts.host) == "qrazy-game.onrender.com" &&
    (CefString(&parts.port).empty() || CefString(&parts.port) == "443");
}
// scheme://host[:port]
inline std::string Origin(const CefString& url) {
  CefURLParts parts;
  if (!CefParseURL(url, parts)) return "";
  std::string origin = CefString(&parts.scheme).ToString() + "://" + CefString(&parts.host).ToString();
  if (!CefString(&parts.port).empty()) origin += ":" + CefString(&parts.port).ToString();
  return origin;
}
// URLs the client may open in the real browser for Steam sign-in: the game's /auth/steam/ pages (`trusted`: the URL is the game's) or Steam's OpenID page.
inline bool SteamExternalUrl(const CefString& url, bool trusted) {
  CefURLParts parts;
  if (!CefParseURL(url, parts)) return false;
  const std::string path = CefString(&parts.path).ToString();
  if (trusted) return path.rfind("/auth/steam/", 0) == 0;
  return CefString(&parts.scheme) == "https" && CefString(&parts.host) == "steamcommunity.com" &&
    CefString(&parts.username).empty() && CefString(&parts.password).empty() && path.rfind("/openid/", 0) == 0;
}
// A link the player clicked may open in the real browser: web addresses without a user name or password.
inline bool WebLink(const CefString& url) {
  CefURLParts parts;
  if (!CefParseURL(url, parts) || CefString(&parts.host).empty() ||
      !CefString(&parts.username).empty() || !CefString(&parts.password).empty()) return false;
  const auto scheme = CefString(&parts.scheme).ToString();
  return scheme == "https" || scheme == "http";
}
// The file types ("ext;ext") a page's file input asks for: ".ext" entries and a few known MIME types. False for anything else and for program files.
inline bool PickerPattern(const std::vector<CefString>& filters,std::string& pattern){
  static const char* denied[]={"exe","dll","bat","cmd","com","scr","msi","ps1","vbs","js","jse","wsf","lnk","reg","hta","jar","sh","pif","cpl",
    "desktop","appimage","so","run","bin",   // programs on Linux, refused on both
  };
  std::vector<std::string> exts;
  auto add=[&](const std::string& e)->bool{
    if(e.empty()||e.size()>8)return false;
    for(char c:e)if(!std::isalnum(static_cast<unsigned char>(c))&&c!='_')return false;
    for(const char* d:denied)if(e==d)return false;
    for(const auto& x:exts)if(x==e)return true;
    exts.push_back(e);return true;
  };
  if(filters.empty())return false;
  for(const auto& entry:filters){
    std::string f=entry.ToString();for(char& c:f)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if(f.size()>1&&f[0]=='.'){if(!add(f.substr(1)))return false;}
    else if(f=="image/*"){for(const char* e:{"png","jpg","jpeg","gif","webp","bmp"})add(e);}
    else if(f=="image/png"){add("png");}
    else if(f=="image/jpeg"){add("jpg");add("jpeg");}
    else if(f=="image/gif"){add("gif");}
    else if(f=="image/webp"){add("webp");}
    else if(f=="image/bmp"){add("bmp");}
    else if(f=="model/gltf-binary"){add("glb");}
    else if(f=="application/json"){add("json");}
    else return false;
  }
  if(exts.empty())return false;
  for(size_t i=0;i<exts.size();i++){if(i)pattern+=';';pattern+=exts[i];}
  return true;
}
}
