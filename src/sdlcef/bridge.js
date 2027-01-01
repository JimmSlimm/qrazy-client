(function(host, platform) {
  'use strict';
  // One bridge for both desktop hosts. `platform` is 'linux' or 'windows' (the host passes it); every real difference is an `if` on it or on `nativeWindow`.
  const linux = platform === 'linux';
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
      const key='qrazy-ambient-occlusion';
      if(!window.qrazyImageStrength || window.qrazyAmbientOcclusion) return;
      let value=0;
      try { const saved=localStorage.getItem(key); if(saved!==null && /^(100|[0-9]{1,2})$/.test(saved)) value=Number(saved); } catch {}
      function apply(){window.qrazyImageStrength(200 + value); window.dispatchEvent?.(new Event(key));}
      const control=Object.freeze({
        get:()=>value,
        set(n){
          if(!Number.isInteger(n)||n<0||n>100) throw new RangeError('r_ambientOcclusion requires an integer from 0 to 100');
          value=n; apply();
          try{localStorage.setItem(key,String(n));}catch{}
          return n;
        }
      });
      window.qrazyAmbientOcclusion=control;
      apply();
      window.dispatchEvent?.(new Event('qrazy-display-ready'));
    }
    if(document.readyState==='loading') document.addEventListener('DOMContentLoaded',setup,{once:true}); else setup();
  })();
  // Set by the host (render process) only for the opt-in windowed browser mode; Chromium then owns presentation and input.
  const nativeWindow = typeof __qrazyNativeWindow !== 'undefined' && __qrazyNativeWindow === true;
  // Read-only presentation: the game owns data, formatting and Tab eligibility.
  let informationSnapshot = null, informationHeld = false, informationBox, informationClock = 0;
  const infoText = (value, max = 120) => typeof value === 'string' ? value.slice(0, max) : '';
  // Native view: the same board data goes to the host, which draws it in the match (qrazyNativeInfo exists only in the native-client host build).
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
      if (window.__qtcOn !== true && (!document.hasFocus() || target?.isContentEditable || /^(INPUT|TEXTAREA|SELECT)$/.test(target?.tagName || ''))) return;   // the hidden native-view page keeps the Play button focused and no real focus: the host's Tab press is the player's
      informationHeld = true; renderInformation();
    },
    clear() { hideInformation(); informationSnapshot = null; }
  };
  // Temporary Tab diagnostics: a native view Tab press logs why no board opened (the game swallows these errors).
  let informationError = '';
  for (const name of ['report', 'setHeld']) {
    const call = information[name];
    information[name] = value => { try { call(value); } catch (error) { informationError = `${name}: ${error?.message}`; throw error; } };
  }
  window.__qrazyTabDiag = () => { const error = informationError; informationError = ''; return {held: informationHeld, error}; };
  window.addEventListener('keyup', event => { if (event.code === 'Tab') hideInformation(); }, true);
  window.addEventListener('blur', () => { if (window.__qtcOn !== true) hideInformation(); });
  window.addEventListener('pagehide', information.clear);
  document.addEventListener('focusin', () => { if (window.__qtcOn !== true) hideInformation(); });

  const pending = new Map(), moves = new Set(), states = new Set(), fullscreen = new Set();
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
    abortWrite: token => assetCall('abortWrite',[token]),
    // The stored pk3 files of maps players requested (req-<id>.pk3): the page decides which are out of date.
    listRequestedMaps: () => assetCall('listRequestedMaps',[]),
    removeRequestedMaps: names => assetCall('removeRequestedMaps',[names])
  };
  async function reportStatus(value) {
    if (!value || !['loading','ready','warning','error'].includes(value.phase) || !['server','map','assets','graphics','game'].includes(value.stage||'game') || !['none','reload'].includes(value.recovery||'none') || value.recovery==='reload'&&value.phase!=='error') throw new TypeError('Invalid game status');
    const checked={phase:value.phase,stage:value.stage||'game',recovery:value.recovery||'none'};
    for (const [field,limit] of [['message',500],['code',80],['details',2000]]) {
      const text=value[field] ?? '';if(typeof text!=='string'||text.length>limit||/[\u0000-\u0008\u000b\u000c\u000e-\u001f\u007f]/.test(text))throw new TypeError('Invalid status text');checked[field]=text.trim();
    }
    if (checked.phase!=='ready'&&!checked.message)throw new TypeError('Expected status message');
    await rpc('status',checked);if(checked.phase==='error')information.clear();gameStatus.emit(checked);
  }

  // What the page's own controls are told (client below). A listener that comes late gets what it missed.
  function feed(keep) {
    const listeners=new Set(),missed=[];
    return {emit(value){if(!listeners.size){missed.push(value);if(missed.length>keep)missed.shift();}emit(listeners,value);},on(fn){const off=subscribe(listeners,fn);for(const value of missed.splice(0))fn(value);return off;}};
  }
  const gameStatus=feed(1),gameUpdate=feed(8);

  // The game's desktop-updates v1 contract. The page decides whether and what to update; this carries it out.
  const updateListeners = new Set();
  const updateState=op=>rpc(op).then(reply=>reply.data);
  const checkUpdate=()=>updateState('update-check').then(state=>{if(state)emit(updateListeners,state);return state;});
  const updates=Object.freeze({
    version:1,
    getState:()=>updateState('update-state'),
    check:checkUpdate,
    download:checkUpdate,
    install:()=>rpc('update-install'),
    refreshGame:async()=>{release();const result=await rpc('refresh-game');if(!result.ok)throw new Error('Unable to refresh game');return true;},
    gameUpdate:(restart,required)=>gameUpdate.emit({restart:restart===true,required:required===true}),
    reportLoadedBuild:async()=>({outdated:false}),   // the page compares its own build
    onChange:fn=>subscribe(updateListeners,fn)
  });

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
  /* The "Open file" picker (Windows, file_list.h): the host sends names, the answer is a row number or a typed folder. */
  let fileList = null, fileListSerial = 0;
  const answerFileList = (action, index = -1, text = '') => rpc('file-list', { serial: fileListSerial, action, index, text }).catch(() => {});
  /* Keyboard as in the Windows picker. The page rebuilds the picker on every folder, so which pane has the focus lives here. */
  let onKey = null, pane = 'files', shown = null, goingBack = false, typed = '', typedAt = 0;
  const back = [];
  if (!linux) {
    // Registered before the page's scripts: the game never sees keys pressed while the picker is open.
    for (const type of ['keydown', 'keyup', 'keypress']) window.addEventListener(type, e => {
      if (!fileList) return;
      e.stopImmediatePropagation();
      const target = e.composedPath()[0], address = target?.dataset?.address !== undefined;
      if (type === 'keydown' && e.key === 'Escape') { e.preventDefault(); answerFileList('cancel'); }
      else if (type === 'keydown' && e.key === 'Enter' && address) { e.preventDefault(); pane = 'files'; answerFileList('go', -1, target.value.trim().replace(/^"(.*)"$/, '$1')); }
      else if (!address && e.key !== 'Tab') {   // the address bar keeps normal typing, copy and paste; Tab moves between the parts
        e.preventDefault();
        if (type === 'keydown') onKey?.(e, fileList.getRootNode().activeElement);
      }
    }, true);
    const bytes = n => n < 1024 ? n + ' B' : n < 1048576 ? Math.round(n / 1024) + ' KB' : (n / 1048576).toFixed(1) + ' MB';
    Object.defineProperty(window, 'qrazyFileList', { value: data => {
      fileList?.getRootNode().host.remove(); fileList = null; onKey = null;
      if (!data) { pane = 'files'; shown = null; goingBack = false; back.length = 0; typed = ''; return; }
      if (!data.loading && data.folder !== shown) {
        if (shown !== null && !goingBack) back.push(shown);
        shown = data.folder; goingBack = false;
      }
      fileListSerial = data.serial;
      const make = (tag, parent, css, text) => { const node = document.createElement(tag); node.style.cssText = css; if (text !== undefined) node.textContent = text; parent.appendChild(node); return node; };
      const button = (parent, css, text, click) => { const node = make('button', parent, 'font:inherit;color:#e8eaf0;background:#2b2f38;border:1px solid #454b57;border-radius:4px;padding:6px 14px;cursor:pointer;' + css, text); node.type = 'button'; node.onclick = click; return node; };
      const flat = 'background:none;border:0;border-radius:4px;text-align:left;flex:none;padding:5px 10px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;';
      const heading = 'color:#8b93a3;font-size:12px;text-transform:uppercase;padding:8px 10px 2px;flex:none';
      // A modal dialog: above any dialog the game has open (a plain element would sit behind it, unclickable).
      // In a shadow root: the game's styles for buttons, inputs and dialogs must not reach the picker (they pulled the tree rows apart).
      const root = make('div', document.documentElement, 'all:initial').attachShadow({ mode: 'open' });
      fileList = make('dialog', root, 'position:fixed;inset:0;margin:0;padding:0;border:0;width:100vw;height:100vh;max-width:none;max-height:none;background:rgba(0,0,0,.7);display:flex;align-items:center;justify-content:center;font:14px system-ui,sans-serif;color:#e8eaf0;color-scheme:dark');
      fileList.oncancel = e => e.preventDefault();
      for (const type of ['pointerdown', 'mousedown', 'mouseup', 'click', 'dblclick', 'wheel']) fileList.addEventListener(type, e => e.stopPropagation());
      const box = make('div', fileList, 'width:96vw;height:94vh;display:flex;flex-direction:column;background:#1b1e24;border:1px solid #454b57;border-radius:8px;box-shadow:0 16px 60px #000a;overflow:hidden');
      make('div', box, 'padding:10px 14px;font-weight:600;border-bottom:1px solid #333844', 'Open');
      const top = make('div', box, 'display:flex;gap:8px;padding:10px 14px;border-bottom:1px solid #333844');
      button(top, '', '↑', () => answerFileList('up')).title = 'Up one folder';
      const address = make('input', top, 'flex:1;min-width:0;font:inherit;color:#e8eaf0;background:#111318;border:1px solid #454b57;border-radius:4px;padding:6px 10px');
      address.dataset.address = ''; address.value = data.folder; address.placeholder = 'This PC'; address.spellcheck = false;
      const body = make('div', box, 'flex:1;display:flex;min-height:0');
      const side = make('div', body, 'width:300px;flex:none;overflow:hidden;display:flex;flex-direction:column;padding:4px 6px;border-right:1px solid #333844;background:#171a20');
      const main = make('div', body, 'flex:1;min-width:0;display:flex;flex-direction:column');
      const columns = 'display:grid;grid-template-columns:minmax(0,1fr) 140px 80px;gap:10px;';
      const head = make('div', main, columns + 'padding:6px 16px;color:#8b93a3;font-size:12px;border-bottom:1px solid #333844');
      for (const label of ['Name', 'Date modified', 'Size']) make('span', head, '', label);
      const files = make('div', main, 'flex:1;overflow:auto;display:flex;flex-direction:column;padding:4px 6px');
      make('div', side, heading, 'Places');
      data.places.forEach((name, i) => button(side, flat, name, () => answerFileList('place', i)));
      const tree = make('div', side, 'display:flex;flex-direction:column;border-top:1px solid #333844;margin-top:8px;padding-top:4px;flex:1;min-height:0;overflow:auto');
      let here = null;
      data.tree.forEach((node, i) => {
        const line = button(tree, flat + 'padding-left:' + (6 + node.depth * 14) + 'px' + (node.current ? ';background:#2f4a7a' : ''), (node.open ? '▾ ' : '▸ ') + node.name, () => answerFileList('tree', i));
        line.title = node.name; if (node.current) here = line;
        // Connector lines: straight down past a level that has more folders below, ├ or └ into this one.
        line.style.position = 'relative';
        const more = depth => { for (const next of data.tree.slice(i + 1)) { if (next.depth < depth) return false; if (next.depth === depth) return true; } return false; };
        for (let depth = 1; depth <= node.depth; depth++) {
          const own = depth === node.depth, goesOn = more(depth), x = 'position:absolute;pointer-events:none;left:' + (depth * 14 - 3) + 'px;';
          if (own || goesOn) make('span', line, x + 'top:0;border-left:1px solid #596173;height:' + (goesOn ? '100%' : '50%'));
          if (own) make('span', line, x + 'top:50%;width:8px;border-top:1px solid #596173');
        }
      });
      const foot = make('div', box, 'display:flex;align-items:center;gap:8px;padding:10px 14px;border-top:1px solid #333844');
      make('span', foot, 'flex:1;color:#8b93a3', 'Files of type: ' + data.types.split(';').map(t => '*.' + t).join(', ') + (data.total > data.rows.length ? ' — showing the ' + data.rows.length + ' newest of ' + data.total + ' (type a full path for an older one)' : ''));
      let selected = -1, chosen = null;
      const open = button(foot, 'background:#2f6fdb;border-color:#2f6fdb;opacity:.5', 'Open', () => { if (selected >= 0) answerFileList('row', selected); });
      button(foot, '', 'Cancel', () => answerFileList('cancel'));
      data.rows.forEach((row, i) => {
        const line = button(files, flat + columns, undefined, () => { if (chosen) chosen.style.background = 'none'; chosen = line; selected = i; line.style.background = '#2f4a7a'; open.style.opacity = '1'; });
        line.ondblclick = () => answerFileList('row', i);
        line.title = row.name;
        for (const text of [row.name, row.date, bytes(row.size)]) make('span', line, 'overflow:hidden;text-overflow:ellipsis', text);
      });
      if (!files.childElementCount) make('div', files, 'color:#8b93a3;padding:10px', data.loading ? 'Loading…' : data.failed ? 'This folder could not be opened.' : data.folder ? 'No matching files in this folder.' : 'Choose a folder on the left.');
      fileList.showModal();
      const sideRows = [...side.querySelectorAll('button')], fileRows = [...files.querySelectorAll('button')];
      // One Tab stop per list, as in Windows: the arrows move inside it.
      const stop = (list, row) => list.forEach(r => { r.tabIndex = r === row ? 0 : -1; });
      stop(sideRows, here ?? sideRows[0]); stop(fileRows, fileRows[0]);
      files.tabIndex = -1; files.style.outline = 'none';
      for (const row of fileRows) row.onfocus = () => row.onclick();
      const choose = (list, row) => { if (!row) return; stop(list, row); row.focus(); row.scrollIntoView({ block: 'nearest' }); };
      fileList.addEventListener('focusin', e => {
        const el = e.composedPath()[0];
        pane = el === address ? 'address' : sideRows.includes(el) ? 'side' : el === files || fileRows.includes(el) ? 'files' : pane;
      });
      onKey = (e, el) => {
        const key = e.key, inSide = sideRows.includes(el), list = inSide ? sideRows : fileRows, at = list.indexOf(el);
        if (e.altKey && key === 'ArrowLeft') { if (back.length) { goingBack = true; answerFileList('go', -1, back.pop()); } return; }
        if ((e.altKey && key === 'ArrowUp') || key === 'Backspace') return answerFileList('up');
        if (key === 'F4' || (e.ctrlKey && key.toLowerCase() === 'l') || (e.altKey && key.toLowerCase() === 'd')) { address.focus(); address.select(); return; }
        if (key === 'F5') return answerFileList('go', -1, data.folder);
        if (e.altKey || e.ctrlKey || e.metaKey) return;
        if (key === 'Enter' || (key === ' ' && !typed)) {
          if (fileRows.includes(el)) { if (key === 'Enter') answerFileList('row', at); }
          else if (el && el !== files) el.click();
          return;
        }
        const page = list[0] ? Math.max(1, Math.floor(list[0].parentElement.clientHeight / list[0].offsetHeight) - 1) : 1;
        const to = { ArrowDown: at + 1, ArrowUp: at - 1, PageDown: at + page, PageUp: at - page, Home: 0, End: list.length - 1 }[key];
        if (to !== undefined) return choose(list, list[at < 0 && key !== 'End' ? 0 : Math.max(0, Math.min(list.length - 1, to))]);
        const node = inSide ? data.tree[at - data.places.length] : null;
        if (key === 'ArrowRight' && node) return node.open ? choose(sideRows, sideRows[at + 1]) : el.click();
        if (key === 'ArrowLeft' && node) {
          for (let i = at - data.places.length - 1; i >= 0; i--) if (data.tree[i].depth < node.depth) return choose(sideRows, sideRows[i + data.places.length]);
          return;
        }
        if (key.length !== 1) return;
        if (e.timeStamp - typedAt > 800) typed = '';
        typed += key.toLowerCase(); typedAt = e.timeStamp;
        const names = inSide ? [...data.places, ...data.tree.map(n => n.name)] : data.rows.map(r => r.name);
        // A single letter jumps to the next match, a longer word stays on the current one while it still matches.
        const start = Math.max(0, at) + (at >= 0 && typed.length === 1 ? 1 : 0);
        for (let i = 0; i < names.length; i++) {
          const found = (start + i) % names.length;
          if (names[found].toLowerCase().startsWith(typed)) return choose(list, list[found]);
        }
      };
      if (pane === 'side') (here ?? sideRows[0]).focus({ preventScroll: true });
      else if (pane === 'address') address.focus();
      else files.focus();
      // Scroll only as far as needed to show the current folder's subfolders, and never past the folder itself.
      if (here) {
        const lines = [...tree.children], at = lines.indexOf(here), top = tree.getBoundingClientRect().top;
        let last = at;
        while (data.tree[last + 1]?.depth > data.tree[at].depth) last++;
        tree.scrollTop = Math.max(0, Math.min(here.getBoundingClientRect().top - top, lines[last].getBoundingClientRect().bottom - top - tree.clientHeight));
      }
    } });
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
  const vsyncListeners=new Set(),maxFpsListeners=new Set(),backgroundMaxFpsListeners=new Set(),presentationListeners=new Set();
  let presentationState={fps:null,intervalMs:0,presents:0,source:'sdl-present'};
  function updatePresentationLabel(){
    const label=document.getElementById('fps');if(!label||presentationState.fps===null)return;
    const current=linux?label.textContent.replace(/ \(cap [^)]*\)/,''):label.textContent;
    const suffix=current.includes(' · ')?current.slice(current.indexOf(' · ')):'';
    const text=`${Math.round(presentationState.fps)} FPS${suffix}`;
    if(label.textContent!==text)label.textContent=text;
    label.title='Successful SDL presents per second; not a physical scanout measurement';
  }
  window.addEventListener('DOMContentLoaded',()=>{
    const label=document.getElementById('fps');if(!label)return;
    const observer=new MutationObserver(updatePresentationLabel);
    observer.observe(label,{childList:true,characterData:true,subtree:true});
    window.addEventListener('pagehide',()=>observer.disconnect(),{once:true});updatePresentationLabel();
  },{once:true});
  const setting=(op,payload)=>rpc(op,payload).then(reply=>reply.data??reply);   // Linux answers {ok,data}, Windows the value itself
  const vsync={getState:()=>setting('vsync-get'),setEnabled(enabled){if(typeof enabled!=='boolean')return Promise.reject(new TypeError('VSync must be a boolean'));return setting('vsync-set',{enabled});},onChange:fn=>subscribe(vsyncListeners,fn)};
  const backgroundMaxFps = Object.freeze({
    getState: async () => setting('background-max-fps-get'),
    setValue: async value => {
      if (!Number.isSafeInteger(value) || value < 0 || value > 10000)
        throw new TypeError('com_maxfps_background must be a whole number from 0 to 10000');
      return setting('background-max-fps-set', { value });
    },
    onChange: fn => subscribe(backgroundMaxFpsListeners, fn)
  });
  const maxFps={getState:()=>setting('max-fps-get'),setValue(value){if(!Number.isSafeInteger(value)||value<30||value>10000)return Promise.reject(new TypeError('com_maxfps must be a whole number from 30 to 10000'));return setting('max-fps-set',{value});},onChange:fn=>subscribe(maxFpsListeners,fn)};
  if(nativeWindow){ // Native mode: Chromium has no frame cap, so enforce com_maxfps by batching requestAnimationFrame callbacks (applies to the game's own rAF loop)
    const nativeRaf=window.requestAnimationFrame.bind(window);let cap=0,vsyncOn=false,lastRun=-Infinity,nextId=1,pumping=false;const queue=new Map();
    /* with a cap the game runs from MessageChannel hops, not rAF ticks: idle rAF ticks arrived at only ~110/s, so skipping them halved the rate, and nested setTimeout wakes 2-5 ms late on Windows (2026-10-04 timerMC lab: cap 250 gave 204 draws/s with timers, 250 with MessageChannel) */
    const mc=new MessageChannel();let mcPump=null;mc.port1.onmessage=()=>{const f=mcPump;mcPump=null;f?.();};
    /* GPU backpressure, VSync off only: the hop-driven loop bypasses Chromium's frame pacing, so a GPU-bound spot would build a long queue (measured: 22 frames/s shown, 177 ms to display, at cap 480). Keep at most FENCE_DEPTH frames of GPU work in flight; the timeout lets the game run on if a fence never signals (context lost, hidden window). */
    const FENCE_DEPTH=2,FENCE_TIMEOUT_MS=250;let gl=null,fences=[],fenceSince=0;
    /*BEGIN pickRenderContext*/ /* The fences must sit on the context that draws. The game creates a throwaway probe canvas first (never attached to the page), so latching the first webgl2 context fenced the wrong stream: fence latency then follows GPU scheduling of an idle context, not the frames, and depth 2 turns that into a fps ceiling that nothing clears until the contexts change (alt-tab). Pick the newest live context whose canvas is on the page. */
    const pickRenderContext=list=>{for(let i=list.length-1;i>=0;i--){const c=list[i];try{if(c&&c.canvas&&c.canvas.isConnected&&!c.isContextLost())return c;}catch(e){}}return null;};/*END pickRenderContext*/
    const glList=[];let glChecked=0;
    const origGetContext=HTMLCanvasElement.prototype.getContext;HTMLCanvasElement.prototype.getContext=function(type,...rest){const c=origGetContext.call(this,type,...rest);if(c&&type==='webgl2'&&!glList.includes(c)){glList.push(c);if(glList.length>8)glList.shift();}return c;};
    const stats={pumps:0,busy:0,fenceDrops:0,relatch:0};
    const refreshGl=t=>{if(gl&&t-glChecked<250)return;glChecked=t;const next=pickRenderContext(glList);if(next!==gl){if(gl)stats.relatch++;gl=next;fences=[];fenceSince=0;}};
    /* local debug only (no telemetry): limiter state at map-load stages and focus changes, readable from DevTools as window.__qrazyLimiter() */
    const limiterRing=[];setInterval(()=>{try{limiterRing.push({t:Math.round(performance.now()),...window.__qrazyLimiter()});if(limiterRing.length>120)limiterRing.shift();}catch(e){}},1000);window.__qrazyPacingDump=()=>limiterRing.map(m=>JSON.stringify(m)).join('\n');
    window.__qrazyLimiter=()=>({cap,vsyncOn,effCap:effCap(),fences:fences.length,glLatched:!!gl,glCandidates:glList.length,dispReady,dispI,...stats});
    const logLimiter=why=>{try{console.debug('[qrazy-limiter]',why,JSON.stringify(window.__qrazyLimiter()));}catch(e){}};
    window.addEventListener('focus',()=>{refreshGl(Infinity);logLimiter('focus');});window.addEventListener('blur',()=>logLimiter('blur'));document.addEventListener('visibilitychange',()=>{refreshGl(Infinity);logLimiter('visibility-'+document.visibilityState);});
    const gpuBusy=()=>{refreshGl(performance.now());stats.pumps++;if(!gl||vsyncOn)return false;try{if(gl.isContextLost())return false;const t=performance.now();while(fences.length&&gl.getSyncParameter(fences[0],gl.SYNC_STATUS)===gl.SIGNALED){gl.deleteSync(fences.shift());fenceSince=0;}if(fences.length<FENCE_DEPTH)return false;if(!fenceSince)fenceSince=t;if(t-fenceSince>FENCE_TIMEOUT_MS){for(const f of fences)gl.deleteSync(f);fences=[];fenceSince=0;stats.fenceDrops++;return false;}stats.busy++;return true;}catch(e){gl=null;fences=[];return false;}};
    const fenceFrame=()=>{if(!gl||vsyncOn)return;try{if(gl.isContextLost())return;fences.push(gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE,0));gl.flush();}catch(e){gl=null;fences=[];}};
    /* Display-time grid (VSync off): the game gets the predicted display time as its frame timestamp, so the frame that is shown carries the world at an evenly spaced time whatever moment it was drawn. Raw rAF tick times jitter by about a millisecond while the display cadence does not, so the ticks steer a slow phase-locked grid (5% correction per tick) that resyncs after a stall. */
    let dispGrid=0,dispT=0,dispReady=false,lastTs=0,dispI=0,tickPrev=0;
    const probe=()=>{const t=performance.now();if(tickPrev>0){const iv=t-tickPrev;if(iv>1&&iv<40){dispI=dispI?dispI*0.95+iv*0.05:iv;dispReady=true;}}if(dispI){if(!dispGrid||Math.abs(t-dispGrid)>2*dispI)dispGrid=t+dispI;else{dispGrid+=dispI;dispGrid+=0.05*(t+dispI-dispGrid);}dispT=dispGrid;}tickPrev=t;nativeRaf(probe);};nativeRaf(probe);
    /* VSync on: Chromium keeps the refresh interval it picked at startup, so after the window moves to a slower monitor rAF still ticks at the old rate. Ask the host for the current monitor's rate and, when rAF runs clearly faster, pace the game at that rate instead. */
    let displayHz=0;const pollHz=()=>rpc('refresh-hz-get').then(s=>{displayHz=s.hz>0?s.hz:0;}).catch(()=>{});pollHz();setInterval(pollHz,1000);
    const effCap=()=>vsyncOn?(displayHz>0&&dispReady&&dispI>0&&1000/dispI>displayHz*1.15?displayHz:0):cap;
    const sched=()=>{pumping=true;if(!(effCap()>0)){nativeRaf(pump);return;} /* VSync on: Chromium's own display-paced rAF drives the game and com_maxfps is not applied */mcPump=pump;mc.port2.postMessage(0);};
    const pump=rafTs=>{pumping=false;if(!queue.size)return;const now=performance.now(),ec=effCap();
      if(ec>0&&now-lastRun<1000/ec-0.5){sched();return;}
      if(ec>0&&gpuBusy()){sched();return;}
      lastRun=ec>0&&now-lastRun<2000/ec?lastRun+1000/ec:now;
      let ts=now;if(!vsyncOn&&dispReady)ts=dispT;else if(vsyncOn&&Number.isFinite(rafTs))ts=rafTs; /* VSync on: hand the game Chromium's own frame timestamp (vsync-aligned), as an unwrapped requestAnimationFrame would; performance.now() at call time jitters */if(ts<lastTs)ts=lastTs;lastTs=ts; /* never step backwards, also when VSync is switched on at runtime */
      const batch=[...queue];queue.clear();for(const[,cb]of batch){try{cb(ts);}catch(e){setTimeout(()=>{throw e;});}}fenceFrame();};
    window.requestAnimationFrame=cb=>{const id=nextId++;queue.set(id,cb);if(!pumping)sched();return id;};
    window.cancelAnimationFrame=id=>{queue.delete(id);};
    rpc('max-fps-get').then(s=>{cap=s.value;}).catch(()=>{});rpc('vsync-get').then(s=>{vsyncOn=s.enabled===true;}).catch(()=>{});
    maxFpsListeners.add?.(s=>{cap=s.value;});vsyncListeners.add?.(s=>{vsyncOn=s.enabled===true;});
  }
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
      // The game appends this message to its on-screen capture error (Windows).
      if (!result.ok) { release(); if (linux) return false; throw new Error('host refused capture: ' + (result.reason || 'unknown')); }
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
  /* The client's part of the page's menu: what it has, what happened, and the actions it carries out. The page draws the controls (its index.html, style.css and client-ui.js).
     Never remove a feature name or an action: released pages use them. */
  const failed=reply=>{if(!reply.ok)throw new Error(reply.error||'The client refused this action.');return reply;};
  const client=Object.freeze({
    version:1,
    platform,
    features:Object.freeze(linux?['background-max-fps','open-folder','app-menu']:['background-max-fps','vsync','max-fps']),
    onCapture:fn=>subscribe(states,value=>fn(value.captured)),
    onStatus:gameStatus.on,
    onGameUpdate:gameUpdate.on,
    updateNotice:()=>updateState('update-notice'),
    updateState:()=>updateState('update-state'),
    checkUpdate,
    installUpdate:()=>updateState('update-install'),
    restartGame:()=>rpc('restart-game').then(failed),
    reload:()=>rpc('retry'),
    changelog:()=>updateState('changelog'),
    openFolder:()=>rpc('open-folder').then(failed),
    getAppMenu:()=>updateState('menu-entry-get'),
    setAppMenu:enabled=>rpc('menu-entry-set',{enabled}).then(failed),
    diagnostics:async()=>({client:(await rpc('diagnostics')).data,map:informationSnapshot&&{map:informationSnapshot.map,mode:informationSnapshot.mode,physics:informationSnapshot.physics}}),
    copyText:text=>rpc('clipboard-write',{text}),
    quit:()=>rpc('quit')
  });
  Object.defineProperty(window, 'qrazyDesktop', { configurable: false, writable: false, value: Object.freeze({
    version: 1, prototype: true,
    steamLogin: true,
    openSteam,
    cancelSteam: () => rpc('steam-cancel').then(() => undefined),
    onSteamFailed: fn => subscribe(steamFailed, fn),
    windowMode: nativeWindow ? 'native' : 'offscreen',
    ...(nativeWindow ? {} : { rawMouseCapability: Object.freeze({ supported: null, backend: 'sdl3-wayland', reason: 'Compositor capture and hardware behaviour require manual verification; capture() reports the SDL request result.' }),
    rawMouse }),
    client,
    updates,
    information: Object.freeze(information),
    assets: Object.freeze(assets),
    status: Object.freeze({ version: 1, report: reportStatus }),
    vsync: Object.freeze(vsync),
    maxFps: Object.freeze(maxFps),
    backgroundMaxFps,
    pacingDump: () => (window.__qrazyPacingDump?window.__qrazyPacingDump():'not available'), // local debug text for the game console; nothing is sent anywhere
    ...(linux ? {} : { presentation: Object.freeze({version:1,getState:async()=>({...presentationState}),onChange:fn=>subscribe(presentationListeners,fn)}) }),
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
    fullscreen: Object.freeze({ getState: async () => (await rpc('fullscreen-state')).fullscreen, toggle: async () => (await rpc('fullscreen-toggle')).fullscreen, onChange: fn => subscribe(fullscreen, fn) })
  }) });
  window.addEventListener('pagehide', release);
  // Local debug only (no telemetry), Linux: the last ~2 minutes of pacing samples, focus changes and kicks, for a game console command to print.
  const diagRing = [];
  function diagPush(message) { diagRing.push({ t: Math.round(performance.now()), ...message }); if (diagRing.length > 240) diagRing.shift(); }
  if (linux) window.__qrazyPacingDump = () => diagRing.map(m => JSON.stringify(m)).join('\n');
  /* Native mode: tell the host when the page holds pointer lock so it can route Escape through the page (see OnPreKeyEvent). */
  if (nativeWindow) {
    const reportLock = () => { rpc('pointer-lock-state', { locked: !!document.pointerLockElement }).catch(() => {}); };
    /* Chromium refuses requestPointerLock without transient user activation (after alt-tab, long idle, programmatic re-lock). Have the host send a trusted unbound key first, for every request path. */
    const nativeRequest = Element.prototype.requestPointerLock;    Element.prototype.requestPointerLock = function (...args) {
      /* Never lock while the window is in the background (e.g. spectating, the game enters free-spectate on a map change): Chromium would take focus to honor it. */
      if (!document.hasFocus()) { document.dispatchEvent(new Event('pointerlockerror')); return Promise.reject(new DOMException('Window is not focused', 'InvalidStateError')); }
      if (navigator.userActivation && navigator.userActivation.isActive) return nativeRequest.apply(this, args);
      const element = this;
      return rpc('pointer-lock-activate').catch(() => {}).then(() => nativeRequest.apply(element, args));
    };
    document.addEventListener('pointerlockchange', reportLock); window.addEventListener('pagehide', () => { rpc('pointer-lock-state', { locked: false }).catch(() => {}); });
    /* APPROVED, DO NOT CHANGE: fixed a player's mouse problems. Any edit must be explicitly requested by the user (local/check-raw-mouse-guard.cjs). Frame-independent mouse delivery. Chromium dispatches pointermove once per begin-frame (at most), so with VSync off the game's 8 ms ticks alias against those batches: one tick finds the whole turn, the next finds none, although every sample carries its true timestamp. pointerrawupdate is dispatched as input arrives, not per frame; each one is forwarded as a synthetic pointermove with the same movement and hardware timestamp (the game already queues samples by timeStamp and interpolates aim per tick). The real pointermove is dropped only while raw updates are flowing, so nothing is counted twice and nothing is lost if pointerrawupdate is unavailable. */
    if ('onpointerrawupdate' in window) {
      let lastRaw = -Infinity;
      const sampleOf = e => ({ movementX: e.movementX, movementY: e.movementY, timeStamp: e.timeStamp });
      document.addEventListener('pointerrawupdate', e => {
        if (!e.isTrusted || !document.pointerLockElement) return;
        lastRaw = performance.now();
        const list = typeof e.getCoalescedEvents === 'function' ? e.getCoalescedEvents() : [];
        const samples = (list.length ? list : [e]).map(sampleOf);
        const synthetic = new Event('pointermove');
        Object.defineProperty(synthetic, 'getCoalescedEvents', { value: () => samples });
        document.dispatchEvent(synthetic);
      }, true);
      window.addEventListener('pointermove', e => {
        if (e.isTrusted && performance.now() - lastRaw < 100) e.stopImmediatePropagation();
      }, true);
    }
  }
  // Element blur bubbles through capture listeners; it is not window focus loss.
  window.addEventListener('blur', event => { if(event.target===window)release(); });
  return function dispatch(json, buffer) {
    const message = JSON.parse(json);
    if (linux && (message.type === 'presentation-rate' || message.type === 'focus' || message.type === 'pacing-kick')) diagPush(message);
    if (linux && message.type === 'presentation-rate') {
      if (Number.isFinite(message.fps) && message.fps >= 0) { presentationState = {...presentationState, fps: message.fps}; updatePresentationLabel(); }
      return;
    }
    if(message.type==='presentation-rate'){
      if(Number.isFinite(message.fps)&&message.fps>=0&&Number.isFinite(message.intervalMs)&&message.intervalMs>0&&Number.isInteger(message.presents)&&message.presents>=0){
        presentationState={fps:message.fps,intervalMs:message.intervalMs,presents:message.presents,source:'sdl-present'};
        updatePresentationLabel();emit(presentationListeners,{...presentationState});
      }
      return;
    }
    if (message.type === 'background-max-fps') { emit(backgroundMaxFpsListeners, message.backgroundMaxFps); return; }
    if(message.type==='render-settings'){emit(vsyncListeners,message.vsync);emit(maxFpsListeners,message.maxFps);return;}
    if (message.type === 'reply') {
      if (buffer && message.value.ok) message.value.data.buffer = buffer;
      const fn = pending.get(message.id); pending.delete(message.id); fn?.(message.value); }
    else if (message.type === 'state') {
      // release() already invalidated and notified synchronously. Its host
      // acknowledgement must not cancel a newer console/menu capture request.
      if(message.reason==='release')return;
      // Native release can precede Chromium's asynchronous DOM focus change.
      if (message.reason === 'focus') window.dispatchEvent(new Event('blur'));
      ++sequence; generation = 0;
      if (captured) { captured = false; emit(states, { captured: false }); }
    } else if (message.type === 'focus') {
      window.dispatchEvent(new Event(message.focused ? 'focus' : 'blur'));
    } else if (message.type === 'escape') { if (document.pointerLockElement) document.exitPointerLock(); }
    else if (message.type === 'fullscreen') emit(fullscreen, message.value);
    else if (message.type === 'steam-failed') emit(steamFailed, message.reason);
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
