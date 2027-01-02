#pragma once

#include "include/cef_parser.h"
#include "nc_coreload.h"
#include "nc_page_object.h"
#include "nc_vk.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace QrazyNativeMatch {

inline constexpr std::size_t AssetHeader = 4096;

struct NativeMatch{bool start=false;std::string code="unsupported";bool stop=false;bool resume=false;bool menu=false;bool simop=false;bool soundfact=false;std::string forward;std::string cmdline;std::string error;std::shared_ptr<nc::PageObject> object; /* for the running match, also behind the menu */};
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

/* Every stored asset of a kind whose key, up to a '?', starts with prefix and ends with suffix, found by the key in each stored file's header: the page adds packs without a client release. Newest first, so a newer revision wins. */
inline std::vector<std::string> NativePacks(const std::filesystem::path& store,const std::string& kind,const std::string& prefix,const std::string& suffix){
  std::vector<std::pair<std::filesystem::file_time_type,std::string>> found;
  std::error_code ec;
  for(std::filesystem::directory_iterator it(store,ec),end;!ec&&it!=end;it.increment(ec)){
    std::error_code fec;if(it->path().extension()!=".asset"||!std::filesystem::is_regular_file(it->symlink_status(fec)))continue;
    auto d=NativeAssetHeader(it->path());if(!d||d->GetString("kind").ToString()!=kind)continue;
    const std::string key=d->GetString("key"),pack=key.substr(0,key.find('?'));
    if(pack.rfind(prefix,0)!=0||pack.size()<suffix.size()||pack.compare(pack.size()-suffix.size(),suffix.size(),suffix)!=0)continue;
    const uint64_t size=NativePayloadSize(it->path());if(!size||it->file_size(fec)!=AssetHeader+size||fec)continue;
    const auto time=it->last_write_time(fec);found.emplace_back(time,it->path().string());
  }
  std::sort(found.begin(),found.end(),[](const auto& a,const auto& b){return a.first>b.first;});
  std::vector<std::string> out;for(auto& f:found)out.push_back(std::move(f.second));return out;
}

inline std::string NativeDataFile(const std::filesystem::path& dir,const char* name,const std::string& text){
  std::error_code ec;std::filesystem::create_directories(dir,ec);const auto file=dir/name;
  std::ofstream f(file,std::ios::binary|std::ios::trunc);f.write(text.data(),static_cast<std::streamsize>(text.size()));f.close();return file.string();
}

inline std::string PlanText(const CrPageText& t){return t.data?std::string(reinterpret_cast<const char*>(static_cast<uintptr_t>(t.data)),t.size):std::string();}

/* The client's own options, and what each may be given. A row with any other option is left out: a core cannot reach an option that is not listed here. */
inline bool PlanOption(uint32_t what,const std::string& option){
  static const struct{uint32_t what;const char* name;} known[]={
    {CR_PAGE_FLAG,"--sim"},{CR_PAGE_FLAG,"--runway"},{CR_PAGE_FLAG,"--hud-feed"},{CR_PAGE_FLAG,"--audio-feed"},{CR_PAGE_FLAG,"--net-feed"},{CR_PAGE_FLAG,"--pql"},{CR_PAGE_FLAG,"--hook"},
    {CR_PAGE_VALUE,"--bsp"},{CR_PAGE_VALUE,"--profile-id"},{CR_PAGE_VALUE,"--name"},{CR_PAGE_VALUE,"--sens"},{CR_PAGE_VALUE,"--fov"},{CR_PAGE_VALUE,"--volume"},{CR_PAGE_VALUE,"--voice"},{CR_PAGE_VALUE,"--bind"},{CR_PAGE_VALUE,"--wmode"},
    {CR_PAGE_ARCHIVE,"--pk3"},{CR_PAGE_ARCHIVE,"--oa-pk3"},{CR_PAGE_ARCHIVE,"--pooled-pk3"},{CR_PAGE_FILE,"--file"},{CR_PAGE_PACKS,"--funny-pk3"},{CR_PAGE_DATA,"--fixes"}};
  for(const auto& k:known)if(k.what==what&&option==k.name)return true;
  return false;
}
inline bool PlanVirtualPath(const std::string& p,const char* folder,const char* extension){
  const std::string e=extension;
  return NativeText(p,128)&&p.rfind(folder,0)==0&&p.size()>std::strlen(folder)+e.size()&&p.compare(p.size()-e.size(),e.size(),e)==0&&p.find("..")==std::string::npos&&p.find_first_of("=+@")==std::string::npos;
}

/* The rows CR_PAGE_GIVE ... CR_PAGE_MOUNT: an object for the running match. This client's own limits; what the object is, only the core knows. nullptr with out.error: refused, which ends no match. */
template <class Stored>
std::shared_ptr<nc::PageObject> PlanObject(const CrPageAnswer& plan,const Stored& stored,std::string& error){
  using nc::PageObject;
  auto object=std::make_shared<PageObject>();bool given=false;
  const auto refuse=[&](const char* why){error=why;return std::shared_ptr<PageObject>();};
  for(uint32_t i=0;i<plan.count;++i){
    CrPageRow row{};std::memcpy(&row,reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(plan.rows))+size_t(i)*plan.stride,std::min<size_t>(sizeof row,plan.stride));
    if(row.what==CR_PAGE_GIVE){
      if(given||object->mount||!object->files.empty())return refuse("more than one object in a message");
      given=true;object->type=row.a;object->text=PlanText(row.name);
      if(!object->text.empty()&&!NativeText(object->text,PageObject::TEXT))return refuse("object text unusable");
      if(row.key.size%sizeof(double)||row.key.size/sizeof(double)>PageObject::NUMBERS)return refuse("object numbers unusable");
      object->numbers.resize(row.key.size/sizeof(double));if(row.key.size)std::memcpy(object->numbers.data(),reinterpret_cast<const void*>(static_cast<uintptr_t>(row.key.data)),row.key.size);
      for(double n:object->numbers)if(!std::isfinite(n))return refuse("object numbers unusable");
      continue;
    }
    if(row.what!=CR_PAGE_STORED&&row.what!=CR_PAGE_BYTES&&row.what!=CR_PAGE_MOUNT){nc::logf("page object: row %u is not one of this client's",row.what);continue;}
    if(object->files.size()>=PageObject::FILES||(row.what==CR_PAGE_MOUNT)==given)return refuse("object files unusable");
    PageObject::File file;
    if(row.what==CR_PAGE_BYTES){
      if(!row.value.size||row.value.size>(PageObject::INLINE_BYTES+2)/3*4)return refuse("an object file is empty or larger than 8 MiB");
      file.base64=PlanText(row.value);
    }else{
      const std::string kind=PlanText(row.kind);const auto path=stored(kind,PlanText(row.key));file.archive=path.string();file.entry=PlanText(row.value);
      if(path.empty())return refuse("object file not stored");
      if(!NativeText(file.archive,1024)||(!file.entry.empty()&&(!NativeText(file.entry,128)||file.entry.find("..")!=std::string::npos)))return refuse("object file unusable");
      file.offset=kind=="map"&&path.extension()!=".asset"?0:AssetHeader;if(row.what==CR_PAGE_MOUNT)object->mount=true;
    }
    object->files.push_back(std::move(file));
  }
  return given||object->mount?object:refuse("no object");
}
/* Whether the loaded core reads {op:"object"}: then the page may send it (objects: 1 in the "started" answer). */
inline bool CoreTakesObjects(){CrPageAnswer plan{};return nc::pagePlan("{\"op\":\"object\"}",plan)&&plan.route==CR_PAGE_OBJECT;}

/* The core read the message (CR_PAGE_PLAN): this only looks its assets up in the own store and puts the rows, in order, into the match's command line. */
template <class AssetPath>
bool CarryOutPlan(const CrPageAnswer& plan,AssetPath assetPath,const std::filesystem::path& fixDir,const std::filesystem::path& store,NativeMatch& out){
  out.start=plan.start!=0;
  const auto refuse=[&](const char* code,std::string error){out.code=code;out.error=std::move(error);return false;};
  std::string cmd;int archives=0,files=0;
  const auto stored=[&](const std::string& kind,const std::string& key){
    std::error_code ec;auto path=NativeText(key,2048)?assetPath(kind,key):std::filesystem::path{};
    return path.empty()||!std::filesystem::is_regular_file(path,ec)?std::filesystem::path{}:path;
  };
  if(plan.route==CR_PAGE_OBJECT){
    std::string why=PlanText(plan.error);if(why.empty())out.object=PlanObject(plan,stored,why);
    if(!out.object)nc::logf("page object refused: %.120s",why.c_str());
    return true;
  }
  for(uint32_t i=0;i<plan.count;++i){
    CrPageRow row{};std::memcpy(&row,reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(plan.rows))+size_t(i)*plan.stride,std::min<size_t>(sizeof row,plan.stride));
    const std::string option=PlanText(row.name),kind=PlanText(row.kind),key=PlanText(row.key),value=PlanText(row.value);
    if(row.what==CR_PAGE_FORWARD){
      const std::string file=stored(kind,option).string();out.forward=key;
      if(NativeText(file,1024))for(char c:file){if(c=='\\')out.forward+='\\';out.forward+=c;}
      out.forward+=value;continue;
    }
    if(!PlanOption(row.what,option)){nc::logf("page message: option %.32s is not one of this client's",option.c_str());continue;}
    const std::string lead=(cmd.empty()?"":" ")+option;
    if(row.what==CR_PAGE_FLAG)cmd+=lead;
    else if(row.what==CR_PAGE_VALUE){
      if(option=="--bsp"&&!PlanVirtualPath(value,"maps/",".bsp"))return refuse("bsp","bad bsp");
      if(!NativeText(value,192)||(!row.a&&value.find(' ')!=std::string::npos))continue;
      cmd+=lead+(row.a?" \""+value+"\"":" "+value);
    }else if(row.what==CR_PAGE_ARCHIVE){
      const auto path=stored(kind,key);const std::string p=path.string();
      if(path.empty()){if(row.a)return refuse("asset","asset not stored: "+kind);continue;}
      if(!NativeText(p,1024)||++archives>64)return refuse("asset","asset path unusable");
      cmd+=lead+" \""+p+"@"+std::to_string(kind=="map"&&path.extension()!=".asset"?0:AssetHeader)+"\"";
    }else if(row.what==CR_PAGE_FILE){
      const auto path=stored(kind,key);const std::string p=path.string();const uint64_t size=path.empty()?0:NativePayloadSize(path);
      if(!size||!PlanVirtualPath(value,"assets/models/",".glb")||!NativeText(p,1024)||p.find_first_of("+@")!=std::string::npos||++files>128)continue;
      cmd+=lead+" \""+value+"="+p+"@"+std::to_string(AssetHeader)+"+"+std::to_string(size)+"\"";
    }else if(row.what==CR_PAGE_PACKS){
      if(key.empty()||value.empty())continue;
      for(const std::string& p:NativePacks(store,kind,key,value))
        if(NativeText(p,1024)&&cmd.find(p+"@")==std::string::npos)cmd+=" "+option+" \""+p+"@"+std::to_string(AssetHeader)+"\"";
    }else if(row.what==CR_PAGE_DATA&&value.size()<=65536){
      const std::string p=NativeDataFile(fixDir,"map-fixes.json",value);if(NativeText(p,1024))cmd+=lead+" \""+p+"\"";
    }
  }
  switch(plan.route){
    case CR_PAGE_START:out.cmdline=cmd;return true;
    case CR_PAGE_STOP:out.stop=true;return true;
    case CR_PAGE_RESUME:out.resume=true;return true;
    case CR_PAGE_MENU:out.menu=true;return true;
    case CR_PAGE_MATCH_ALWAYS:out.soundfact=true;[[fallthrough]];
    case CR_PAGE_MATCH:out.simop=true;return true;
  }
  const std::string code=PlanText(plan.code);out.error=PlanText(plan.error);
  if(NativeText(code,32)&&code.find('\'')==std::string::npos)out.code=code;   /* it goes into a script */
  return false;
}

template <class AssetPath>
bool ParseNativeMatch(const std::string& json,AssetPath assetPath,const std::filesystem::path& fixDir,const std::filesystem::path& store,NativeMatch& out){
  CrPageAnswer plan{};
  if(!nc::pagePlan(json,plan)){out.error="the game core did not read the message";out.code="core";return false;}
  return CarryOutPlan(plan,assetPath,fixDir,store,out);
}

}  // namespace QrazyNativeMatch
