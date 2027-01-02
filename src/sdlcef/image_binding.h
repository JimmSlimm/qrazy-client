#pragma once
#include "include/cef_v8.h"
#include "include/cef_frame.h"
#include "../nativeclient/image_strength.h"
// A new page has no ambient occlusion bridge until it reports a value (same ordered channel).
inline void ResetImageBridge(CefRefPtr<CefFrame> frame){
  auto msg=CefProcessMessage::Create("qrazy.imageStrength");
  msg->GetArgumentList()->SetInt(0,-1);
  frame->SendProcessMessage(PID_BROWSER,msg);
}
class ImageStrengthSink : public CefV8Handler {
 public:
 bool Execute(const CefString&, CefRefPtr<CefV8Value>, const CefV8ValueList& args, CefRefPtr<CefV8Value>&, CefString&) override {
   if(args.size()==1 && args[0]->IsInt()){
     auto msg=CefProcessMessage::Create("qrazy.imageStrength");
     msg->GetArgumentList()->SetInt(0,args[0]->GetIntValue());
     CefV8Context::GetCurrentContext()->GetFrame()->SendProcessMessage(PID_BROWSER,msg);
   }
   return true;
 }
 IMPLEMENT_REFCOUNTING(ImageStrengthSink);
};
// Browser process. True: the message was the page's ambient occlusion value (handled here).
inline bool TakeImageStrength(CefProcessId source, CefRefPtr<CefFrame> frame, CefRefPtr<CefProcessMessage> msg){
  if(source!=PID_RENDERER || !frame || !frame->IsMain() || msg->GetName()!="qrazy.imageStrength")return false;
  auto args=msg->GetArgumentList();
  if(args->GetSize()==1 && args->GetType(0)==VTYPE_INT){
    int v=args->GetInt(0);
    // Keep the 200 offset compatible with existing AO bridges.
    if(v==-1) qrazyOcclusionAvailable.store(false);
    else if(v>=200 && v<=300){
      qrazyOcclusion.store(v-200);
      qrazyOcclusionAvailable.store(true);
    }
  }
  return true;
}
