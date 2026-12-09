#pragma once
// Logs any page frame that blocks for over 1 s, with the scripts that took the time.
// Chromium only calls back for long frames, so there is no per-frame cost.
inline constexpr const char* kFreezeLogUrl="qrazy-freeze-log";
inline constexpr const char* kFreezeLogJs=R"JS((()=>{
  if(window.__qrazyFreezeLog)return;window.__qrazyFreezeLog=true;
  try{new PerformanceObserver(list=>{for(const f of list.getEntries()){
    if(f.duration<1000)continue;
    const scripts=[...f.scripts].sort((a,b)=>b.duration-a.duration).slice(0,3).map(s=>
      Math.round(s.duration)+'ms '+(s.sourceFunctionName||'?')+' '+(s.sourceURL||'').split('?')[0].split('/').pop()+':'+s.sourceCharPosition+' via '+String(s.invoker).split('/').pop());
    console.warn('QRAZY page-freeze '+new Date().toISOString()+' '+Math.round(f.duration)+'ms | '+(scripts.join(' | ')||'no script (layout, paint or GC)'));
  }}).observe({type:'long-animation-frame'});}catch{}
})())JS";
