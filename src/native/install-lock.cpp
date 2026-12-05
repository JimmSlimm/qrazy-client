#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

struct Handle {
  HANDLE value;
  explicit Handle(HANDLE handle):value(handle){}
  ~Handle(){if(value!=INVALID_HANDLE_VALUE)CloseHandle(value);}
};
static bool NoLinks(std::filesystem::path path) {
  for(;;){
    DWORD attributes=GetFileAttributesW(path.c_str());
    if(attributes==INVALID_FILE_ATTRIBUTES||(attributes&FILE_ATTRIBUTE_REPARSE_POINT))return false;
    auto parent=path.parent_path();
    if(parent.empty()||parent==path)return true;
    path=parent;
  }
}
struct napi_env__;struct napi_value__;struct napi_callback_info__;
using Env=napi_env__*;using Value=napi_value__*;using Info=napi_callback_info__*;using Callback=Value(__cdecl*)(Env,Info);
static int(__cdecl* args)(Env,Info,size_t*,Value*,Value*,void**);
static int(__cdecl* text)(Env,Value,char16_t*,size_t,size_t*);
static int(__cdecl* boolean)(Env,bool,Value*);
static int(__cdecl* function)(Env,const char*,size_t,Callback,void*,Value*);
static int(__cdecl* property)(Env,Value,const char*,Value);
static int(__cdecl* cleanup)(Env,void(__cdecl*)(void*),void*);
static std::vector<std::unique_ptr<Handle>> locks;
static std::wstring Read(Env env,Value value) {
  size_t size=0;if(text(env,value,nullptr,0,&size)||!size||size>32767)return {};
  std::vector<char16_t> data(size+1);if(text(env,value,data.data(),data.size(),&size))return {};
  std::wstring result(reinterpret_cast<const wchar_t*>(data.data()),size);
  if(result.find(L'\0')!=std::wstring::npos)return {};return result;
}
static Value Bool(Env env,bool ok){Value result{};boolean(env,ok,&result);return result;}
static Value Lock(Env env,Info info) {
  Value value{};size_t count=1;if(args(env,info,&count,&value,nullptr,nullptr)||count!=1||locks.size()>=3)return Bool(env,false);
  auto path=std::filesystem::path(Read(env,value));if(path.empty()||!NoLinks(path.parent_path()))return Bool(env,false);
  DWORD attributes=GetFileAttributesW(path.c_str());if(attributes!=INVALID_FILE_ATTRIBUTES&&attributes&FILE_ATTRIBUTE_REPARSE_POINT)return Bool(env,false);
  auto handle=std::make_unique<Handle>(CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
  if(handle->value==INVALID_HANDLE_VALUE)return Bool(env,false);locks.push_back(std::move(handle));return Bool(env,true);
}
static Value Unlock(Env env,Info){locks.clear();return Bool(env,true);}
static void Cleanup(void*){locks.clear();}
extern "C" __declspec(dllexport) int32_t node_api_module_get_api_version_v1(){return 8;}
extern "C" __declspec(dllexport) Value napi_register_module_v1(Env env,Value exports) {
  auto host=GetModuleHandleW(nullptr);
#define LOAD(local,name) local=reinterpret_cast<decltype(local)>(GetProcAddress(host,name));if(!local)return nullptr
  LOAD(args,"napi_get_cb_info");LOAD(text,"napi_get_value_string_utf16");
  LOAD(boolean,"napi_get_boolean");
  LOAD(function,"napi_create_function");LOAD(property,"napi_set_named_property");LOAD(cleanup,"napi_add_env_cleanup_hook");
  cleanup(env,Cleanup,nullptr);
  for(auto entry:{std::pair{"lock",Lock},std::pair{"unlock",Unlock}}) {
    Value value{};function(env,entry.first,SIZE_MAX,entry.second,nullptr,&value);property(env,exports,entry.first,value);
  }
  return exports;
}
