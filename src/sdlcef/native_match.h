#pragma once

#include "include/cef_parser.h"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace QrazyNativeMatch {

inline constexpr std::size_t AssetHeader = 4096;

struct NativeMatch{bool start=false;const char* code="unsupported";bool stop=false;bool resume=false;bool menu=false;bool simop=false;bool soundfact=false;std::string forward;std::string cmdline;std::string error;};
inline bool NativeText(const std::string& s,size_t max){if(s.empty()||s.size()>max)return false;for(unsigned char c:s)if(c<32||c==127||c=='"')return false;return true;}
inline CefRefPtr<CefDictionaryValue> NativeAssetHeader(const std::filesystem::path& path){   /* QAS1 header: "QAS1", u32 json length, json with kind, key, size */
  std::ifstream in(path,std::ios::binary);unsigned char header[AssetHeader];if(!in.read(reinterpret_cast<char*>(header),sizeof(header))||memcmp(header,"QAS1",4))return nullptr;
  uint32_t len=0;memcpy(&len,header+4,4);if(len==0||len>AssetHeader-8)return nullptr;
  auto v=CefParseJSON(std::string(reinterpret_cast<char*>(header+8),len),JSON_PARSER_RFC);if(!v||v->GetType()!=VTYPE_DICTIONARY)return nullptr;return v->GetDictionary();
}
// A migrated map keeps the original key's QAS1 header as its index.
inline bool MapLeaf(const std::string& name){
  if(name.size()<5||name.size()>240||name.find_first_of("/\\:\"<>|?*")!=std::string::npos)return false;
  for(unsigned char c:name)if(c<32||c==127)return false;
  auto ext=name.substr(name.size()-4);
  for(char& c:ext)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext==".pk3";
}
inline std::filesystem::path MapPayload(const std::filesystem::path& index,const std::string& key){
  auto d=NativeAssetHeader(index);
  if(!d||d->GetString("kind")!="map"||d->GetString("key")!=key||d->GetInt("size")<=0)return {};
  std::error_code ec;
  const auto size=static_cast<uint64_t>(d->GetInt("size"));
  const auto stored=std::filesystem::file_size(index,ec);
  if(ec)return {};
  if(stored==AssetHeader+size)return index;
  const std::string name=d->GetString("pk3");
  if(stored!=AssetHeader||!MapLeaf(name))return {};
  auto path=index.parent_path()/std::filesystem::u8path(name);
  if(!std::filesystem::is_regular_file(std::filesystem::symlink_status(path,ec))||
     std::filesystem::file_size(path,ec)!=size||ec)return {};
  return path;
}
inline uint64_t NativePayloadSize(const std::filesystem::path& path){
  auto d=NativeAssetHeader(path);return d&&d->GetType("size")==VTYPE_INT?static_cast<uint64_t>(d->GetInt("size")):0;
}

/* Every stored funny-sounds / funny-special pack, found by the key in each stored file's header: the page adds packs without a client release. Newest first, so a newer revision wins. */
inline std::vector<std::string> NativeFunnyPacks(const std::filesystem::path& store){
  std::vector<std::pair<std::filesystem::file_time_type,std::string>> found;
  std::error_code ec;
  for(std::filesystem::directory_iterator it(store,ec),end;!ec&&it!=end;it.increment(ec)){
    std::error_code fec;if(it->path().extension()!=".asset"||!std::filesystem::is_regular_file(it->symlink_status(fec)))continue;
    auto d=NativeAssetHeader(it->path());if(!d||d->GetString("kind")!="sound")continue;
    const std::string key=d->GetString("key"),pack=key.substr(0,key.find('?'));
    if(pack.rfind("https://qrazy-oa-cache.invalid/funny-",0)!=0||pack.size()<4||pack.compare(pack.size()-4,4,".pk3")!=0)continue;
    const uint64_t size=NativePayloadSize(it->path());if(!size||it->file_size(fec)!=AssetHeader+size||fec)continue;
    const auto time=it->last_write_time(fec);found.emplace_back(time,it->path().string());
  }
  std::sort(found.begin(),found.end(),[](const auto& a,const auto& b){return a.first>b.first;});
  std::vector<std::string> out;for(auto& f:found)out.push_back(std::move(f.second));return out;
}

template <class AssetPath>
bool ParseNativeMatch(const std::string& json,AssetPath assetPath,const std::filesystem::path& fixDir,const std::filesystem::path& store,NativeMatch& out){
  auto value=CefParseJSON(json,JSON_PARSER_RFC);if(!value||value->GetType()!=VTYPE_DICTIONARY){out.error="not a JSON object";return false;}
  auto d=value->GetDictionary();const std::string op=d->GetString("op");
  if(op=="stop"){out.stop=true;return true;}
  if(op=="soundfact"){out.simop=true;out.soundfact=true;return true;}
  if(op=="soundpack"){   /* a sound pack for the running match; like soundfact it also applies behind the menu. The page's key becomes the stored file here: only that is forwarded. */
    const std::string key=d->GetString("key");std::string file;
    if(NativeText(key,2048))file=assetPath("sound",key).string();
    out.forward=R"({"op":"soundpack","file":")";
    if(NativeText(file,1024))for(char c:file){if(c=='\\')out.forward+='\\';out.forward+=c;}
    out.forward+="\"}";out.simop=true;out.soundfact=true;return true;}
  if(op=="respawn"||op=="mode"||op=="giveitem"||op=="stat"||op=="removepowerups"||op=="pose"||op=="openText"||op=="closeText"||op=="runack"||op=="ghost"||op=="watchsound"||op=="follow"||op=="capture"||op=="custommodel"||op=="custompickup"||op=="spray"){out.simop=true;return true;}   /* ops for the running sim, forwarded as they are: /kill or the respawn button, a mode / physics change */
  if(op=="cmd"){   /* a practice command for the core: 16 numbers and a text */
    auto in=d->GetType("in")==VTYPE_LIST?d->GetList("in"):nullptr;bool ok=d->HasKey("cmd")&&in&&in->GetSize()==16&&d->GetType("text")==VTYPE_STRING;
    for(size_t i=0;ok&&i<16;++i)ok=in->GetType(i)==VTYPE_INT||in->GetType(i)==VTYPE_DOUBLE;
    if(!ok){out.error="bad cmd";return false;}out.simop=true;return true;}
  if(op=="menu"){out.menu=true;return true;}   /* the page asks for the Esc menu: the same path as the player pressing Esc */
  if(op=="resume"){out.resume=true;return true;}   /* back from the menu into the same match */
  if(op!="start"){out.error="unknown op";return false;}out.start=true;
  const bool runway=d->GetType("runway")==VTYPE_BOOL&&d->GetBool("runway");   /* the built-in runway has no BSP: the core builds it */
  const std::string bsp=d->GetString("bsp");
  if(!runway&&(!NativeText(bsp,128)||bsp.rfind("maps/",0)!=0||bsp.size()<10||bsp.substr(bsp.size()-4)!=".bsp"||bsp.find("..")!=std::string::npos)){out.error="bad bsp";out.code="bsp";return false;}
  std::string cmd=runway?std::string("--sim --runway"):"--sim --bsp \""+bsp+"\"";
  if(d->GetType("hudFeed")==VTYPE_INT&&d->GetInt("hudFeed")==1)cmd+=" --hud-feed";
  if((d->GetType("audioFeed")==VTYPE_INT&&d->GetInt("audioFeed")==1)||(d->GetType("audioFeed")==VTYPE_DOUBLE&&d->GetDouble("audioFeed")==1))cmd+=" --audio-feed";
  auto assets=d->GetType("assets")==VTYPE_LIST?d->GetList("assets"):nullptr;int mounted=0;
  if(assets)for(size_t i=0;i<assets->GetSize()&&i<64;++i){
    if(assets->GetType(i)!=VTYPE_DICTIONARY)continue;
    auto a=assets->GetDictionary(i);const std::string kind=a->GetString("kind"),key=a->GetString("key");
    if(kind=="model"){   /* an item model: a single .glb at a virtual path; a model that is not stored is simply absent */
      const std::string vpath=a->GetString("path");if(!NativeText(vpath,128)||vpath.rfind("assets/models/",0)!=0||vpath.size()<20||vpath.substr(vpath.size()-4)!=".glb"||vpath.find("..")!=std::string::npos||vpath.find('=')!=std::string::npos||vpath.find('+')!=std::string::npos)continue;
      auto mp=assetPath(kind,key);std::error_code mec;if(mp.empty()||!std::filesystem::is_regular_file(mp,mec))continue;
      const uint64_t size=NativePayloadSize(mp);const std::string p=mp.string();if(!size||!NativeText(p,1024)||p.find('+')!=std::string::npos||p.find('@')!=std::string::npos)continue;
      const std::string payload="="+p+"@"+std::to_string(AssetHeader)+"+"+std::to_string(size)+std::string(1,34);
      cmd+=" --file "+std::string(1,34)+vpath+payload;
      // The page already resolved the model manifest. Preserve its logical name from the cache key.
      const std::string prefix="https://qrazy-model-cache.invalid/";
      const auto version=key.find("?v=",prefix.size());
      if(key.rfind(prefix,0)==0&&version!=std::string::npos&&key.substr(version+3)==vpath.substr(14)){
        const std::string name=key.substr(prefix.size(),version-prefix.size());
        if(!name.empty()&&name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")==std::string::npos)
          cmd+=" --file "+std::string(1,34)+"assets/models/by-name/"+name+".glb"+payload;
      }
      continue;
    }
    if(kind!="map"&&kind!="shader"&&kind!="texture"&&kind!="sound")continue;
    auto path=assetPath(kind,key);std::error_code ec;if(path.empty()||!std::filesystem::is_regular_file(path,ec)){out.error="asset not stored: "+kind;out.code="asset";return false;}
    const std::string p=path.string();if(!NativeText(p,1024)){out.error="asset path unusable";out.code="asset";return false;}
    const std::string oaShaders="https://qrazy-oa-cache.invalid/oa-shaders.pk3";
    const bool openArena=kind=="shader"&&(key==oaShaders||key.rfind(oaShaders+"?",0)==0);
    const bool pooled=kind=="shader"&&a->GetType("shaderTier")==VTYPE_INT&&a->GetInt("shaderTier")==0;
    cmd+=std::string(openArena?" --oa-pk3 ":pooled?" --pooled-pk3 ":" --pk3 ")+"\""+p+"@"+std::to_string(kind=="map"&&path.extension()!=".asset"?0:AssetHeader)+"\"";++mounted;
  }
  if(cmd.find(" --audio-feed")!=std::string::npos){
    for(const std::string& p:NativeFunnyPacks(store))
      if(NativeText(p,1024)&&cmd.find(p+"@")==std::string::npos)cmd+=" --funny-pk3 \""+p+"@"+std::to_string(AssetHeader)+"\"";
  }
  if(!mounted&&!runway){out.error="no assets";out.code="asset";return false;}
  if(d->GetInt("netFeed")==1){
    const std::string profile=d->GetString("profileId");
    if(!profile.empty()&&!NativeText(profile,23)){out.error="bad profile ID";return false;}
    cmd+=" --net-feed";
    if(!profile.empty())cmd+=" --profile-id \""+profile+"\"";
  }

  std::string name=d->GetString("name");if(!name.empty()){std::string clean;for(unsigned char c:name)if(clean.size()<32&&(isalnum(c)||c=='_'||c=='-'||c==' '))clean+=static_cast<char>(c);if(!clean.empty())cmd+=" --name \""+clean+"\"";}
  const std::string fixes=d->GetString("fixes");
  if(!fixes.empty()&&fixes.size()<=65536){std::error_code ec;auto dir=fixDir;std::filesystem::create_directories(dir,ec);auto file=dir/"map-fixes.json";std::ofstream f(file,std::ios::binary|std::ios::trunc);f.write(fixes.data(),static_cast<std::streamsize>(fixes.size()));f.close();const std::string p=file.string();if(NativeText(p,1024))cmd+=" --fixes \""+p+"\"";}
  if(d->GetType("settings")==VTYPE_DICTIONARY){auto st=d->GetDictionary("settings");   /* the player's settings: mouse, view, volume, voice, key binds (KeyboardEvent.code names) */
    auto number=[&](const char* key,double lo,double hi,double& v){auto t=st->GetType(key);if(t==VTYPE_DOUBLE)v=st->GetDouble(key);else if(t==VTYPE_INT)v=st->GetInt(key);else return false;return v>=lo&&v<=hi;};
    double v=0;
    if(number("sensitivity",0.01,100,v))cmd+=" --sens "+std::to_string(v);
    if(number("fov",30,150,v))cmd+=" --fov "+std::to_string(v);
    if(number("volume",0,1,v))cmd+=" --volume "+std::to_string(v);
    const std::string voice=st->GetString("voice");if(!voice.empty()&&voice.size()<=24&&voice.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")==std::string::npos)cmd+=" --voice "+voice;
    if(st->GetType("binds")==VTYPE_DICTIONARY){auto binds=st->GetDictionary("binds");CefDictionaryValue::KeyList keys;binds->GetKeys(keys);
      for(const auto& k:keys){const std::string action=k.ToString();if(binds->GetType(k)!=VTYPE_LIST||action.find_first_not_of("abcdefghijklmnopqrstuvwxyz")!=std::string::npos)continue;auto list=binds->GetList(k);std::string codes;
        for(size_t i=0;i<list->GetSize()&&i<4;++i){if(list->GetType(i)!=VTYPE_STRING)continue;const std::string code=list->GetString(i).ToString();if(code.empty()||code.size()>16||code.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789")!=std::string::npos)continue;if(!codes.empty())codes+=",";codes+=code;}
        if(!codes.empty())cmd+=" --bind "+action+"="+codes;}}
  }
  {const bool vql=d->GetType("vql")!=VTYPE_BOOL||d->GetBool("vql");if(!vql)cmd+=" --pql";if(d->GetString("weaponMode")=="s")cmd+=" --wmode s";if(d->GetType("hook")==VTYPE_BOOL&&d->GetBool("hook"))cmd+=" --hook";}   /* physics, weapon set (!s / !w) and hook-strafe of the match */
  out.cmdline=cmd;return true;
}

}  // namespace QrazyNativeMatch
