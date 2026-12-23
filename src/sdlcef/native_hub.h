#pragma once

#include "native_match.h"
#include "nc_hub.h"

namespace QrazyNativeMatch {

#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
// The private rooms of the localhost fixture: the page reads their raw frames and hands on what the core may see. Limits of the fixture, not rules of the hub.
inline bool HandleRoom(const std::string& request) {
  auto value=CefParseJSON(request,JSON_PARSER_RFC);
  if(!value||value->GetType()!=VTYPE_DICTIONARY)return false;
  auto d=value->GetDictionary();
  const std::string op=d->GetString("op");
  if(op!="roomopen"&&op!="roomtext"&&op!="roominput")return false;
  nc::HubRequest r{};
  r.sid=d->GetInt("sid");
  r.room=true;
  r.localLaunch=true;
  if(op=="roominput")r.op=nc::HubRequest::RoomInput;
  if(op!="roomopen"){
    r.text=d->GetString("text");
    if(r.text.empty()||r.text.size()>16384)return true;
    if(op=="roominput"&&d->GetBool("binary")){
      if(r.text.size()>40)return true;
      auto bytes=CefBase64Decode(r.text);
      if(!bytes||bytes->GetSize()>29)return true;
      r.text.resize(bytes->GetSize());
      bytes->GetData(r.text.data(),r.text.size(),0);
      r.a=1;
    }
  }
  if(r.op==nc::HubRequest::Page){   // an ordinary hub message from here on
    r.plain=std::move(r.text);
    d->SetString("op",op=="roomopen"?"hubopen":"hubtext");
    r.text=CefWriteJSON(value,JSON_WRITER_DEFAULT).ToString();
  }
  if(r.sid>0)nc::appHub().post(std::move(r));
  return true;
}
#endif

// A message for the hub goes to nc::Hub as it came; true = it was one.
inline bool HandleHub(const std::string& request, bool localLaunch) {
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  if(localLaunch&&HandleRoom(request))return true;
#endif
  CrPageAnswer plan{};
  if(!nc::pagePlan(request,plan)||plan.route!=CR_PAGE_HUB)return false;
  nc::HubRequest r{nc::HubRequest::Page};
  r.text=request;
  r.localLaunch=localLaunch;
  nc::appHub().post(std::move(r));
  return true;
}

inline std::string EncodeHubEvent(const nc::HubEvent& event) {
  auto d=CefDictionaryValue::Create();
  d->SetInt("sid",event.sid);d->SetString("type",event.type);
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  const std::string_view type(event.type);
  if(type=="roomframe"||type=="roombinary")
    d->SetString("data",CefBase64Encode(event.data.data(),event.data.size()));
  else
#endif
  if(event.close){
    d->SetInt("code",event.code);d->SetString("reason",std::string(event.data));d->SetBool("wasClean",event.clean);
  }else d->SetString("data",std::string(event.data));
  auto value=CefValue::Create();value->SetDictionary(d);
  return CefWriteJSON(value,JSON_WRITER_DEFAULT).ToString();
}

}  // namespace QrazyNativeMatch
