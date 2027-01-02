#pragma once
// Native Windows QAS1 store; same asset accounting and renderer contract.
// Serialized background I/O only. No game download or gameplay logic.
#include <bcrypt.h>
#include "../host_command.h"
#include "../native_match.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <memory>
#include <atomic>
#include <cwctype>
#include "include/cef_base.h"
#pragma comment(lib,"bcrypt.lib")
namespace QrazyWindows {
constexpr uint64_t AssetTotal=16ull*1024*1024*1024,AssetReserve=1024ull*1024*1024;
constexpr DWORD AssetHeader=4096,AssetChunk=1048576;
inline bool NoReparse(const std::filesystem::path& path) {
  for(auto p=path;!p.empty();p=p.parent_path()) {
    DWORD attr=GetFileAttributesW(p.c_str());
    if(attr!=INVALID_FILE_ATTRIBUTES&&(attr&FILE_ATTRIBUTE_REPARSE_POINT))return false;
    if(p==p.parent_path())break;
  }return true;
}
struct File {
  HANDLE handle=INVALID_HANDLE_VALUE;
  ~File(){Close();}
  void Close(){if(handle!=INVALID_HANDLE_VALUE){CloseHandle(handle);handle=INVALID_HANDLE_VALUE;}}
  bool Open(const std::filesystem::path& p,DWORD access,DWORD creation,DWORD sharing=FILE_SHARE_READ) {
    if(!NoReparse(p))return false;
    handle=CreateFileW(p.c_str(),access,sharing,nullptr,creation,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    return handle!=INVALID_HANDLE_VALUE&&GetFileInformationByHandle(handle,&info)&&!(info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY));
  }
  bool Read(void* bytes,DWORD size){DWORD n=0;return ReadFile(handle,bytes,size,&n,nullptr)&&n==size;}
  bool Write(const void* bytes,DWORD size){DWORD n=0;return WriteFile(handle,bytes,size,&n,nullptr)&&n==size;}
  uint64_t Size(){LARGE_INTEGER n{};return GetFileSizeEx(handle,&n)?static_cast<uint64_t>(n.QuadPart):UINT64_MAX;}
};
class Hash {
  BCRYPT_ALG_HANDLE algorithm_=nullptr;
  BCRYPT_HASH_HANDLE hash_=nullptr;
  // Metadata probes never read payload bytes, so defer creating their hash.
  bool started_=false;
  void Start(){started_=true;if(BCryptOpenAlgorithmProvider(&algorithm_,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0)BCryptCreateHash(algorithm_,&hash_,nullptr,0,nullptr,0,0);}
 public:
  ~Hash(){if(hash_)BCryptDestroyHash(hash_);if(algorithm_)BCryptCloseAlgorithmProvider(algorithm_,0);}
  bool Add(const void* data,size_t size){if(!started_)Start();return hash_&&size<=UINT32_MAX&&BCryptHashData(hash_,reinterpret_cast<PUCHAR>(const_cast<void*>(data)),static_cast<ULONG>(size),0)>=0;}
  std::string Finish(){unsigned char bytes[32];if(!hash_||BCryptFinishHash(hash_,bytes,32,0)<0)return {};static const char hex[]="0123456789abcdef";std::string value;for(auto b:bytes){value+=hex[b>>4];value+=hex[b&15];}return value;}
};
using HostOps::Error;using HostOps::ReplyEnvelope;using HostOps::Serialize;using HostOps::Success;using HostOps::Value;
inline bool Digest(const std::string& value){return value.size()==64&&value.find_first_not_of("0123456789abcdef")==std::string::npos;}
// A file the player picked (file_list.h): [path, "ext;ext", largest size]. Paths come only from the host, never from the page.
inline CefRefPtr<CefDictionaryValue> ReadChosen(CefRefPtr<CefListValue> args) {
  if(!args||args->GetSize()!=3||args->GetType(0)!=VTYPE_STRING||args->GetType(1)!=VTYPE_STRING||args->GetType(2)!=VTYPE_INT)return Error("Invalid file selection");
  const std::filesystem::path path(args->GetString(0).ToWString());const int limit=args->GetInt(2);
  if(!path.is_absolute()||!FileAccess::HasType(args->GetString(0).ToString(),args->GetString(1).ToString())||!NoReparse(path))return Error("Expected a regular file of the chosen type");
  File file;if(!file.Open(path,GENERIC_READ,OPEN_EXISTING))return Error("The file could not be opened");
  const auto size=file.Size();
  if(limit<1||limit>FileAccess::MaxBytes||size>static_cast<uint64_t>(limit))return Error(("The file is larger than "+(limit>=1048576?std::to_string(limit/1048576)+" MiB":std::to_string(limit)+" bytes")).c_str());
  std::vector<char> bytes(static_cast<size_t>(size));if(size&&!file.Read(bytes.data(),static_cast<DWORD>(size)))return Error("The file could not be read");
  auto data=CefDictionaryValue::Create();data->SetBool("cancelled",false);data->SetString("name",path.filename().wstring());data->SetInt("size",static_cast<int>(size));data->SetString("base64",bytes.empty()?CefString():CefBase64Encode(bytes.data(),bytes.size()));return Success(Value(data));
}
// A file to save: [folder, name, base64]; the name was checked by the host (FileAccess::SaveType). Never over an existing file: "name (2).ext" when taken. `saved`: where it is.
inline CefRefPtr<CefDictionaryValue> WriteChosen(CefRefPtr<CefListValue> args,std::string& saved) {
  const std::string name=args->GetString(1),type=FileAccess::SaveType(name);const CefString folder=args->GetString(0);
  auto data=CefBase64Decode(args->GetString(2));std::vector<char> bytes(data?data->GetSize():0);
  if(type.empty()||folder.empty()||bytes.size()>static_cast<size_t>(FileAccess::MaxBytes)||(bytes.empty()&&!args->GetString(2).empty()))return Error("This file cannot be saved");
  if(!bytes.empty())data->GetData(bytes.data(),bytes.size(),0);
  for(int n=1;n<1000;++n) {
    const std::string leaf=n==1?name:name.substr(0,name.size()-type.size())+" ("+std::to_string(n)+")"+type;
    const auto path=std::filesystem::path(folder.ToWString())/CefString(leaf).ToWString();
    // CREATE_NEW also refuses a link of that name. The folder itself may be a link: Downloads is one on some PCs.
    File file;file.handle=CreateFileW(path.c_str(),GENERIC_WRITE|DELETE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file.handle==INVALID_HANDLE_VALUE){if(GetLastError()==ERROR_FILE_EXISTS||GetLastError()==ERROR_ALREADY_EXISTS)continue;break;}
    if(!file.Write(bytes.data(),static_cast<DWORD>(bytes.size()))||!FlushFileBuffers(file.handle)){file.Close();DeleteFileW(path.c_str());break;}
    saved=CefString(path.wstring()).ToString();
    auto result=CefDictionaryValue::Create();result->SetBool("cancelled",false);result->SetString("name",leaf);return Success(Value(result));
  }
  return Error("Could not save to the Downloads folder");
}
struct Transfer {
  File file;Hash hash;
  std::filesystem::path temporary,destination;
  std::string kind,key,expected;
  uint64_t size=0,offset=0;
  bool writing=false;
  ~Transfer(){file.Close();if(!temporary.empty())DeleteFileW(temporary.c_str());}
};
class Assets {
  uint64_t total_,reserve_;
  std::filesystem::path directory_;
  std::map<std::string,std::unique_ptr<Transfer>> transfers_;
  static int Limit(const std::string& kind){return kind=="sound"?64*static_cast<int>(AssetChunk):kind=="map"||kind=="shader"||kind=="texture"?512*static_cast<int>(AssetChunk):kind=="model"?16*static_cast<int>(AssetChunk):0;}
  std::filesystem::path Filename(const std::string& kind,const std::string& key){Hash hash;hash.Add(kind.data(),kind.size());char zero=0;hash.Add(&zero,1);hash.Add(key.data(),key.size());auto name=hash.Finish();return name.empty()?std::filesystem::path():directory_/(name+".asset");}
  bool Key(const std::string& kind,const std::string& key){if(!Limit(kind)||key.empty()||key.size()>2048)return false;for(unsigned char ch:key)if(ch<32||ch==127)return false;return true;}
  std::string Token(){unsigned char bytes[16];if(BCryptGenRandom(nullptr,bytes,sizeof(bytes),BCRYPT_USE_SYSTEM_PREFERRED_RNG)<0)return {};Hash hash;hash.Add(bytes,sizeof(bytes));return hash.Finish();}
  static std::string MapName(const std::string& kind,const std::string& key){
    const std::string prefix="https://qrazy-pk3-cache.invalid/";
    if(kind!="map"||key.rfind(prefix,0)!=0)return {};
    auto encoded=key.substr(prefix.size(),key.find('?')-prefix.size());
    auto name=CefURIDecode(encoded,true,static_cast<cef_uri_unescape_rule_t>(
        UU_NORMAL|UU_SPACES|UU_PATH_SEPARATORS|UU_URL_SPECIAL_CHARS_EXCEPT_PATH_SEPARATORS)).ToString();
    if(!QrazyNativeMatch::MapLeaf(name))return {};
    // The native ZIP reader uses narrow Win32 paths. Avoid a lossy conversion.
    BOOL lossy=FALSE;
    auto wide=CefString(name).ToWString();
    if(GetACP()!=CP_UTF8&&(!WideCharToMultiByte(CP_ACP,WC_NO_BEST_FIT_CHARS,wide.c_str(),-1,nullptr,0,nullptr,&lossy)||lossy))return {};
    auto base=name.substr(0,name.find_first_of(". "));
    for(char& c:base)c=static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if(base=="CON"||base=="AUX"||base=="PRN"||base=="NUL"||
       (base.size()==4&&(base.starts_with("COM")||base.starts_with("LPT"))))return {};
    return name;
  }
  static bool Verify(const std::filesystem::path& path,uint64_t size,const std::string& digest){
    File f;Hash hash;
    if(!f.Open(path,GENERIC_READ,OPEN_EXISTING)||f.Size()!=size)return false;
    std::vector<char> buffer(AssetChunk);
    while(size){
      auto n=static_cast<DWORD>((std::min<uint64_t>)(size,AssetChunk));
      if(!f.Read(buffer.data(),n)||!hash.Add(buffer.data(),n))return false;
      size-=n;
    }
    return hash.Finish()==digest;
  }
  static bool SaveHeader(File& file,CefRefPtr<CefDictionaryValue> d){
    auto json=Serialize(d);
    if(json.empty()||json.size()>AssetHeader-8)return false;
    unsigned char header[AssetHeader]{};
    memcpy(header,"QAS1",4);
    uint32_t len=static_cast<uint32_t>(json.size());
    memcpy(header+4,&len,4);memcpy(header+8,json.data(),json.size());
    LARGE_INTEGER zero{};
    return SetFilePointerEx(file.handle,zero,nullptr,FILE_BEGIN)&&file.Write(header,AssetHeader)&&FlushFileBuffers(file.handle);
  }
  // The old entry remains authoritative until the verified PK3 and its index are durable.
  bool PublishMap(Transfer& t,const std::string& name,CefRefPtr<CefDictionaryValue> d){
    if(!FlushFileBuffers(t.file.handle))return false;
    t.file.Close();
    const auto token=Token();
    if(token.empty())return false;
    for(const auto& leaf:{name,t.destination.stem().string()+".pk3"}){
      const auto target=directory_/std::filesystem::u8path(leaf);
      if(!NoReparse(target))continue;
      // `made`: this client wrote the file, so it may delete it again. An identical file that was there already is the player's own, unless an entry says otherwise.
      bool made=MoveFileExW(t.temporary.c_str(),target.c_str(),MOVEFILE_WRITE_THROUGH)!=0;
      if(made)t.temporary.clear();else made=Made("map").count(CefString(leaf).ToWString())!=0;
      if(!Verify(target,t.size,d->GetString("sha256"))){
        if(t.temporary.empty())return false;
        continue;
      }
      Transfer index;
      auto temp=directory_/(token+".partial");
      if(!index.file.Open(temp,GENERIC_WRITE,CREATE_NEW))return false;
      index.temporary=temp;
      auto meta=d->Copy(false);
      meta->SetString("pk3",leaf);meta->SetBool("made",made);
      if(!SaveHeader(index.file,meta))return false;
      index.file.Close();
      if(!NoReparse(t.destination)||!MoveFileExW(temp.c_str(),t.destination.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))return false;
      index.temporary.clear();
      return true;
    }
    return false;
  }
  bool Room(uint64_t size) {
    uint64_t used=0,reserved=0;
    std::error_code error;std::filesystem::directory_iterator it(directory_,error);if(error)return false;
    for(const auto& entry:it){if(!NoReparse(entry.path()))return false;File f;if(!f.Open(entry.path(),GENERIC_READ,OPEN_EXISTING,FILE_SHARE_READ|FILE_SHARE_WRITE))return false;auto n=f.Size();if(n>total_-used)return false;used+=n;}
    for(auto& item:transfers_)if(item.second->writing)reserved+=item.second->size-item.second->offset;
    uint64_t required=AssetHeader+size;ULARGE_INTEGER free{};
    return used<=total_&&reserved<=total_-used&&required<=total_-used-reserved&&GetDiskFreeSpaceExW(directory_.c_str(),&free,nullptr,nullptr)&&free.QuadPart>=reserve_+reserved+required;
  }
  std::unique_ptr<Transfer> ReadMetadata(const std::string& kind,const std::string& key,bool& missing) {
    auto filename=Filename(kind,key);
    missing=GetFileAttributesW(filename.c_str())==INVALID_FILE_ATTRIBUTES&&GetLastError()==ERROR_FILE_NOT_FOUND;
    if(missing)return nullptr;
    auto result=std::make_unique<Transfer>();
    if(!result->file.Open(filename,GENERIC_READ,OPEN_EXISTING))return nullptr;
    unsigned char header[AssetHeader];if(!result->file.Read(header,AssetHeader)||memcmp(header,"QAS1",4))return nullptr;
    uint32_t len=0;memcpy(&len,header+4,4);if(!len||len>AssetHeader-8)return nullptr;
    auto value=CefParseJSON(std::string(reinterpret_cast<char*>(header+8),len),JSON_PARSER_RFC);auto d=value&&value->GetType()==VTYPE_DICTIONARY?value->GetDictionary():nullptr;
    if(!d||d->GetString("kind")!=kind||d->GetString("key")!=key||d->GetType("size")!=VTYPE_INT||d->GetInt("size")<1||d->GetInt("size")>Limit(kind)||!Digest(d->GetString("sha256")))return nullptr;
    auto size=static_cast<uint64_t>(d->GetInt("size"));
    if(kind=="map"&&d->HasKey("pk3")){
      const std::string leaf=d->GetString("pk3");
      if(!QrazyNativeMatch::MapLeaf(leaf)||result->file.Size()!=AssetHeader)return nullptr;
      result->file.Close();
      auto path=directory_/std::filesystem::u8path(leaf);
      missing=GetFileAttributesW(path.c_str())==INVALID_FILE_ATTRIBUTES&&GetLastError()==ERROR_FILE_NOT_FOUND;
      if(missing||!result->file.Open(path,GENERIC_READ,OPEN_EXISTING)||result->file.Size()!=size)return nullptr;
    }else if(result->file.Size()!=AssetHeader+size)return nullptr;
    result->kind=kind;result->key=key;result->size=d->GetInt("size");result->expected=d->GetString("sha256");return result;
  }
 public:
  explicit Assets(uint64_t total=AssetTotal,uint64_t reserve=AssetReserve):total_(total),reserve_(reserve){}
  std::filesystem::path PathOf(const std::string& kind,const std::string& key){
    if(!Key(kind,key))return {};
    auto file=Filename(kind,key);
    if(kind!="map")return file;
    if(file.empty()||!NoReparse(file))return {};
    auto path=QrazyNativeMatch::MapPayload(file,key);
    return NoReparse(path)?path:std::filesystem::path{};
  }
  void Migrate(const std::filesystem::path& path){
    std::error_code ec;
    if(path.extension()!=".asset"||!NoReparse(path)||std::filesystem::file_size(path,ec)<=AssetHeader||ec)return;
    auto d=QrazyNativeMatch::NativeAssetHeader(path);
    if(!d||d->GetString("kind")!="map"||d->HasKey("pk3"))return;
    const std::string key=d->GetString("key");
    auto name=MapName("map",key);
    if(name.empty()||!Key("map",key)||Filename("map",key)!=path)return;
    bool missing=false;
    auto src=ReadMetadata("map",key,missing);
    ULARGE_INTEGER free{};
    if(!src||!GetDiskFreeSpaceExW(directory_.c_str(),&free,nullptr,nullptr)||free.QuadPart<reserve_+src->size+AssetHeader)return;
    Transfer t;
    auto token=Token();
    auto temp=directory_/(token+".partial");
    if(token.empty()||!t.file.Open(temp,GENERIC_WRITE,CREATE_NEW))return;
    t.temporary=temp;t.destination=path;t.size=src->size;
    Hash hash;
    std::vector<char> buffer(AssetChunk);
    for(auto left=t.size;left;){
      auto n=static_cast<DWORD>((std::min<uint64_t>)(left,AssetChunk));
      if(!src->file.Read(buffer.data(),n)||!hash.Add(buffer.data(),n)||!t.file.Write(buffer.data(),n))return;
      left-=n;
    }
    src->file.Close();
    if(hash.Finish()==src->expected)PublishMap(t,name,d);
  }
  struct Written {std::string key;int size=0;std::vector<std::filesystem::path> entries;};
  /* The files of a kind that this client certainly wrote itself, by name, with their index entries. Assets are inside their own .asset file. A map is a pk3 next to its index, and a player may have put the
     same pk3 there first: then the index says so (made), or, from clients before that note, was not written right after the file. */
  std::map<std::wstring,Written> Made(const std::string& kind){
    std::map<std::wstring,Written> found;std::map<std::wstring,std::vector<std::filesystem::path>> entries;std::error_code ec;
    const auto ticks=[](const FILETIME& t){return static_cast<int64_t>((static_cast<uint64_t>(t.dwHighDateTime)<<32)|t.dwLowDateTime);};
    constexpr int64_t second=10000000;
    for(std::filesystem::directory_iterator it(directory_,ec),end;!ec&&it!=end;it.increment(ec)){
      const auto index=it->path();WIN32_FILE_ATTRIBUTE_DATA info{},file{};
      if(index.extension()!=".asset"||!NoReparse(index)||!GetFileAttributesExW(index.c_str(),GetFileExInfoStandard,&info)||(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY))continue;
      auto d=QrazyNativeMatch::NativeAssetHeader(index);if(!d||d->GetString("kind")!=kind||d->GetType("size")!=VTYPE_INT)continue;
      const std::string key=d->GetString("key");const int size=d->GetInt("size");const uint64_t stored=(static_cast<uint64_t>(info.nFileSizeHigh)<<32)|info.nFileSizeLow;
      if(!Key(kind,key)||size<1||size>Limit(kind)||Filename(kind,key)!=index)continue;
      if(!d->HasKey("pk3")){if(stored==AssetHeader+static_cast<uint64_t>(size))found[index.filename().wstring()]={key,size,{}};continue;}
      const std::string leaf=d->GetString("pk3");if(kind!="map"||stored!=AssetHeader||!QrazyNativeMatch::MapLeaf(leaf))continue;
      const std::wstring name=CefString(leaf).ToWString();const auto path=directory_/name;
      if(!NoReparse(path)||!GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&file)||(file.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)||((static_cast<uint64_t>(file.nFileSizeHigh)<<32)|file.nFileSizeLow)!=static_cast<uint64_t>(size))continue;
      const int64_t age=ticks(info.ftLastWriteTime)-ticks(file.ftLastWriteTime);if(age<-2*second)continue;   // the file was changed after its entry
      entries[name].push_back(index);
      if(d->HasKey("made")?d->GetType("made")==VTYPE_BOOL&&d->GetBool("made"):age<=60*second)found[name]={key,size,{}};
    }
    for(auto& [name,written]:found){const auto at=entries.find(name);if(at!=entries.end())written.entries=at->second;}
    return found;
  }
  CefRefPtr<CefDictionaryValue> Files(const std::string& op,CefRefPtr<CefDictionaryValue> query){
    const std::string kind=HostOps::Text(query,"kind");if(!Limit(kind))return Error("Invalid asset kind");
    auto result=CefDictionaryValue::Create();auto list=CefListValue::Create();size_t n=0;
    if(op=="files.list"){
      for(const char* name:{"prefix","after"})if((query->HasKey(name)&&query->GetType(name)!=VTYPE_STRING)||query->GetString(name).length()>240)return Error("Invalid file query");
      const std::wstring prefix=query->GetString("prefix").ToWString(),after=query->GetString("after").ToWString();
      const auto wanted=[&](const std::wstring& name){return name.compare(0,prefix.size(),prefix)==0&&name>after;};
      bool any=false,more=false;std::error_code ec;   // most questions are about a few files: nothing is read when there is none
      for(std::filesystem::directory_iterator it(directory_,ec),end;!ec&&it!=end&&!any;it.increment(ec))any=wanted(it->path().filename().wstring());
      if(any)for(const auto& [name,written]:Made(kind))if(wanted(name)){
        if(n==1000){more=true;break;}
        auto row=CefDictionaryValue::Create();row->SetString("name",name);row->SetString("key",written.key);row->SetInt("size",written.size);list->SetDictionary(n++,row);
      }
      result->SetList("files",list);result->SetBool("more",more);return Success(Value(result));
    }
    auto names=query->GetType("names")==VTYPE_LIST?query->GetList("names"):nullptr;
    if(!names||!names->GetSize()||names->GetSize()>1000)return Error("Invalid file list");
    std::vector<std::wstring> asked;
    for(size_t i=0;i<names->GetSize();++i){
      const std::wstring name=names->GetType(i)==VTYPE_STRING?names->GetString(i).ToWString():std::wstring();
      if(name.empty()||name.size()>240||name.find_first_of(L"/\\:\"<>|?*")!=std::wstring::npos||std::any_of(name.begin(),name.end(),[](wchar_t c){return c<32||c==127;}))return Error("Invalid file list");
      asked.push_back(name);
    }
    auto made=Made(kind);
    for(const auto& name:asked){   // a name only selects; the files are the client's own list
      const auto at=made.find(name);if(at==made.end()||!DeleteFileW((directory_/at->first).c_str()))continue;   // (one in use stays until the next start)
      for(const auto& entry:at->second.entries)DeleteFileW(entry.c_str());   // one left behind only says the file is not stored
      list->SetString(n++,name);made.erase(at);
    }
    result->SetList("removed",list);return Success(Value(result));
  }
  bool Idle()const{return transfers_.empty();}
  const std::filesystem::path& Directory()const{return directory_;}
  bool Initialize(const std::filesystem::path& profile){directory_=profile/"desktop-assets";std::error_code error;if(!NoReparse(directory_))return false;std::filesystem::create_directories(directory_,error);return !error&&NoReparse(directory_);}
  void Reset(){transfers_.clear();}
  CefRefPtr<CefDictionaryValue> Call(const std::string& op,CefRefPtr<CefListValue> args, CefRefPtr<CefBinaryValue>* chunkOut=nullptr) {
    if(op=="reset"){Reset();return Success();}
    if(!args)return Error("Invalid asset request");
    if(op=="hasMaps") {
      if(args->GetSize()!=1||args->GetType(0)!=VTYPE_LIST)return Error("Invalid map list");
      auto keys=args->GetList(0);
      if(!keys||!keys->GetSize()||keys->GetSize()>4)return Error("Invalid map list");
      auto results=CefListValue::Create();
      for(size_t i=0;i<keys->GetSize();++i) {
        if(keys->GetType(i)!=VTYPE_STRING)return Error("Invalid asset key");
        std::string key=keys->GetString(i);
        if(!Key("map",key))return Error("Invalid asset key");
        bool missing=false;auto entry=ReadMetadata("map",key,missing);
        if(!entry&&!missing)return Error("Desktop asset is corrupt or unavailable; download it again");
        results->SetBool(i,!!entry);
      }
      auto value=CefValue::Create();value->SetList(results);return Success(value);
    }
    if(op=="files.list"||op=="files.remove")return Files(op,args->GetSize()==1&&args->GetType(0)==VTYPE_DICTIONARY?args->GetDictionary(0):nullptr);
    if(op=="has"||op=="openRead") {
      if(args->GetSize()!=2||args->GetType(0)!=VTYPE_STRING||args->GetType(1)!=VTYPE_STRING)return Error("Invalid asset key");
      std::string kind=args->GetString(0),key=args->GetString(1);if(!Key(kind,key))return Error("Invalid asset key");
      // Resolve the selected archive before handing its path to native play.
      if(op=="has"&&kind=="map")Migrate(Filename(kind,key));
      bool missing=false;auto t=ReadMetadata(kind,key,missing);
      if(!t&&!missing)return Error("Desktop asset is corrupt or unavailable; download it again");
      auto value=CefValue::Create();
      if(op=="has"){value->SetBool(!!t);return Success(value);}
      if(!t){value->SetNull();return Success(value);}if(transfers_.size()>=4)return Error("At most four transfers may be open");
      auto token=Token();if(token.empty())return Error("Desktop storage unavailable");
      auto data=CefDictionaryValue::Create();data->SetString("token",token);data->SetInt("size",static_cast<int>(t->size));data->SetString("sha256",t->expected);transfers_[token]=std::move(t);return Success(Value(data));
    }
    if(op=="beginWrite") {
      if(args->GetSize()!=1||args->GetType(0)!=VTYPE_DICTIONARY)return Error("Invalid asset descriptor");
      auto d=args->GetDictionary(0);std::string kind=d->GetString("kind"),key=d->GetString("key"),expected=d->GetString("sha256");
      int size=d->GetInt("size");if(!Key(kind,key)||d->GetType("size")!=VTYPE_INT||size<1||size>Limit(kind)||
        (d->HasKey("sha256")&&d->GetType("sha256")!=VTYPE_NULL&&d->GetType("sha256")!=VTYPE_STRING)||(!expected.empty()&&!Digest(expected)))return Error("Invalid asset descriptor");
      if(transfers_.size()>=4)return Error("At most four transfers may be open");
      if(!Room(size))return Error("Desktop saving needs room within 16 GiB and a 1 GiB free reserve; existing downloads are preserved");
      auto token=Token();if(token.empty())return Error("Desktop storage unavailable");auto t=std::make_unique<Transfer>();t->writing=true;t->kind=kind;t->key=key;t->size=size;t->expected=expected;t->destination=Filename(kind,key);auto temporary=directory_/(token+".partial");
      if(!t->file.Open(temporary,GENERIC_READ|GENERIC_WRITE,CREATE_NEW,FILE_SHARE_READ|FILE_SHARE_WRITE))return Error("Desktop storage unavailable");
      t->temporary=temporary;unsigned char header[AssetHeader]{};if(MapName(kind,key).empty()&&!t->file.Write(header,AssetHeader))return Error("Desktop storage unavailable");
      auto data=CefDictionaryValue::Create();data->SetString("token",token);data->SetInt("maxChunkBytes",AssetChunk);transfers_[token]=std::move(t);return Success(Value(data));
    }
    if(args->GetSize()<1||args->GetType(0)!=VTYPE_STRING)return Error("Invalid transfer token");
    std::string token=args->GetString(0);auto found=transfers_.find(token);if(found==transfers_.end())return Error("Unknown or expired transfer");auto& t=*found->second;
    bool writing=op=="writeChunk"||op=="finishWrite"||op=="abortWrite";
    if(t.writing!=writing)return Error("Wrong transfer mode");
    if(op=="closeRead"||op=="abortWrite"){transfers_.erase(found);return Success();}
    if(op=="readChunk") {
      std::vector<unsigned char> bytes(static_cast<size_t>(std::min<uint64_t>(AssetChunk,t.size-t.offset)));
      if(!t.file.Read(bytes.data(),static_cast<DWORD>(bytes.size()))||!t.hash.Add(bytes.data(),bytes.size())){transfers_.erase(found);return Error("Asset read failed");}
      t.offset+=bytes.size();bool done=t.offset==t.size;
      if(done&&t.hash.Finish()!=t.expected){transfers_.erase(found);return Error("Asset checksum mismatch; download it again");}
      auto data=CefDictionaryValue::Create();
      if(chunkOut) *chunkOut=CefBinaryValue::Create(bytes.data(),bytes.size());
      else data->SetString("base64",CefBase64Encode(bytes.data(),bytes.size()));
      data->SetBool("done",done);if(done)transfers_.erase(found);return Success(Value(data));
    }
    if(op=="writeChunk") {
      if(args->GetSize()!=2||args->GetType(1)!=VTYPE_STRING||args->GetString(1).length()>1400000){transfers_.erase(found);return Error("Invalid chunk");}
      auto binary=CefBase64Decode(args->GetString(1));size_t n=binary?binary->GetSize():0;
      if(!n||n>AssetChunk||n>t.size-t.offset){transfers_.erase(found);return Error("Invalid chunk size");}
      std::vector<unsigned char> bytes(n);binary->GetData(bytes.data(),n,0);
      if(CefBase64Encode(bytes.data(),n)!=args->GetString(1)){transfers_.erase(found);return Error("Invalid chunk encoding");}
      if(!t.file.Write(bytes.data(),static_cast<DWORD>(n))||!t.hash.Add(bytes.data(),n)){transfers_.erase(found);return Error("Asset write failed");}t.offset+=n;return Success();
    }
    if(op=="finishWrite") {
      auto digest=t.hash.Finish();
      if(t.offset!=t.size||digest.empty()||(!t.expected.empty()&&t.expected!=digest)){transfers_.erase(found);return Error("Incomplete asset or checksum mismatch");}
      auto d=CefDictionaryValue::Create();d->SetString("kind",t.kind);d->SetString("key",t.key);d->SetInt("size",static_cast<int>(t.size));d->SetString("sha256",digest);
      auto name=MapName(t.kind,t.key);
      if(!name.empty()){
        bool saved=PublishMap(t,name,d);
        transfers_.erase(found);
        return saved?Success(Value(d)):Error("Map save failed; original download retained");
      }
      bool ok=SaveHeader(t.file,d);t.file.Close();
      if(!ok||!NoReparse(t.destination)||!MoveFileExW(t.temporary.c_str(),t.destination.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)){transfers_.erase(found);return Error("Asset replacement failed; original download retained");}
      t.temporary.clear();transfers_.erase(found);return Success(Value(d));
    }
    return Error("Unknown asset operation");
  }
};
struct AssetJob {int id;unsigned epoch;std::string op;CefString response;CefRefPtr<CefListValue> args;CefRefPtr<CefBinaryValue> binary;std::string saved;};
class AssetWorker {
  Assets assets_;std::thread thread_;std::mutex mutex_;std::condition_variable wake_;
  std::deque<AssetJob> queue_,replies_;bool stopping_=false;size_t pending_=0;
 public:
  std::atomic<unsigned> epoch{0};
  ~AssetWorker(){Stop();}
  std::filesystem::path PathOf(const std::string& kind,const std::string& key){return assets_.PathOf(kind,key);}
  const std::filesystem::path& Directory()const{return assets_.Directory();}
  bool Start(const std::filesystem::path& profile){if(!assets_.Initialize(profile))return false;thread_=std::thread([this]{
    std::error_code ec;
    std::filesystem::directory_iterator scan(assets_.Directory(),ec),end;
    for(;;){AssetJob job;{std::unique_lock<std::mutex> lock(mutex_);
      if(!stopping_&&queue_.empty()&&assets_.Idle()&&!ec&&scan!=end){
        lock.unlock();
        auto path=scan->path();
        scan.increment(ec);
        assets_.Migrate(path);
        continue;
      }
      wake_.wait(lock,[&]{return stopping_||!queue_.empty();});if(stopping_)break;job=std::move(queue_.front());queue_.pop_front();}if(job.op=="reset"||job.epoch==epoch.load()){
      auto result=job.op=="file-read"?ReadChosen(job.args):job.op=="file-write"?WriteChosen(job.args,job.saved):job.op=="readBinary"?assets_.Call("readChunk",job.args,&job.binary):assets_.Call(job.op,job.args);
      if(job.id){
        auto value=CefValue::Create();
        value->SetDictionary(ReplyEnvelope(job.id,result));
        job.response=CefWriteJSON(value,JSON_WRITER_DEFAULT);
      }
    }{std::lock_guard<std::mutex> lock(mutex_);--pending_;if(job.id&&!job.response.empty())replies_.push_back(std::move(job));}}assets_.Reset();});return true;}
  bool Submit(int id,const std::string& op,CefRefPtr<CefListValue> args){std::lock_guard<std::mutex> lock(mutex_);if(!thread_.joinable()||stopping_||pending_>=16)return false;++pending_;queue_.push_back({id,epoch.load(),op,{},args->Copy(),nullptr,{}});wake_.notify_one();return true;}
  void Reset(){++epoch;std::lock_guard<std::mutex> lock(mutex_);pending_-=queue_.size();queue_.clear();replies_.clear();if(thread_.joinable()&&!stopping_){++pending_;queue_.push_back({0,epoch.load(),"reset",{},nullptr,nullptr,{}});wake_.notify_one();}}
  std::deque<AssetJob> Take(){std::lock_guard<std::mutex> lock(mutex_);std::deque<AssetJob> result;result.swap(replies_);return result;}
  void Stop(){{std::lock_guard<std::mutex> lock(mutex_);stopping_=true;wake_.notify_one();}if(thread_.joinable()){CancelSynchronousIo(thread_.native_handle());thread_.join();}std::lock_guard<std::mutex> lock(mutex_);queue_.clear();replies_.clear();pending_=0;}
};
} // namespace QrazyWindows
