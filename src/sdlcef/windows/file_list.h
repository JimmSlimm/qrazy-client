/* Windows: every "Open file" is a list drawn inside the game (bridge.js), never the Windows box, which hung the whole game on a player's PC.
   The host reads the folders and keeps the paths: the page only gets names and answers with a row number.
   Main thread only, except Abort() and the folder reader. */
#pragma once
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <SDL3/SDL.h>
#include "include/cef_parser.h"

namespace FileList {
struct Entry { std::wstring name, path; bool folder=false; unsigned long long time=0,size=0; int depth=0; bool open=false,current=false; };
/* "2026-12-27 19:40" in local time, for the list. */
inline std::wstring Date(unsigned long long ticks){
  FILETIME utc{static_cast<DWORD>(ticks),static_cast<DWORD>(ticks>>32)},local{};SYSTEMTIME t{};
  if(!ticks||!FileTimeToLocalFileTime(&utc,&local)||!FileTimeToSystemTime(&local,&t))return {};
  wchar_t out[32];swprintf(out,32,L"%04u-%02u-%02u %02u:%02u",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute);return out;
}
struct Listing { unsigned request=0; std::vector<Entry> entries,tree; bool failed=false; size_t total=0; std::wstring picked,folder; };
struct Shared { std::mutex mutex; std::unique_ptr<Listing> ready; };

inline void (*log)(const char*)=nullptr;
inline std::filesystem::path memory;                 /* last folder per file type, in the profile */
inline SDL_DialogFileCallback chosen=nullptr; inline void* userdata=nullptr;
inline std::string pattern;                          /* "pk3" or "png;jpg" */
inline std::filesystem::path folder;                 /* empty: the list of drives */
inline std::vector<Entry> rows, places, tree;   /* files of the folder; quick links; "This PC" and the folders down to the current one */
inline unsigned serial=0, request=0;
inline size_t total=0;                              /* matching files of the folder; the list holds the 500 newest */
inline std::atomic<bool> aborted{false};
inline std::shared_ptr<Shared> shared=std::make_shared<Shared>();   /* a reader stuck on a dead drive outlives its list */

inline bool IsOpen(){return chosen!=nullptr;}
inline void Note(const std::string& text){if(log)log(("file list: "+text).c_str());}
inline std::string Utf8(const std::wstring& wide){
  if(wide.empty())return {};
  const int size=WideCharToMultiByte(CP_UTF8,0,wide.data(),static_cast<int>(wide.size()),nullptr,0,nullptr,nullptr);
  std::string out(static_cast<size_t>(size),'\0');
  WideCharToMultiByte(CP_UTF8,0,wide.data(),static_cast<int>(wide.size()),&out[0],size,nullptr,nullptr);
  return out;
}
inline std::wstring Lower(std::wstring text){if(!text.empty())CharLowerBuffW(&text[0],static_cast<DWORD>(text.size()));return text;}
inline bool Matches(const std::wstring& name,const std::string& types){
  const auto dot=name.rfind(L'.');
  if(dot==std::wstring::npos)return false;
  return (";"+types+";").find(";"+Utf8(Lower(name.substr(dot+1)))+";")!=std::string::npos;
}
inline std::filesystem::path Known(SDL_Folder which){
  const char* path=SDL_GetUserFolder(which);
  return path?std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(path))):std::filesystem::path();
}
inline std::filesystem::path Remembered(){
  std::ifstream file(memory);std::string line;
  while(std::getline(file,line)){const auto tab=line.find('\t');if(tab!=std::string::npos&&line.substr(0,tab)==pattern)return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(line.c_str()+tab+1)));}
  return {};
}
inline void Remember(){
  std::vector<std::string> keep;{std::ifstream file(memory);std::string line;while(std::getline(file,line))if(line.substr(0,line.find('\t'))!=pattern&&keep.size()<30)keep.push_back(line);}
  std::ofstream file(memory,std::ios::trunc);
  for(const auto& line:keep)file<<line<<'\n';
  file<<pattern<<'\t'<<Utf8(folder.wstring())<<'\n';
}
/* The folders and, with types, the matching files of one folder. */
inline bool Scan(const std::filesystem::path& where,const std::string& types,std::vector<Entry>& folders,std::vector<Entry>* files){
  std::error_code error;
  std::filesystem::directory_iterator it(where,std::filesystem::directory_options::skip_permission_denied,error),end;
  if(error)return false;
  for(size_t seen=0;!error&&it!=end&&seen<20000;it.increment(error),++seen){
    std::error_code entry_error;
    const std::wstring name=it->path().filename().wstring();
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if(GetFileAttributesExW(it->path().c_str(),GetFileExInfoStandard,&info)&&(info.dwFileAttributes&(FILE_ATTRIBUTE_HIDDEN|FILE_ATTRIBUTE_SYSTEM)))continue;
    const unsigned long long written=(static_cast<unsigned long long>(info.ftLastWriteTime.dwHighDateTime)<<32)|info.ftLastWriteTime.dwLowDateTime;
    const unsigned long long bytes=(static_cast<unsigned long long>(info.nFileSizeHigh)<<32)|info.nFileSizeLow;
    if(it->is_directory(entry_error))folders.push_back({name,it->path().wstring(),true});
    else if(files&&Matches(name,types))files->push_back({name,it->path().wstring(),false,written,bytes});
  }
  std::sort(folders.begin(),folders.end(),[](const Entry& a,const Entry& b){return Lower(a.name)<Lower(b.name);});
  if(folders.size()>500)folders.resize(500);
  return true;
}
/* Read on its own thread: a dead drive or a cloud folder may take long, the game keeps running and Cancel keeps working. */
inline void Read(bool pick=false){
  const unsigned id=++request;
  std::thread([id,pick,target=folder,types=pattern,out=shared]{
    auto listing=std::make_unique<Listing>();listing->request=id;
    auto where=target;std::error_code type_error;
    if(!where.empty()&&std::filesystem::is_regular_file(where,type_error)){   /* a file's path typed in the address bar: pick it, or show its folder when it is the wrong type */
      if(pick&&Matches(where.filename().wstring(),types)){listing->picked=where.wstring();std::lock_guard<std::mutex> lock(out->mutex);out->ready=std::move(listing);return;}
      where=where.parent_path();
    }
    listing->folder=where.wstring();
    std::vector<std::filesystem::path> chain;   /* drive, ..., current folder */
    for(auto p=where;!p.empty();p=p.parent_path()){chain.insert(chain.begin(),p);if(p==p.root_path()||p==p.parent_path())break;}
    std::vector<Entry> drives,files;
    const DWORD mask=GetLogicalDrives();
    for(int i=0;i<26;++i)if(mask&(1u<<i)){const std::wstring drive{static_cast<wchar_t>(L'A'+i),L':',L'\\'};drives.push_back({drive,drive,true});}
    const auto same=[](const std::wstring& a,const std::filesystem::path& b){return Lower(a)==Lower(b.wstring());};
    if(!chain.empty()&&std::none_of(drives.begin(),drives.end(),[&](const Entry& d){return same(d.path,chain[0]);}))drives.push_back({chain[0].wstring(),chain[0].wstring(),true});   /* a network share */
    listing->tree.push_back({L"This PC",L"",true,0,0,0,true,where.empty()});
    const std::function<void(std::vector<Entry>&,size_t)> add=[&](std::vector<Entry>& level,size_t depth){
      for(auto& node:level){
        node.depth=static_cast<int>(depth)+1;
        node.open=depth<chain.size()&&same(node.path,chain[depth]);
        node.current=node.open&&depth+1==chain.size();
        listing->tree.push_back(node);
        if(!node.open)continue;
        std::vector<Entry> children;
        const bool read=Scan(chain[depth],types,children,node.current?&files:nullptr);
        if(node.current)listing->failed=!read;
        if(depth+1<chain.size()&&std::none_of(children.begin(),children.end(),[&](const Entry& c){return same(c.path,chain[depth+1]);}))
          children.push_back({chain[depth+1].filename().wstring(),chain[depth+1].wstring(),true});   /* hidden (AppData) or unreadable above: still shown on the way down */
        add(children,depth+1);
      }
    };
    add(drives,0);
    std::sort(files.begin(),files.end(),[](const Entry& a,const Entry& b){return a.time>b.time;});   /* newest first */
    listing->total=files.size();
    if(files.size()>500)files.resize(500);
    listing->entries=std::move(files);
    std::lock_guard<std::mutex> lock(out->mutex);out->ready=std::move(listing);
  }).detach();
}
/* "C:" -> "C:\", no trailing slash, "." and ".." resolved. */
inline std::filesystem::path Tidy(std::filesystem::path path){
  if(path.empty())return path;
  if(path.has_root_name()&&!path.has_root_directory())path+=L"\\";
  path=path.lexically_normal();
  if(!path.has_filename()&&path!=path.root_path())path=path.parent_path();
  return path;
}
inline void Finish(const std::string& path){
  if(!chosen)return;
  const auto callback=chosen;chosen=nullptr;rows.clear();++request;
  const char* files[2]={path.empty()?nullptr:path.c_str(),nullptr};
  Note(path.empty()?"cancelled":"file chosen");
  callback(userdata,files,-1);
}
/* The script that shows the current state in the page. */
inline std::string Script(bool loading,bool failed){
  auto data=CefDictionaryValue::Create();
  auto names=CefListValue::Create();
  for(size_t i=0;i<places.size();++i)names->SetString(i,CefString(places[i].name));
  auto list=CefListValue::Create();
  for(size_t i=0;i<rows.size();++i){auto row=CefDictionaryValue::Create();row->SetString("name",CefString(rows[i].name));row->SetString("date",CefString(Date(rows[i].time)));row->SetDouble("size",static_cast<double>(rows[i].size));list->SetDictionary(i,row);}
  auto nodes=CefListValue::Create();
  for(size_t i=0;i<tree.size();++i){auto node=CefDictionaryValue::Create();node->SetString("name",CefString(tree[i].name));node->SetInt("depth",tree[i].depth);node->SetBool("open",tree[i].open);node->SetBool("current",tree[i].current);nodes->SetDictionary(i,node);}
  data->SetInt("serial",static_cast<int>(serial));data->SetString("types",pattern);
  data->SetString("folder",folder.empty()?CefString():CefString(folder.wstring()));
  data->SetBool("loading",loading);data->SetInt("total",static_cast<int>(total));data->SetBool("failed",failed);
  data->SetList("places",names);data->SetList("rows",list);data->SetList("tree",nodes);
  auto value=CefValue::Create();value->SetDictionary(data);
  return "window.qrazyFileList&&window.qrazyFileList("+CefWriteJSON(value,JSON_WRITER_DEFAULT).ToString()+")";
}
inline std::string CloseScript(){return "window.qrazyFileList&&window.qrazyFileList(null)";}
/* Start a list; returns the script for the page. One at a time (the host's dialog_active). */
inline std::string Open(SDL_DialogFileCallback callback,void* data,const std::string& types){
  chosen=callback;userdata=data;pattern=types;++serial;aborted=false;rows.clear();places.clear();tree.clear();total=0;
  const std::pair<const wchar_t*,SDL_Folder> known[]={{L"Downloads",SDL_FOLDER_DOWNLOADS},{L"Desktop",SDL_FOLDER_DESKTOP},{L"Documents",SDL_FOLDER_DOCUMENTS}};
  for(const auto& [name,which]:known){auto path=Known(which);if(!path.empty())places.push_back({name,path.wstring(),true});}
  /* A type Qrazy saves itself (demo, cfg, HUD json) opens where it saves them, Downloads (demo_saved.h); any other type opens the folder last picked from. */
  const std::string listed=";"+types+";";
  const bool saved_by_us=listed.find(";qdemo;")!=std::string::npos||listed.find(";cfg;")!=std::string::npos||listed.find(";json;")!=std::string::npos;
  folder=saved_by_us?std::filesystem::path():Tidy(Remembered());
  if(folder.empty())folder=Tidy(Known(SDL_FOLDER_DOWNLOADS));
  Note("opened for "+pattern);Read();
  return Script(true,false);
}
/* The page's answer. Returns the script to run next, empty when nothing changes. The page draws the list, so a file is only taken with `player`: the client itself saw a click, Enter or Space just now. */
inline std::string Answer(int for_serial,const std::string& action,int index,const std::string& typed,bool player){
  if(!chosen||static_cast<unsigned>(for_serial)!=serial)return {};
  if(action=="cancel"){Finish({});return CloseScript();}
  if(action=="up"){folder=folder==folder.root_path()?std::filesystem::path():folder.parent_path();}
  else if(action=="go")folder=Tidy(std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(typed.c_str()))));   /* typed in the address bar; empty: the drives */
  else if(action=="place"&&index>=0&&index<static_cast<int>(places.size()))folder=Tidy(places[index].path);
  else if(action=="tree"&&index>=0&&index<static_cast<int>(tree.size()))folder=tree[index].path;
  else if(action=="row"&&player&&index>=0&&index<static_cast<int>(rows.size())){
    const Entry row=rows[index];
    Remember();Finish(Utf8(row.path));return CloseScript();
  }else return {};
  rows.clear();total=0;Read(player&&action=="go");
  return Script(true,false);
}
inline void Abort(){aborted=true;}   /* the page is gone (reload, crash, closing): any thread */
/* Once per main loop pass. */
inline std::string Pump(){
  if(!chosen)return {};
  if(aborted.exchange(false)){Finish({});return CloseScript();}
  std::unique_ptr<Listing> listing;{std::lock_guard<std::mutex> lock(shared->mutex);listing=std::move(shared->ready);}
  if(!listing||listing->request!=request)return {};
  if(!listing->picked.empty()){folder=std::filesystem::path(listing->picked).parent_path();Remember();Finish(Utf8(listing->picked));return CloseScript();}
  folder=listing->folder;total=listing->total;
  rows=std::move(listing->entries);tree=std::move(listing->tree);
  Note(listing->failed?"folder could not be read":"folder listed, "+std::to_string(rows.size())+" rows");
  return Script(false,listing->failed);
}
}
