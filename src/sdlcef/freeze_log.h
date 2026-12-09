#pragma once
// Logs any page frame that blocks for over 1 s, with the scripts that took the time.
// Also logs clicks/keys that took over 400 ms to show a result (QRAZY slow-input).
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
  try{new PerformanceObserver(list=>{for(const e of list.getEntries()){
    if(e.duration<400||e.entryType!=='event')continue;
    const t=e.target;const who=t&&t.tagName?t.tagName.toLowerCase()+(t.id?'#'+t.id:'')+(t.className&&typeof t.className==='string'?'.'+t.className.trim().split(/\s+/).slice(0,2).join('.'):'')+' "'+String(t.textContent||'').trim().slice(0,24)+'"':'?';
    console.warn('QRAZY slow-input '+new Date().toISOString()+' '+e.name+' on '+who+' total '+Math.round(e.duration)+'ms, wait '+Math.round(e.processingStart-e.startTime)+'ms, handler '+Math.round(e.processingEnd-e.processingStart)+'ms, paint '+Math.round(e.startTime+e.duration-e.processingEnd)+'ms');
  }}).observe({type:'event',durationThreshold:400,buffered:true});}catch{}
})())JS";
