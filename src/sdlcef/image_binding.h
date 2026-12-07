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
