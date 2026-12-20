(function(host) {
  'use strict';
  // Fetch the menu scripts together. Only the page runs them and decides when Play is ready.
  if (location.pathname === '/' || location.pathname === '/index.html') {
    const preloadMenu = () => {
      if (!document.head && document.readyState === 'loading') return;
      observer.disconnect();
      if (!document.head) return;
      for (const path of ['/boot.js?v=003', '/desktop-status.js', '/main.js?v=003', '/desktop-updates.js']) {
        const link = document.createElement('link');
        if (path.startsWith('/boot.js')) {
          link.rel = 'preload';
          link.as = 'script';
        } else {
          link.rel = 'modulepreload';
        }
        link.href = location.origin + path;
        document.head.appendChild(link);
      }
      // Match the game's default fetch credentials and let blocking scripts take priority.
      // The game still owns compilation, retries and graphics warm-up.
      for (const path of ['/command-registry.wasm', '/render-core.wasm', '/core.wasm', '/models-manifest.json', '/pk3-list.json']) {
        const link = document.createElement('link');
        link.rel = 'preload';
        link.as = 'fetch';
        link.crossOrigin = 'anonymous';
        link.fetchPriority = 'low';
        link.href = location.origin + path;
        document.head.appendChild(link);
      }
    };
    const observer = new MutationObserver(preloadMenu);
    observer.observe(document, {childList:true, subtree:true});
    preloadMenu();
  }
  (() => {
    function setup(){
      const section=document.getElementById('display-section'), key='qrazy-image-strength';
      if(!section || !window.qrazyImageStrength || document.getElementById(key)) return;
      const label=document.createElement('label'), slider=document.createElement('input'), value=document.createElement('span');
      Object.assign(slider,{type:'range',min:'0',max:'100',value:'0',id:key});
      try { const saved=localStorage.getItem(key); if(saved!==null && /^(100|[0-9]{1,2})$/.test(saved)) slider.value=saved; } catch {}
      function apply(){value.textContent=+slider.value ? slider.value+'%' : 'Off'; window.qrazyImageStrength(+slider.value);}
      const control=Object.freeze({
        get:()=>Number(slider.value),
        set(n){
          if(!Number.isInteger(n)||n<0||n>100) throw new RangeError('r_imageEnhancement requires an integer from 0 to 100');
          slider.value=String(n); apply();
          try{localStorage.setItem(key,slider.value);}catch{}
          return n;
        }
      });
      window.qrazyImageEnhancement=control;
      slider.oninput=()=>control.set(Number(slider.value));
      label.append('Image enhancement ',slider,' ',value); section.append(label); apply();
    }
    if(document.readyState==='loading') document.addEventListener('DOMContentLoaded',setup,{once:true}); else setup();
  })();
  (() => {
    function setup(){
      const section=document.getElementById('display-section'), key='qrazy-ambient-occlusion';
      if(!section || !window.qrazyImageStrength || document.getElementById(key)) return;
      const label=document.createElement('label'), slider=document.createElement('input'), value=document.createElement('span');
      Object.assign(slider,{type:'range',min:'0',max:'100',value:'0',id:key});
      try { const saved=localStorage.getItem(key); if(saved!==null && /^(100|[0-9]{1,2})$/.test(saved)) slider.value=saved; } catch {}
      function apply(){value.textContent=+slider.value ? slider.value+'%' : 'Off'; window.qrazyImageStrength(200 + +slider.value);}
      const control=Object.freeze({
        get:()=>Number(slider.value),
        set(n){
          if(!Number.isInteger(n)||n<0||n>100) throw new RangeError('r_ambientOcclusion requires an integer from 0 to 100');
          slider.value=String(n); apply();
          try{localStorage.setItem(key,slider.value);}catch{}
          return n;
        }
      });
      window.qrazyAmbientOcclusion=control;
      slider.oninput=()=>control.set(Number(slider.value));
      label.append('Ambient occlusion ',slider,' ',value); section.append(label); apply();
    }
    if(document.readyState==='loading') document.addEventListener('DOMContentLoaded',setup,{once:true}); else setup();
  })();
  // Read-only presentation: the game owns data, formatting and Tab eligibility.
  let informationSnapshot = null, informationHeld = false, informationBox, informationClock = 0;
  const infoText = (value, max = 120) => typeof value === 'string' ? value.slice(0, max) : '';
  function postInformation(withSnapshot) {
    if (typeof window.qrazyNativeInfo !== 'function' || window.__qtcOn !== true) return;
    try { window.qrazyNativeInfo(JSON.stringify(withSnapshot && informationSnapshot ? {held: informationHeld, snap: informationSnapshot} : {held: informationHeld})); } catch {}
  }
  function hideInformation() { const was = informationHeld; informationHeld = false; clearInterval(informationClock); informationBox?.remove(); informationBox = null; if (was) postInformation(false); }
  function renderInformation() {
    informationBox?.remove(); informationBox = null; clearInterval(informationClock);
    if (!informationHeld || !informationSnapshot || !document.body) return;
    postInformation(true);
    const data = informationSnapshot;
    const box = document.createElement('section');
    box.setAttribute('aria-label', 'Current map information');
    box.style.cssText = 'position:fixed;top:50%;left:50%;transform:translate(-50%,-50%);width:calc(100% - 48px);max-width:1200px;max-height:90vh;overflow:hidden;box-sizing:border-box;z-index:2147483646;background:#0b1424f5;color:#f4f7fc;border:2px solid #fbbf24;border-radius:12px;box-shadow:0 12px 60px #000c;padding:24px;font:18px/1.45 system-ui,sans-serif;pointer-events:none';
    const add = (parent, tag, text, style = '') => {
      const node = document.createElement(tag); node.textContent = text; node.style.cssText = style; parent.append(node); return node;
    };
    const coloredText = (parent, text) => {
      const parts = text.split(/\^([0-9])/);
      const colors = ['#000','#f00','#0f0','#ff0','#3D65E9','#0ff','#f0f','#fff','#000'];
      let color = '';
      if (parts[0]) add(parent, 'span', parts[0]);
      for (let i = 1; i < parts.length; i += 2) {
        if (parts[i] !== '9') color = colors[Number(parts[i])];
        if (parts[i + 1]) add(parent, 'span', parts[i + 1], `color:${color || 'inherit'}`);
      }
    };
    const playerName = (parent, row) => {
      const run = add(parent, 'span', '', 'display:flex;align-items:baseline;min-width:0;max-width:100%;gap:8px');
      if (row.playerNumber !== null) add(run, 'span', '#' + row.playerNumber, 'color:#9eafc5;font-size:0.82em;font-variant-numeric:tabular-nums;flex:none;min-width:3ch;text-align:right;white-space:nowrap');
      const name = add(run, 'span', '', 'min-width:0;overflow-wrap:anywhere');
      coloredName(name, row);
    };
    const coloredName = (parent, row) => {
      if (!row.clanTag) { coloredText(parent, row.coloredName || row.name); return; }
      // One inline run lets layout measure and truncate tag + space + name together.
      const run = add(parent, 'span', '', 'display:block;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap');
      const tag = add(run, 'span', '', `opacity:0.85;${row.clanOfficial ? 'text-decoration-line:underline;text-decoration-color:#eef3f4;text-decoration-thickness:1px;text-underline-offset:2px;' : ''}`);
      const small = add(tag, 'span', '', 'font-size:0.78em;vertical-align:baseline');
      coloredText(small, row.clanTag);
      add(tag, 'span', ' ');
      // Separate color parsing resets the name to its inherited default color.
      coloredText(run, row.coloredBaseName || row.name);
    };
    const comparison = (parent, text) => {
      if (!text) return;
      add(parent, 'div', `${text} vs WR`, `font-size:13px;color:${text.startsWith('-') ? '#86efac' : text.startsWith('+') ? '#fca5a5' : '#c3cfdf'}`);
    };
    add(box, 'div', data.map || 'No current map', 'font-size:28px;font-weight:800;color:#fbbf24;overflow-wrap:anywhere');
    add(box, 'div', `${data.mode || '\u2014'} - Physics: ${data.physics || '\u2014'} - Mode: ${data.category || '\u2014'} - Session: ${data.sessionTime || '\u2014'}${data.mapTime ? ` - Map: ${data.mapTime}` : ''}`, 'color:#c3cfdf;margin:4px 0 18px');
    const records = add(box, 'div', '', 'display:grid;grid-template-columns:repeat(6,minmax(0,1fr));gap:8px;margin-bottom:18px');
    const boards = data.profileRecords.length ? data.profileRecords : ['pql','vql'].flatMap(physics => ['w','s','h'].map(category => ({physics, category})));
    for (const board of boards) {
      const {physics, category} = board;
      const profile = data.profileRecords.length > 0;
      const record = profile ? board : data.records.find(r => r.physics === physics && r.category === category);
      const selection = profile ? data.activeProfileRecord : data.activeRecord;
      const active = profile ? selection?.profileId === board.profileId : selection?.physics === physics && selection?.category === category;
      const title = profile ? board.label : `${physics.toUpperCase()} ${category === 'w' ? 'WEAPONS' : category === 'h' ? 'HOOK' : 'STRAFE'}`;
      const card = add(records, 'div', '', `background:${active ? '#1d2535' : '#152238'};border:2px solid ${active ? '#8a7a45' : 'transparent'};border-radius:6px;padding:8px 9px;min-width:0;display:flex;flex-direction:column;align-items:flex-start`);
      if (active) {
        const label = selection.source === 'pov' ? 'WATCHING' : 'YOU';
        card.setAttribute('aria-label', `${title} world record \u2014 ${label}`);
      }
      add(card, 'div', `${title} \u00b7 WR`, 'font-size:13px;font-weight:750;color:#fbbf24');
      const recordTime = record?.state === 'ready' ? record.time || 'No record' : record?.state === 'loading' ? 'Loading\u2026' : 'Unavailable';
      const time = add(card, 'div', '', 'font-size:20px;font-weight:700;font-variant-numeric:tabular-nums');
      // Keep the game's plain-text verification mark, styling only its presentation.
      const question = record?.state === 'ready' ? / \?(?= old$|$)/.exec(recordTime) : null;
      if (question) {
        add(time, 'span', recordTime.slice(0, question.index));
        const mark = add(time, 'span', ' ?', 'font-size:11px;font-weight:400;color:#94a3b8;vertical-align:super');
        mark.setAttribute('aria-label', 'Unverified');
        mark.setAttribute('title', 'Unverified record');
        add(time, 'span', recordTime.slice(question.index + question[0].length));
      } else time.textContent = recordTime;
      const name = add(card, 'div', '', 'font-size:14px;color:#b8c8dc;overflow-wrap:anywhere');
      if (record?.state === 'ready') coloredName(name, record); else name.textContent = 'Awaiting game data';
    }
    const columns = add(box, 'div', '', 'display:grid;gap:14px');
    let table = null, body = null;
    function panel(title, rows) {
      if (!table) {
        table = add(columns, 'table', '', 'width:100%;border-collapse:collapse;font-size:17px;table-layout:fixed');
        const head = document.createElement('thead'); table.append(head);
        const hr = document.createElement('tr'); head.append(hr);
        ['Player','PB','Session best','Ping'].forEach((h, i) => add(hr, 'th', h, `width:${[46,22,22,10][i]}%;text-align:${i ? 'right' : 'left'};color:#9eafc5;font-size:14px;padding:6px 12px;border-bottom:1px solid #40516a`));
        body = document.createElement('tbody'); table.append(body);
      }
      const gr = document.createElement('tr'); body.append(gr);
      const gc = add(gr, 'td', title, 'font-size:18px;font-weight:750;color:#fbbf24;background:#19263a;padding:8px 12px');
      gc.colSpan = 4;
      rows.forEach(row => {
        const tr = document.createElement('tr'); body.append(tr);
        const watching = data.mode === 'Spectating' && row.watching;
        const self = ['Multiplayer', 'Solo'].includes(data.mode) && row.you;
        const highlight = watching ? 'WATCHING' : self ? 'YOU' : null;
        if (highlight) {
          tr.style.cssText = 'background:#1d2535';
          tr.setAttribute('aria-label', `${row.name} \u2014 ${highlight}`);
        }
        [row.name, row.pb || '\u2014', row.sessionBest || '\u2014', row.ping || '\u2014'].forEach((cell, i) => {
          const td = add(tr, 'td', i === 0 ? '' : cell, `text-align:${i ? 'right' : 'left'};padding:8px 12px;border-bottom:1px solid #26354b;overflow-wrap:anywhere;font-variant-numeric:tabular-nums;${i ? 'white-space:nowrap' : ''}`);
          if (i === 0) playerName(td, row);
          if (i === 1 && row.pb && row.pb !== '\u2014') comparison(td, row.pbWrComparison);
          if (i === 2 && row.sessionBest && row.sessionBest !== '\u2014') comparison(td, row.sessionWrComparison);
        });
      });
    }
    if (data.multiplayer.state === 'disconnected' && data.mode !== 'Solo') add(columns, 'div', 'Not connected to multiplayer.', 'padding:14px;background:#152238;border-radius:6px;color:#cbd7e7');
    else if (!data.groups.some(group => group.rows.length)) add(columns, 'div', 'No active players.', 'color:#cbd7e7');
    for (const group of data.groups) if (group.rows.length) panel(group.label, group.rows);
    const spectators = add(box, 'div', '', 'display:flex;gap:16px;align-items:baseline;border-top:1px solid #40516a;padding-top:12px;margin-top:16px');
    add(spectators, 'div', 'SPECTATORS:', 'font-size:14px;font-weight:800;color:#9eafc5');
    const spectatorNames = add(spectators, 'div', '', 'display:flex;flex-wrap:wrap;gap:8px;font-size:16px;min-width:0');
    if (!data.spectators.length) spectatorNames.textContent = 'None';
    for (const row of data.spectators) {
      const chip = add(spectatorNames, 'span', '', `background:#19263a;border:1px solid #52637b;border-radius:5px;padding:3px 10px;overflow-wrap:anywhere;${row.clanTag ? 'min-width:0;max-width:100%;box-sizing:border-box;' : ''}`);
      playerName(chip, row);
    }
    const playerCount = data.mode === 'Solo' ? data.groups.reduce((count, group) => count + group.rows.length, 0) + data.spectators.length : data.multiplayer.total;
    const footer = add(box, 'div', '', 'display:flex;justify-content:space-between;align-items:baseline;gap:16px;font-size:13px;color:#9eafc5;margin-top:12px');
    add(footer, 'div', `${playerCount} ${playerCount === 1 ? 'player' : 'players'} \u00b7 Release Tab to return${data.legacy ? ' \u00b7 Category, PB, session-best and WR data need the updated game adapter' : data.mode === 'Solo' ? ' \u00b7 Session best: local untainted finish, not server-verified' : ' \u00b7 Session best: hub-reported, not replay-verified'}`, 'min-width:0');
    const clock = add(footer, 'div', '', 'flex:none;font-variant-numeric:tabular-nums');
    const tick = () => { clock.textContent = new Date().toLocaleTimeString([], {hour: '2-digit', minute: '2-digit'}); };
    tick(); informationClock = setInterval(tick, 1000);
    document.body.append(box); informationBox = box;
  }
  const information = {
    version: 1,
    layoutVersion: 3,
    supportsProfileRecords: true,
    supportsPlayerNumbers: true,
    supportsHookBoards: true,
    report(value) {
      const states = ['loading', 'ready', 'unavailable', 'disconnected'];
      if (!value || !states.includes(value.leaderboard?.state) || !states.includes(value.multiplayer?.state) ||
          !Array.isArray(value.leaderboard.rows) || !Array.isArray(value.multiplayer.rows) ||
          value.leaderboard.rows.length > 10 || value.multiplayer.rows.length > 10) throw new TypeError('Invalid information snapshot');
      const rows = value.leaderboard.rows.map(r => ({rank: infoText(r.rank, 12), name: infoText(r.name, 64), time: infoText(r.time, 48)}));
      const players = value.multiplayer.rows.map(r => ({name: infoText(r.name, 64), status: infoText(r.status, 32), detail: infoText(r.detail, 64), ping: infoText(r.ping, 16)}));
      const clan = r => ({clanTag: infoText(r.clanTag, 192), clanOfficial: r.clanOfficial === true, coloredBaseName: infoText(r.coloredBaseName, 192)});
      const player = r => ({...clan(r), playerNumber: Number.isSafeInteger(r.playerNumber) && r.playerNumber >= 0 ? r.playerNumber : null, watching: r.watching === true, you: r.you === true, coloredName: infoText(r.coloredName, 192), pbWrComparison: infoText(r.pbWrComparison, 32), sessionWrComparison: infoText(r.sessionWrComparison, 32), name: infoText(r.name, 96), pb: infoText(r.pb, 48), sessionBest: infoText(r.sessionBest, 48), ping: infoText(r.ping, 16)});
      const legacy = !Array.isArray(value.multiplayer.groups);
      let groups, spectators;
      if (legacy) {
        const active = players.filter(r => r.status !== 'Spectating');
        groups = active.length ? [{label: 'Players \u00b7 category data unavailable', rows: active.map(player)}] : [];
        spectators = players.filter(r => r.status === 'Spectating').map(player);
      } else {
        if (value.multiplayer.groups.length > 64 || !Array.isArray(value.multiplayer.spectators) || value.multiplayer.spectators.length > 64) throw new TypeError('Invalid category snapshot');
        let count = value.multiplayer.spectators.length;
        groups = value.multiplayer.groups.map(g => {
          if (!Array.isArray(g.rows) || g.rows.length > 64) throw new TypeError('Invalid category rows');
          count += g.rows.length;
          return {label: infoText(g.label, 64), rows: g.rows.map(player)};
        });
        if (count > 64) throw new TypeError('Roster exceeds 64 players');
        spectators = value.multiplayer.spectators.map(player);
      }
      const viewerRank = r => r.yourRank === null || (Number.isSafeInteger(r.yourRank) && r.yourRank > 0)
        ? {yourRank: r.yourRank} : {};
      if (value.records !== undefined && (!Array.isArray(value.records) || value.records.length > 6)) throw new TypeError('Invalid records');
      const records = (value.records || []).map(r => {
        if (!['pql','vql'].includes(r.physics) || !['w','s','h'].includes(r.category) || !states.includes(r.state)) throw new TypeError('Invalid record board');
        return {...clan(r), ...viewerRank(r), physics:r.physics, category:r.category, state:r.state, name:infoText(r.name, 96), coloredName:infoText(r.coloredName, 192), time:infoText(r.time, 48)};
      });
      if (value.profileRecords !== undefined && (!Array.isArray(value.profileRecords) || value.profileRecords.length > 1)) throw new TypeError('Invalid profile records');
      const profileRecords = (value.profileRecords || []).map(r => {
        if (!r || typeof r.profileId !== 'string' || !r.profileId.trim() || r.profileId.length > 96 ||
            typeof r.label !== 'string' || !r.label.trim() || r.label.length > 64 ||
            !['pql','vql'].includes(r.physics) || !['w','s','h'].includes(r.category) ||
            !['loading','ready','unavailable'].includes(r.state)) throw new TypeError('Invalid profile record board');
        return {...clan(r), ...viewerRank(r), profileId:r.profileId, label:r.label, physics:r.physics, category:r.category, state:r.state,
          name:infoText(r.name, 96), coloredName:infoText(r.coloredName, 192), time:infoText(r.time, 48)};
      });
      const profileActive = value.activeProfileRecord;
      const activeProfileRecord = profileActive && typeof profileActive.profileId === 'string' &&
        profileRecords.some(r => r.profileId === profileActive.profileId) && ['self','pov'].includes(profileActive.source)
        ? {profileId:profileActive.profileId, source:profileActive.source} : null;
      // Only explicit game-owned POV context can select a board. Missing/invalid data clears it.
      const active = value.activeRecord;
      const activeRecord = active && ['pql','vql'].includes(active.physics) && ['w','s','h'].includes(active.category) && ['self','pov'].includes(active.source)
        ? {physics: active.physics, category: active.category, source: active.source} : null;
      informationSnapshot = {map: infoText(value.map), mode: infoText(value.mode, 32), physics: infoText(value.physics, 32), sessionTime: infoText(value.sessionTime, 32), mapTime: infoText(value.mapTime, 32),category: infoText(value.category, 32), activeRecord,
        groups, spectators, records, profileRecords, activeProfileRecord, legacy,
        leaderboard: {state: value.leaderboard.state, rows}, multiplayer: {state: value.multiplayer.state, rows: players,
          total: Number.isSafeInteger(value.multiplayer.total) && value.multiplayer.total >= players.length ? value.multiplayer.total : players.length}};
      renderInformation();
    },
    setHeld(value) {
      if (value !== true) { hideInformation(); return; }
      const target = document.activeElement;
      if (window.__qtcOn !== true && (!document.hasFocus() || target?.isContentEditable || /^(INPUT|TEXTAREA|SELECT)$/.test(target?.tagName || ''))) return;
      informationHeld = true; renderInformation();
    },
    clear() { hideInformation(); informationSnapshot = null; }
  };
  window.addEventListener('keyup', event => { if (event.code === 'Tab') hideInformation(); }, true);
  window.addEventListener('blur', () => { if (window.__qtcOn !== true) hideInformation(); });
  window.addEventListener('pagehide', information.clear);
  document.addEventListener('focusin', () => { if (window.__qtcOn !== true) hideInformation(); });

  const pending = new Map(), moves = new Set(), states = new Set(), fullscreen = new Set();
  let gameStatusNotice;
  const assetCall = async (op, args) => (await rpc('assets', {op,args})).data;
  function encodeBytes(bytes) {
    if (bytes instanceof ArrayBuffer) bytes = new Uint8Array(bytes);
    if (!(bytes instanceof Uint8Array) || bytes.length < 1 || bytes.length > 1048576) throw new RangeError('Asset chunks must contain 1–1048576 bytes');
    // Native codec where Chromium has it: this runs on the game's main thread, once per MB of every pack.
    if (bytes.toBase64) return bytes.toBase64();
    let text = '';
    for (let i=0;i<bytes.length;i+=8192) text += String.fromCharCode(...bytes.subarray(i,i+8192));
    return btoa(text);
  }
  // Group only same-turn map probes. Never reuse results across scans or downloads.
  let mapChecks = null;
  function hasAsset(kind,key) {
    if (kind !== 'map' || typeof key !== 'string') return assetCall('has',[kind,key]);
    return new Promise((resolve,reject) => {
      if (!mapChecks) {
        const batch = mapChecks = [];
        queueMicrotask(async () => {
          if (mapChecks === batch) mapChecks = null;
          if (batch.length > 1) {
            try {
              const results = await assetCall('hasMaps',[batch.map(item => item.key)]);
              if (Array.isArray(results) && results.length === batch.length && results.every(v => typeof v === 'boolean')) {
                batch.forEach((item,i) => item.resolve(results[i]));
                return;
              }
            } catch { /* Retry individually so a corrupt entry cannot hide other maps. */ }
          }
          for (const item of batch) assetCall('has',['map',item.key]).then(item.resolve,item.reject);
        });
      }
      mapChecks.push({key,resolve,reject});
      if (mapChecks.length === 4) mapChecks = null;
    });
  }
  const assets = {
    version: 1, supportedKinds: Object.freeze(['map','sound','shader','texture','model']),
    has: hasAsset,
    openRead: (kind,key) => assetCall('openRead',[kind,key]),
    async readChunk(token) {
      const value=await assetCall('readBinary',[token]);
      if (!(value.buffer instanceof ArrayBuffer)) throw new Error('Missing asset chunk');
      return {bytes:new Uint8Array(value.buffer),done:value.done};
    },
    closeRead: token => assetCall('closeRead',[token]),
    beginWrite: descriptor => assetCall('beginWrite',[descriptor]),
    writeChunk: (token,bytes) => assetCall('writeChunk',[token,encodeBytes(bytes)]),
    finishWrite: token => assetCall('finishWrite',[token]),
    abortWrite: token => assetCall('abortWrite',[token])
  };
  function showStatus(value) {
    if (value.phase === 'error') information.clear();
    gameStatusNotice?.remove(); gameStatusNotice = null;
    if (!['warning','error'].includes(value.phase) || !document.body) return;
    const box=document.createElement('section'); box.setAttribute('role','status');box.setAttribute('aria-live','polite');
    box.style.cssText='position:fixed;bottom:32px;left:50%;transform:translateX(-50%);width:calc(100% - 48px);max-width:820px;box-sizing:border-box;z-index:2147483647;background:#0b1424;color:white;border:2px solid #fbbf24;border-left:8px solid #fbbf24;border-radius:10px;padding:22px 28px;font:18px/1.45 system-ui;box-shadow:0 8px 40px #000b;pointer-events:'+ (value.phase==='error'?'auto':'none');
    const title=document.createElement('strong');title.style.cssText='display:block;color:#fbbf24;font-size:22px;margin-bottom:6px';title.textContent=value.phase==='loading'?'Loading — please wait':value.phase==='error'?'Game needs recovery':'Notice';
    const text=document.createElement('div');text.textContent=value.message;box.append(title,text);
    if (value.phase==='loading' && ['map','assets','graphics'].includes(value.stage)) { const note=document.createElement('p');note.textContent='Frame rate may drop temporarily while the game prepares these resources.';box.append(note); }
    if (value.phase==='error' && value.recovery==='reload') { const button=document.createElement('button');button.textContent='Reload game';button.onclick=()=>rpc('retry');box.append(button); }
    document.body.append(box);gameStatusNotice=box;
  }
  async function reportStatus(value) {
    if (!value || !['loading','ready','warning','error'].includes(value.phase) || !['server','map','assets','graphics','game'].includes(value.stage||'game') || !['none','reload'].includes(value.recovery||'none') || value.recovery==='reload'&&value.phase!=='error') throw new TypeError('Invalid game status');
    const checked={phase:value.phase,stage:value.stage||'game',recovery:value.recovery||'none'};
    for (const [field,limit] of [['message',500],['code',80],['details',2000]]) {
      const text=value[field] ?? '';if(typeof text!=='string'||text.length>limit||/[\u0000-\u0008\u000b\u000c\u000e-\u001f\u007f]/.test(text))throw new TypeError('Invalid status text');checked[field]=text.trim();
    }
    if (checked.phase!=='ready'&&!checked.message)throw new TypeError('Expected status message');
    await rpc('status',checked);showStatus(checked);
  }

  // Match the game's complete desktop-updates v1 contract. Site deployments
  // are independent of signed native client releases.
  let gameRestart=false,gameRequired=false;
  let loadedBuild = null, siteOutdated = false, siteBusy = false, siteDismissed = false, siteNotice;
  const updateListeners = new Set();
  const validBuild = value => typeof value === 'string' && /^[a-f0-9]{7,40}$/.test(value);
  const combinedState = state => ({...state, gameRefreshNeeded:siteOutdated});
  function renderSiteUpdate() {
    siteNotice?.remove();siteNotice=null;
    renderClientNotice();
    const menu=document.getElementById('overlay');if(!menu||!siteOutdated||!siteDismissed)return;
    const reminder=document.createElement('button');reminder.type='button';reminder.textContent=gameRestart?'Restart Qrazy':'Game update available';reminder.style.cssText='position:fixed;bottom:64px;right:16px;z-index:2147483645;width:auto;background:#0b1424;color:#fbbf24;border:1px solid #fbbf24;padding:10px;font:15px system-ui;letter-spacing:normal';
    reminder.onclick=event=>{event.preventDefault();event.stopPropagation();if(event.isTrusted){siteDismissed=false;renderSiteUpdate();}};menu.append(reminder);siteNotice=reminder;
  }
  async function checkSiteUpdate() {
    // Versioned pages supply both the update action and compatibility decision.
    if (document.documentElement?.dataset.gameVersion || !loadedBuild || siteBusy || siteOutdated) return;
    siteBusy=true;
    try {
      const response=await fetch('https://qrazy-game.onrender.com/build.json',{cache:'no-store',credentials:'omit',redirect:'error',signal:AbortSignal.timeout(10000)});
      if (!response.ok) return;
      const reader=response.body.getReader();let size=0;const chunks=[];
      try { while(true) { const {done,value}=await reader.read();if(done)break;size+=value.length;if(size>4096)throw new Error('Build response too large');chunks.push(value); } }
      finally { await reader.cancel(); }
      const bytes=new Uint8Array(size);let offset=0;for(const chunk of chunks){bytes.set(chunk,offset);offset+=chunk.length;}
      const build=JSON.parse(new TextDecoder().decode(bytes));
      if(validBuild(build.commit)&&build.commit!==loadedBuild){siteOutdated=true;renderSiteUpdate();updates.getState().then(state=>emit(updateListeners,state)).catch(()=>{});}
    } catch { /* Offline or invalid responses never interrupt gameplay. */ }
    finally { siteBusy=false; }
  }
  const updates=Object.freeze({
    version:1,
    getState:async()=>combinedState((await rpc('update-state')).data),
    check:async()=>{await checkSiteUpdate();return combinedState((await runClientUpdate(false)).data);},
    download:async()=>{return combinedState((await runClientUpdate(false)).data);},
    install:()=>runClientUpdate(true),
    refreshGame:async()=>{release();const result=await rpc('refresh-game');if(!result.ok)throw new Error('Unable to refresh game');return true;},
    gameUpdate:(restart,required)=>{
      if(siteOutdated&&(!restart||gameRestart)&&(!required||gameRequired))return;
      gameRestart ||= restart===true;gameRequired ||= required===true;
      siteOutdated=true;siteDismissed=false;renderSiteUpdate();
      updates.getState().then(state=>emit(updateListeners,state)).catch(()=>{});
    },
    reportLoadedBuild:async commit=>{if(validBuild(commit)){if(!loadedBuild)loadedBuild=commit;await checkSiteUpdate();}return {outdated:siteOutdated};},
    onChange:fn=>subscribe(updateListeners,fn)
  });
  const siteTimer=setInterval(checkSiteUpdate,5*60*1000);
  window.addEventListener('focus',checkSiteUpdate);
  window.addEventListener('pagehide',()=>clearInterval(siteTimer));
  document.addEventListener('DOMContentLoaded',()=>{
    const style=document.createElement('style');style.textContent='#overlay #update-popup{display:none!important}';(document.head||document.documentElement).append(style);
    updates.reportLoadedBuild(document.documentElement.dataset.build).catch(()=>{});renderSiteUpdate();
  });


  let clientNoticeState=null, clientNoticeDismissed='', clientCheckBusy=false, clientCheckTime=0, clientMessage=null;
  let clientUpdateBusy=false, clientUpdateDone, clientUpdateMessage='', clientUpdateGeneration=0;
  const clientMessageKey='qrazy-client-message-seen', clientMessageDismissedNow=new Set();
  function clientMessageSeen(id){
    if(clientMessageDismissedNow.has(id))return true;
    try{return localStorage.getItem(clientMessageKey)===id;}catch{return false;}
  }
  function clientMessageDismiss(id){clientMessageDismissedNow.add(id);try{localStorage.setItem(clientMessageKey,id);}catch{}}
  function updateActivity(text) {
    const status=document.createElement('section');
    status.setAttribute('role','status');
    status.style.cssText='position:fixed;bottom:32px;left:50%;transform:translateX(-50%);z-index:2147483647;width:min(460px,calc(100% - 64px));background:#0b1424;color:#edf2fa;border:2px solid #fbbf24;border-radius:12px;padding:16px;font:16px/1.5 system-ui;box-shadow:0 12px 40px #000a;pointer-events:none';
    const label=document.createElement('strong');
    label.textContent=text;
    const progress=document.createElement('progress');
    progress.setAttribute('aria-label',text);
    progress.style.cssText='display:block;width:100%;margin-top:8px;accent-color:#fbbf24';
    status.append(label,progress);
    document.body.append(status);
    return status;
  }
  async function runClientUpdate(install, knownAvailable=false) {
    if(clientUpdateBusy)throw Error('An update action is already running.');
    const activity=updateActivity(install?'Preparing to install the Qrazy update…':
      knownAvailable?'Downloading and verifying the Qrazy update…':'Checking for and downloading a Qrazy update…');
    clientUpdateBusy=true;
    let finish;
    clientUpdateDone=new Promise(resolve=>{finish=resolve;});
    ++clientUpdateGeneration;
    clientUpdateMessage='';
    try {
      const reply=await rpc(install?'update-install':'update-check');
      if(!reply.ok||!reply.data)throw Error(reply.error||(install?'Installation could not start.':'Download failed.'));
      if(install){
        clientUpdateMessage=reply.data.phase==='cancelled'?'Installation cancelled. Qrazy is still open.':'Closing Qrazy to install the update…';
      }else{
        clientNoticeState=reply.data;
        clientUpdateMessage=reply.data.phase==='ready'?'Download complete. The update is ready to install.':
          reply.data.phase==='current'?'Qrazy is up to date.':reply.data.message||'Update check complete.';
        emit(updateListeners,combinedState(reply.data));
      }
      return reply;
    } catch(error) {
      clientUpdateMessage=(install?'Could not start installation. ':'Could not download the update. ')+error.message+' Try again from the Client menu.';
      throw Error(clientUpdateMessage);
    } finally {
      activity.remove();
      clientUpdateBusy=false;
      finish();
    }
  }
  async function checkClientNotice() {
    const menu=document.getElementById('overlay');
    if(!menu||!menu.getClientRects().length||document.visibilityState==='hidden'||!document.hasFocus()||clientCheckBusy||clientUpdateBusy||Date.now()-clientCheckTime<5*60*1000)return;
    clientCheckBusy=true;
    clientCheckTime=Date.now();
    const generation=clientUpdateGeneration;
    try { const reply=await rpc('update-notice');if(generation===clientUpdateGeneration&&reply.ok&&reply.data){clientCheckTime=Date.now();clientNoticeState=reply.data;clientMessage=reply.data.notice||null;renderClientNotice();} }
    catch { /* Offline checks stay quiet; the manual check remains available. */ }
    finally { clientCheckBusy=false; }
  }
  function renderClientNotice() {
    const menu=document.getElementById('overlay');
    document.getElementById('qrazy-client-update-notice')?.remove();
    const state=clientNoticeState,clientAvailable=state&&['available','ready'].includes(state.phase),showClient=clientAvailable&&clientNoticeDismissed!==state.version,showGame=siteOutdated&&!siteDismissed;
    const message=clientMessage&&!clientMessageSeen(clientMessage.id)?clientMessage:null;
    if(!menu||(!showClient&&!showGame&&!message))return;
    const box=document.createElement('section');box.id='qrazy-client-update-notice';box.setAttribute('role','status');
    box.style.cssText='position:fixed;top:50%;left:50%;transform:translate(-50%,-50%);width:min(560px,calc(100% - 64px));max-height:75vh;overflow:auto;z-index:2147483646;background:#0b1424;color:#edf2fa;border:2px solid #fbbf24;border-radius:12px;padding:24px;font:16px/1.5 system-ui;box-shadow:0 12px 60px #000c';
    const add=(tag,text)=>{const el=document.createElement(tag);el.textContent=text;box.append(el);return el;};
    add('h2',showClient||showGame?'Updates available':'Message from Qrazy').style.cssText='color:#fbbf24;margin-top:0';
    const action=(label,fn)=>{const b=add('button',label);b.type='button';b.style.cssText='width:auto;margin:8px 12px 0 0;padding:10px 16px;font:16px system-ui;letter-spacing:normal';b.onclick=async event=>{event.preventDefault();event.stopPropagation();if(!event.isTrusted||b.disabled)return;b.disabled=true;try{await fn();}catch(error){add('p',error.message);}finally{b.disabled=false;}};return b;};
    if(message){
      add('h3',message.title);const pre=add('pre','');pre.style.cssText='white-space:pre-wrap;overflow-wrap:anywhere;font:inherit';
      // Any http(s) link in this release message is clickable and opens in the default browser.
      for(const [i,part] of message.message.split(/(https?:\/\/[^\s<>"']+)/).entries()){
        if(i%2){const a=document.createElement('a');a.textContent=part;a.href=part;a.target='_blank';a.rel='noopener noreferrer';a.style.color='#fbbf24';pre.append(a);}else pre.append(document.createTextNode(part));
      }
    }
    if(showClient){
      add('h3','Client update · v'+state.version);
      add('p','Installed: v'+state.installedVersion+'. Installing closes Qrazy. Reopen it after installation finishes.');
      if(clientUpdateMessage)add('p',clientUpdateMessage);
      if(state.notes)add('pre',state.notes).style.cssText='white-space:pre-wrap;overflow-wrap:anywhere;font:inherit';
      action(state.phase==='ready'?'Install client update':'Download client update',async()=>{
        try { await runClientUpdate(state.phase==='ready',true); }
        finally { renderClientNotice(); }
      });
    }
    if(showGame){
      add('h3',gameRestart?'Game core update':'Game update');
      add('p',(gameRequired?'Runs cannot be saved until you update. ':'Optional update. ')+
        (gameRestart?'Qrazy will close and reopen to load the new core.':'Refreshing reloads the game page.')+' This ends your current run.');
      if(gameRestart)action('Restart Qrazy',async()=>{
        if(clientUpdateBusy)throw Error('Wait for the client update to finish.');
        const reply=await rpc('restart-game');
        if(!reply.ok)throw Error('Quit Qrazy and open it again to update.');
      });
      else action(showClient?'Refresh game only':'Refresh game',()=>updates.refreshGame());
    }
    action(message&&!showClient&&!showGame?'OK':'Later',()=>{if(showClient)clientNoticeDismissed=state.version;if(showGame)siteDismissed=true;if(message)clientMessageDismiss(message.id);renderSiteUpdate();});
    menu.append(box);
  }


  function gameGraphicsSnapshot() {
    const snapshot={status:'Game renderer unavailable'};
    try {
      // Read the game's existing WebGL2 canvas; never allocate a diagnostic context.
      const canvas=document.querySelector('#viewport > canvas');
      if(canvas) {
        const gl=canvas.getContext('webgl2');
        if(gl) {
          snapshot.status=gl.isContextLost()?'Context lost':'Available';
          snapshot.drawingBuffer=[gl.drawingBufferWidth,gl.drawingBufferHeight];
          snapshot.canvasCssPixels=[canvas.clientWidth,canvas.clientHeight];
          snapshot.contextAttributes=gl.getContextAttributes();
          if(!gl.isContextLost()) {
            snapshot.api=gl.getParameter(gl.VERSION);snapshot.shadingLanguage=gl.getParameter(gl.SHADING_LANGUAGE_VERSION);
            snapshot.samples=gl.getParameter(gl.SAMPLES);snapshot.maxTextureSize=gl.getParameter(gl.MAX_TEXTURE_SIZE);
            const debug=gl.getExtension('WEBGL_debug_renderer_info');
            snapshot.gpu=debug?gl.getParameter(debug.UNMASKED_RENDERER_WEBGL):'Not exposed by browser';
            snapshot.vendor=debug?gl.getParameter(debug.UNMASKED_VENDOR_WEBGL):'Not exposed by browser';
          }
        }
      }
    }catch{snapshot.status='Game renderer details unavailable';}
    try {
      const settings=JSON.parse(localStorage.getItem('qlrace-controls-v1'))?.settings;
      snapshot.savedGraphicsSettings={};
      for(const key of ['antialias','renderScale','autoScale','picmip','mirrors','marks','markTime','sortTranslucent','fastSky','volumeFog','mapFx','drawPlayers','showGhost','fov']) {
        const value=settings?.[key];
        if(typeof value==='boolean'||(typeof value==='number'&&Number.isFinite(value)))snapshot.savedGraphicsSettings[key]=value;
      }
    }catch{snapshot.savedGraphicsSettings='Unavailable';}
    snapshot.devicePixelRatio=window.devicePixelRatio;snapshot.viewportCssPixels=[innerWidth,innerHeight];
    snapshot.pageVisibility=document.visibilityState;
    if(informationSnapshot)snapshot.mapContext={map:informationSnapshot.map,mode:informationSnapshot.mode,physics:informationSnapshot.physics};
    return snapshot;
  }
  function supportGraphicsText(g,game) {
    const missing='Unavailable',number=(value,digits=0)=>typeof value==='number'&&Number.isFinite(value)?value.toFixed(digits):missing;
    const notes=[];
    if(g.powerSource==='Battery')notes.push('Running on battery; Windows or the GPU driver may limit performance.');
    if(g.batterySaver)notes.push('Windows battery saver is enabled.');
    if(g.remoteSession)notes.push('Windows reports a remote desktop session; graphics behavior may differ.');
    if(g.displayChangedSinceStartup&&g.sdlVSync)notes.push('The window moved to another monitor after launch; the VSync frame clock still uses the startup monitor. Restart Qrazy on the intended monitor.');
    if(g.windowsGpuPreference==='Power saving')notes.push('Windows is configured to prefer a power-saving GPU for Qrazy.');
    if(g.memoryLoadPercent>=90)notes.push('System RAM is nearly full at the time of this report.');
    if(g.installationFreeGiB<1)notes.push('Less than 1 GiB free on the installation drive; asset saving may be restricted.');
    if(/swiftshader|llvmpipe|software|basic render/i.test(game.gpu||''))notes.push('The game renderer reports a software-rendering GPU.');
    if(game.status==='Context lost')notes.push('The game WebGL context is lost.');
    if(game.contextAttributes?.antialias&&game.drawingBuffer?.[0]*game.drawingBuffer?.[1]>8000000)notes.push('The game draws over 8 million pixels with antialiasing enabled; this can be demanding.');
    const vsync=typeof g.sdlVSync==='boolean'?(g.sdlVSync?'On':'Off'):(g.swapInterval===1?'On':g.swapInterval===0?'Off':missing);
    const plans={'381b4222-f694-41f0-9685-ff5bb260df2e':'Balanced','8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c':'High performance','a1841308-3541-4fab-bc81-f71556f20b4a':'Power saver'};
    if(plans[g.powerPlan]==='Power saver')notes.push('Windows Power saver plan is active.');
    return [
      'Qrazy graphics support report v2',
      'Generated: '+new Date().toISOString(),
      'Client: '+(g.client||missing),
      'OS: '+(g.windowsVersion||g.platform||missing),
      'CPU: '+(g.cpu||missing)+' · Logical processors: '+(g.logicalProcessors??missing),
      'RAM: '+number(g.ramTotalMiB/1024,1)+' GiB total · '+number(g.ramAvailableMiB/1024,1)+' GiB available · '+(g.memoryLoadPercent??missing)+'% used',
      'Power: '+(g.powerSource||missing)+' · Battery saver: '+(typeof g.batterySaver==='boolean'?(g.batterySaver?'On':'Off'):missing),
      'Windows power plan: '+(plans[g.powerPlan]||g.powerPlan||missing),
      'Windows GPU preference: '+(g.windowsGpuPreference||missing),
      'Display GPU: '+(g.presentationGpu||g.glRenderer||missing),
      'Game GPU: '+(game.gpu||missing),
      'Game renderer status: '+game.status,
      'Window: '+(g.pixelWidth||'?')+' × '+(g.pixelHeight||'?')+' pixels · Scale: '+number(g.displayScale*100)+'% · '+(g.fullscreen?'Fullscreen':'Windowed'),
      'Display: '+(g.displayName||missing)+' · '+(g.refreshHz??missing)+' Hz',
      'Game drawing buffer: '+(game.drawingBuffer?.join(' × ')||missing)+' pixels',
      'VSync: '+vsync+' · FPS limit: '+(g.maxFps??missing)+' · Requested rendering rate: '+(g.cefTarget??g.cefTargetFps??missing),
      'Frame clock: '+(g.frameClock||missing),
      'Runtime: CEF '+(g.cefVersion||missing)+' · Chromium '+(g.chromiumVersion||missing)+' · SDL '+(g.sdlVersion||missing),
      'Installation drive free space: '+number(g.installationFreeGiB,1)+' GiB',
      '',
      'Configuration checks:',
      ...(notes.length?notes:['No issues flagged by these limited configuration checks.']),
      '',
      'Technical snapshot (for support):',
      JSON.stringify({client:g,game},null,2),
      '',
      'Snapshot only: no gameplay history, FPS recording or automatic upload.',
      'Requested rendering rate is not measured FPS. RAM/free space are current snapshots.',
      'GPU driver versions are Windows interface versions. GPU budget/usage and host memory refer to the native host, not the Chromium GPU process or total GPU usage.',
      'Saved game settings may differ from temporary console overrides; absent settings use game defaults.',
      'Driver overlays, other applications and the exact circumstances of a drop are not captured.'
    ].join('\n');
  }
  function desktopPanel() {
    if (!document.body || document.getElementById('qrazy-prototype-tools')) return;
    // Match the menu insertion point; no game data is read.
    const menu=document.getElementById('overlay');if(!menu)return;
    if(!document.getElementById('client-quit')) {
      const quit=document.createElement('button');quit.id='client-quit';quit.type='button';quit.textContent='QUIT';
      quit.style.cssText='position:fixed;bottom:12px;left:16px;z-index:2147483645;background:#0b1424;color:#fbbf24;border:1px solid #fbbf24;padding:5px 12px;border-radius:5px;font:14px system-ui;width:auto;margin:0;letter-spacing:normal;cursor:pointer';
      quit.onclick=event=>{event.preventDefault();event.stopPropagation();if(event.isTrusted)rpc('quit').catch(()=>{});};
      states.add(value=>{quit.hidden=value.captured;});
      menu.append(quit);
    }
    const button=document.createElement('button');button.id='qrazy-prototype-tools';button.textContent='Client';button.style.cssText='position:fixed;bottom:12px;right:16px;z-index:2147483645;background:#0b1424;color:#fbbf24;border:1px solid #fbbf24;padding:5px 12px;border-radius:5px;font:14px system-ui';
    // Hide while captured; the game remains the authority for gameplay/menu state.
    states.add(value=>{button.hidden=value.captured;});
    button.onclick=async()=>{
      if(document.getElementById('qrazy-client-panel'))return;
      const panel=document.createElement('section');panel.id='qrazy-client-panel';panel.style.cssText='position:fixed;inset:10% 15%;overflow:auto;z-index:2147483647;background:#0b1424;color:#edf2fa;border:2px solid #fbbf24;border-radius:12px;padding:24px;font:16px/1.5 system-ui';
      const heading=document.createElement('h2');heading.textContent='Qrazy client';panel.append(heading);
      const versions=document.createElement('p');versions.textContent='Installed version: loading… · Next version: not checked';panel.append(versions);
      const report=document.createElement('pre');report.textContent='Check for updates to find and download a newer verified client, or open Changelog to read the notes.';report.style.cssText='white-space:pre-wrap;overflow-wrap:anywhere';report.setAttribute('role','status');panel.append(report);
      const actions=document.createElement('div');actions.style.cssText='display:flex;flex-wrap:wrap;gap:12px;margin-top:20px';panel.append(actions);
      let installButton=null,checkButton=null;
      const action=(label,fn,parent=actions)=>{const b=document.createElement('button');b.type='button';b.textContent=label;b.style.cssText='width:auto;margin:0;padding:10px 16px;font:15px system-ui;letter-spacing:normal';b.onclick=async event=>{if(!event.isTrusted||b.disabled)return;b.disabled=true;try{await fn();}catch(e){report.textContent=e.message;}finally{b.disabled=b===installButton?b.hidden:false;}};parent.append(b);return b;};
      let installedVersion='loading…';
      const showUpdate=state=>{installedVersion=state.installedVersion||installedVersion;versions.textContent=`Installed version: v${installedVersion} · Next version: ${state.version?'v'+state.version:state.phase==='current'?'none available':'not checked'}`;if(installButton){installButton.hidden=state.phase!=='ready';installButton.disabled=installButton.hidden;if(state.version)installButton.textContent=`Update to v${state.version}`;}if(checkButton)checkButton.hidden=state.phase==='ready';report.textContent=[state.phase?`Status: ${state.phase}`:'',(state.message||'').replace('Click Update to check and download.','Click Check for updates to check and download.'),state.notes||''].filter(Boolean).join('\n\n');};
      checkButton=action('Check for updates',async()=>{
        const reply=await runClientUpdate(false);
        showUpdate({...reply.data,message:clientUpdateMessage});
        renderClientNotice();
      });
      installButton=action('Install downloaded update',async()=>{
        await runClientUpdate(true);
        report.textContent=clientUpdateMessage;
        renderClientNotice();
      });installButton.disabled=true;installButton.hidden=true;
      action('Changelog',async()=>{report.textContent=(await rpc('changelog')).data;});
      action('Open install folder',async()=>{const reply=await rpc('open-folder');if(reply.ok===false)throw Error(reply.error);report.textContent='Opened the install folder. To uninstall, close Qrazy and delete that folder; your settings are inside it.';});
      action('Close panel',async()=>panel.remove());
      const menuLabel=document.createElement('label'),menuBox=document.createElement('input');menuLabel.hidden=true;menuLabel.style.cssText='display:block;margin-top:16px';
      menuBox.type='checkbox';menuBox.style.cssText='width:auto;margin:0 8px 0 0';menuLabel.append(menuBox,'Add Qrazy to the app menu');panel.append(menuLabel);
      rpc('menu-entry-get').then(reply=>{if(reply.ok!==false&&reply.data){menuBox.checked=reply.data.shown;menuLabel.hidden=false;}}).catch(()=>{});
      menuBox.onchange=async event=>{if(!event.isTrusted)return;const wanted=menuBox.checked;menuBox.disabled=true;try{const reply=await rpc('menu-entry-set',{enabled:wanted});if(reply.ok===false)throw Error(reply.error);}catch(e){menuBox.checked=!wanted;report.textContent=e.message;}finally{menuBox.disabled=false;}};
      const onEscape=event=>{if(!panel.isConnected)return removeEventListener('keydown',onEscape,true);if(event.key!=='Escape')return;event.preventDefault();event.stopPropagation();panel.remove();removeEventListener('keydown',onEscape,true);};
      addEventListener('keydown',onEscape,true);
      const diagnostics=document.createElement('details');diagnostics.style.cssText='margin-top:20px';
      const summary=document.createElement('summary');summary.textContent='Diagnostics';diagnostics.append(summary);
      const symptomLabel=document.createElement('label');symptomLabel.textContent='FPS problem details (optional, included when copying):';
      symptomLabel.style.cssText='display:block;margin-top:12px';
      const symptoms=document.createElement('textarea');symptoms.maxLength=1000;symptoms.rows=3;symptoms.placeholder='Usual FPS → FPS during drops; map; when it happens (loading, crowded area, turning, or seemingly random).';
      symptoms.style.cssText='display:block;width:100%;box-sizing:border-box;margin-top:6px;background:#111827;color:#e5e7eb;border:1px solid #64748b;padding:8px;font:inherit';
      symptomLabel.append(symptoms);diagnostics.append(symptomLabel);
      const diagnosticActions=document.createElement('div');diagnosticActions.style.cssText='display:flex;flex-wrap:wrap;gap:12px;margin-top:12px';diagnostics.append(diagnosticActions);
      action('Graphics report',async()=>{
        const g=(await rpc('diagnostics')).data;
        report.textContent=supportGraphicsText(g,gameGraphicsSnapshot());
      },diagnosticActions);
      action('Copy report',async()=>{if(!report.textContent)return;await rpc('clipboard-write',{text:report.textContent+(symptoms.value.trim()?'\n\nPlayer observations:\n'+symptoms.value.trim():'')});},diagnosticActions);
      panel.append(diagnostics);menu.append(panel);
      const generation=clientUpdateGeneration;
      if(clientUpdateBusy){
        report.textContent='Update in progress…';
        await clientUpdateDone;
        if(generation!==clientUpdateGeneration)return;
        if(clientNoticeState)showUpdate(clientNoticeState);
        report.textContent=clientUpdateMessage;
      }
      else if(clientNoticeState&&['available','ready'].includes(clientNoticeState.phase))showUpdate(clientNoticeState);
      else try {
        const reply=await rpc('update-state');
        if(generation===clientUpdateGeneration)showUpdate(reply.data);
      } catch(error) {
        if(generation===clientUpdateGeneration){
          versions.textContent='Installed version unavailable · Next version: not checked';
          report.textContent=error.message;
        }
      }
    };
    menu.append(button);
    const observer=new MutationObserver(checkClientNotice);observer.observe(menu,{attributes:true,attributeFilter:['style','class','hidden']});
    states.add(checkClientNotice);const timer=setInterval(checkClientNotice,30000);window.addEventListener('focus',checkClientNotice);
    window.addEventListener('pagehide',()=>{clearInterval(timer);observer.disconnect();},{once:true});checkClientNotice();
  }
  window.addEventListener('DOMContentLoaded',desktopPanel,{once:true});
  let next = 0, captured = false, generation = 0, sequence = 0, offset = 0, lastTime = -Infinity;
  function rpc(op, payload = null) {
    const id = ++next;
    return new Promise((resolve, reject) => {
      const timeout=op==='config-import'||op==='config-export'||op==='model-import'?310000:op==='update-notice'||op==='update-check'||op==='update-stage'||op==='update-install'||op==='update-rollback'?910000:30000;
      const timer = setTimeout(() => { pending.delete(id); reject(new Error('Native host reply timed out')); }, timeout);
      pending.set(id, value => { clearTimeout(timer); if (value?.ok === false && value.error) reject(new Error(value.error)); else resolve(value); });
      try { host(op, id, JSON.stringify(payload)); } catch (e) { clearTimeout(timer); pending.delete(id); reject(e); }
    });
  }
  function subscribe(set, fn) {
    if (typeof fn !== 'function') throw new TypeError('Expected callback');
    set.add(fn); return () => set.delete(fn);
  }
  function emit(set, value) { for (const fn of set) { try { fn(value); } catch (e) { console.error('Native bridge callback', e); } } }
  function release() {
    ++sequence; generation = 0;
    host('release', 0, 'null');
    if (captured) { captured = false; emit(states, { captured: false }); }
  }
  // Show measured presented frames per second in the game's FPS label (the game itself counts animation callbacks).
  let presentedFps=null;
  let presentDetail='';
  function updatePresentationLabel(){
    const label=document.getElementById('fps');if(!label||presentedFps===null)return;
    const current=label.textContent.replace(/ \(cap [^)]*\)/,'');
    const suffix=current.includes(' · ')?current.slice(current.indexOf(' · ')):'';
    const text=`${Math.round(presentedFps)} FPS${presentDetail}${suffix}`;
    if(label.textContent!==text)label.textContent=text;
    label.title='Successful SDL presents per second; not a physical scanout measurement';
  }
  window.addEventListener('DOMContentLoaded',()=>{
    const label=document.getElementById('fps');if(!label)return;
    const observer=new MutationObserver(updatePresentationLabel);
    observer.observe(label,{childList:true,characterData:true,subtree:true});
    window.addEventListener('pagehide',()=>observer.disconnect(),{once:true});updatePresentationLabel();
  });
  // VSync and Maximum FPS settings (saved; VSync off takes effect after a restart).
  const vsyncListeners = new Set(), maxFpsListeners = new Set(), backgroundMaxFpsListeners = new Set();
  const vsync = Object.freeze({
    getState: async () => (await rpc('vsync-get')).data,
    setEnabled: async enabled => { if (typeof enabled !== 'boolean') throw new TypeError('VSync must be a boolean'); return (await rpc('vsync-set', { enabled })).data; },
    onChange: fn => subscribe(vsyncListeners, fn)
  });
  const backgroundMaxFps = Object.freeze({
    getState: async () => (await rpc('background-max-fps-get')).data,
    setValue: async value => {
      if (!Number.isSafeInteger(value) || value < 0 || value > 10000)
        throw new TypeError('com_maxfps_background must be a whole number from 0 to 10000');
      return (await rpc('background-max-fps-set', { value })).data;
    },
    onChange: fn => subscribe(backgroundMaxFpsListeners, fn)
  });
  function backgroundFpsSetting() {
    const section = document.getElementById('display-section');
    if (!section || document.getElementById('qrazy-background-max-fps')) return;
    const label = document.createElement('label');
    const input = document.createElement('input');
    const error = document.createElement('p');
    Object.assign(input, { id: 'qrazy-background-max-fps', type: 'number', min: '0', max: '10000', step: '1', disabled: true });
    error.hidden = true;
    error.style.color = '#fbbf24';
    label.append('Background FPS limit (0 = off) ', input);
    section.append(label, error);

    let saved;
    const show = state => { saved = state.value; input.value = String(saved); };
    backgroundMaxFps.onChange(show);
    backgroundMaxFps.getState().then(state => {
      show(state);
      input.disabled = false;
    }).catch(e => { error.textContent = e.message; error.hidden = false; });
    input.addEventListener('change', async e => {
      if (!e.isTrusted) return;
      input.disabled = true;
      error.hidden = true;
      try { show(await backgroundMaxFps.setValue(input.valueAsNumber)); }
      catch (e) { input.value = String(saved); error.textContent = e.message; error.hidden = false; }
      finally { input.disabled = false; }
    });
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', backgroundFpsSetting, { once: true });
  else backgroundFpsSetting();
  const maxFps = Object.freeze({
    getState: async () => (await rpc('max-fps-get')).data,
    setValue: async value => { if (!Number.isSafeInteger(value) || value < 30 || value > 10000) throw new TypeError('com_maxfps must be a whole number from 30 to 10000'); return (await rpc('max-fps-set', { value })).data; },
    onChange: fn => subscribe(maxFpsListeners, fn)
  });
  const rawMouse = Object.freeze({
    async capture() {
      const token = ++sequence;
      let best = Infinity;
      for (let i = 0; i < 7; i++) {
        const before = performance.now(), clock = await rpc('clock'), after = performance.now();
        if (!clock.ok || token !== sequence) return false;
        if (after - before < best) { best = after - before; offset = (before + after) / 2 - clock.time; }
      }
      const result = await rpc('capture');
      if (token !== sequence) return false;
      if (!result.ok) { release(); return false; }
      generation = result.generation; captured = true; lastTime = -Infinity;
      emit(states, { captured: true }); return true;
    },
    release,
    onMove: fn => subscribe(moves, fn),
    onCaptureChange: fn => subscribe(states, fn)
  });
  /* Steam sign-in in the real browser; the host polls the server for the result and loads it in this view (see SteamClaim). */
  const steamFailed=new Set(),steamAlphabet='ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_';
  async function openSteam(options){
    const link=!!(options&&options.link);
    const code=Array.from(crypto.getRandomValues(new Uint8Array(48)),b=>steamAlphabet[b&63]).join('');
    let url;
    if(link){
      const res=await fetch('/auth/steam/link',{method:'POST',credentials:'same-origin',headers:{'Content-Type':'application/json','X-Qrazy-Auth':'1'},body:JSON.stringify({client:code})});
      if(!res.ok)throw new Error('Steam link request failed ('+res.status+')');
      const body=await res.json();
      if(!body||typeof body.url!=='string')throw new Error('Steam link request failed');
      url=new URL(body.url,location.origin).href;
    }else url=location.origin+'/auth/steam/start?client='+code+'&remember=1';
    await rpc('steam-start',{code,url});
  }
  Object.defineProperty(window, 'qrazyDesktop', { configurable: false, writable: false, value: Object.freeze({
    version: 1, prototype: true,
    steamLogin: true,
    openSteam,
    cancelSteam: () => rpc('steam-cancel').then(() => undefined),
    onSteamFailed: fn => subscribe(steamFailed, fn),
    rawMouseCapability: Object.freeze({ supported: null, backend: 'sdl3-wayland', reason: 'Compositor capture and hardware behaviour require manual verification; capture() reports the SDL request result.' }),
    rawMouse,
    updates,
    updates,
    information: Object.freeze(information),
    assets: Object.freeze(assets),
    status: Object.freeze({ version: 1, report: reportStatus }),
    graphics: Object.freeze({ getState: async () => (await rpc('diagnostics')).data }),
    config: Object.freeze({ version: 1, importFile: async () => (await rpc('config-import')).data, exportFile: async (name, text) => (await rpc('config-export', {name,text})).data }),
    models: Object.freeze({ version: 1, pickFile: async () => { const d=(await rpc('model-import')).data;if(d.cancelled)return null;const s=atob(d.base64),b=new Uint8Array(s.length);for(let i=0;i<s.length;i++)b[i]=s.charCodeAt(i);return new File([b],d.name,{type:'model/gltf-binary'}); } }),
    quit: () => rpc('quit'),
    // The game core this launch loaded; it only changes with a client restart.
    core: Object.freeze({ version: 1, getState: async () => {
      const state = await rpc('core-state');
      if (!state?.ok) throw new Error('Core state unavailable');
      return { build: state.build, interfaceVersion: state.interfaceVersion, updateFailed: state.updateFailed };
    } }),
    vsync, maxFps, backgroundMaxFps,
    pacingDump: () => window.__qrazyPacingDump(), // local debug text for the game console; nothing is sent anywhere
    fullscreen: Object.freeze({ getState: async () => (await rpc('fullscreen-state')).fullscreen, toggle: async () => (await rpc('fullscreen-toggle')).fullscreen, onChange: fn => subscribe(fullscreen, fn) })
  }) });
  // Local debug only (no telemetry): the last ~2 minutes of pacing samples, focus changes and kicks, for a game console command to print.
  const diagRing = [];
  function diagPush(message) { diagRing.push({ t: Math.round(performance.now()), ...message }); if (diagRing.length > 240) diagRing.shift(); }
  window.__qrazyPacingDump = () => diagRing.map(m => JSON.stringify(m)).join('\n');
  window.addEventListener('pagehide', release);
  // Element blur bubbles through capture listeners; it is not window focus loss.
  window.addEventListener('blur', event => { if(event.target===window)release(); });
  return function dispatch(json, buffer) {
    const message = JSON.parse(json);
    if (message.type === 'presentation-rate' || message.type === 'focus' || message.type === 'pacing-kick') diagPush(message);
    if (message.type === 'presentation-rate') {
      if (Number.isFinite(message.fps) && message.fps >= 0) { presentedFps = message.fps;
        updatePresentationLabel(); }
      return;
    }
    if (message.type === 'reply') {
      const fn = pending.get(message.id); pending.delete(message.id);
      if (buffer && message.value.ok) message.value.data.buffer = buffer;
      fn?.(message.value);
    }
    else if (message.type === 'state') {
      // release() already invalidated and notified synchronously. Its host
      // acknowledgement must not cancel a newer console/menu capture request.
      if(message.reason==='release')return;
      // Native release can precede Chromium's asynchronous DOM focus change.
      if (message.reason === 'focus') window.dispatchEvent(new Event('blur'));
      ++sequence; generation = 0;
      if (captured) { captured = false; emit(states, { captured: false }); }
    } else if (message.type === 'steam-failed') emit(steamFailed, message.reason);
    else if (message.type === 'focus') {
      window.dispatchEvent(new Event(message.focused ? 'focus' : 'blur'));
    } else if (message.type === 'fullscreen') emit(fullscreen, message.value);
    else if (message.type === 'background-max-fps') emit(backgroundMaxFpsListeners, message.backgroundMaxFps);
    else if (message.type === 'render-settings') { emit(vsyncListeners, message.vsync); emit(maxFpsListeners, message.maxFps); }
    else if (message.type === 'button') {
      // CEF's native click API covers only three buttons. The existing game accepts
      // document mouse events for side buttons; these events are deliberately synthetic.
      document.dispatchEvent(new MouseEvent(message.down ? 'mousedown' : 'mouseup', { button: message.button, buttons: message.buttons, bubbles: true }));
    } else if (message.type === 'inspect') {
      // Background read-only renderer evidence. No input events or game actions.
      const canvas = document.querySelector('canvas');
      const gl = canvas?.getContext('webgl2') || canvas?.getContext('webgl');
      const extension = gl?.getExtension('WEBGL_debug_renderer_info');
      console.info('PROTOTYPE WebGL renderer=' + (extension ? gl.getParameter(extension.UNMASKED_RENDERER_WEBGL) : gl ? gl.getParameter(gl.RENDERER) : 'unavailable'));
    }
    else if (message.type === 'move' && captured) {
      const valid = message.samples.filter(x => x.generation === generation && Number.isFinite(x.time) && Number.isFinite(x.dx) && Number.isFinite(x.dy));
      if (!valid.length) return;
      offset = Math.min(offset, performance.now() - Math.max(...valid.map(x => x.time)));
      const samples = valid.map(x => ({ movementX: x.dx, movementY: x.dy, timeStamp: (lastTime = Math.max(lastTime, x.time + offset)) }));
      emit(moves, samples);
    }
  };
})
