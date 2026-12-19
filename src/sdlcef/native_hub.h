#pragma once

#include "native_match.h"
#include "nc_hub.h"

namespace QrazyNativeMatch {

inline bool HandleHub(const std::string& request, bool localLaunch) {
  auto value=CefParseJSON(request,JSON_PARSER_RFC);
  if(!value||value->GetType()!=VTYPE_DICTIONARY)return false;
  auto d=value->GetDictionary();
  const std::string op=d->GetString("op");
  nc::HubRequest r{};
  r.sid=d->GetInt("sid");
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  if(localLaunch && op=="roomopen"){
    r.op=nc::HubRequest::Open;
    r.localLaunch=r.room=true;
  }else if(localLaunch && (op=="roomtext"||op=="roominput")){
    r.op=op=="roomtext"?nc::HubRequest::RoomText:nc::HubRequest::RoomInput;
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
  }else
#endif
  if(op=="hubopen"){
    r.op=nc::HubRequest::Open;
    r.text=d->GetString("url");
    r.localLaunch=localLaunch;
    if(!nc::approvedHub(r.text,localLaunch))r.text.clear();
  }else if(op=="hubtext"){
    r.op=nc::HubRequest::Text;
    if(d->GetType("text")!=VTYPE_STRING)return true;
    r.text=d->GetString("text");
  }else if(op=="hubfact"){
    r.op=nc::HubRequest::Fact;
    r.kind=d->GetInt("kind");r.a=d->GetInt("a");r.b=d->GetInt("b");
    if(r.kind<QC_NET_LOADED||r.kind>QC_NET_FOLLOW||d->GetType("kind")!=VTYPE_INT)return true;
    r.value=d->GetType("value")==VTYPE_INT?d->GetInt("value"):d->GetDouble("value");
    r.text=d->GetString("text");
    if(r.text.size()>1024)return true;
  }else if(op=="hubclose")r.op=nc::HubRequest::Close;
  else return false;
  if(r.sid>0&&nc::coreNet())nc::appHub().post(std::move(r));
  return true;
}

inline std::string EncodeHubEvent(const nc::HubEvent& event) {
  auto d=CefDictionaryValue::Create();
  d->SetInt("sid",event.sid);d->SetString("type",event.type);
  const std::string_view type(event.type);
#if defined(NC_PRIVATE_ROOM) && !defined(NC_WINDOWS)
  if(type=="roomframe"||type=="roombinary")
    d->SetString("data",CefBase64Encode(event.data.data(),event.data.size()));
#endif
  if(type=="message")d->SetString("data",std::string(event.data));
  if(type=="close"){
    d->SetInt("code",event.code);d->SetString("reason",std::string(event.data));d->SetBool("wasClean",event.clean);
  }
  auto value=CefValue::Create();value->SetDictionary(d);
  return CefWriteJSON(value,JSON_WRITER_DEFAULT).ToString();
}

}  // namespace QrazyNativeMatch
