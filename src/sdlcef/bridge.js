(function(host, platform) {
  'use strict';
  /* The client's whole page side. It runs before any page script and gives the website window.qrazyHost: what this client can do (ops),
     a call with an answer, and the client's messages. Everything built on it (window.qrazyDesktop, every screen) is the website's own
     desktop-host.js, so it changes without a client release. Safety checks belong in the C++ host, never here: the page can call any op directly.
     Released websites use this object: add to it, never change or remove a part. */
  const nativeWindow = typeof __qrazyNativeWindow !== 'undefined' && __qrazyNativeWindow === true;   // set by the host only for the windowed browser mode
  const KEPT = 64;   // messages held for a website that does not listen yet; the oldest go first
  const pending = new Map(), listeners = new Set(), kept = [];
  let next = 0, keyHandler = null;
  function rpc(op, payload = null, timeoutMs = 30000) {
    const id = ++next;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => { pending.delete(id); reject(new Error('Native host reply timed out')); }, timeoutMs);
      pending.set(id, value => { clearTimeout(timer); if (value?.ok === false && value.error) reject(Object.assign(new Error(value.error), value.code ? { code: value.code } : null)); else resolve(value); });
      try { host(op, id, JSON.stringify(payload)); } catch (e) { clearTimeout(timer); pending.delete(id); reject(e); }
    });
  }
  function tell(fn, message) { try { fn(message); } catch (e) { console.error('Native bridge callback', e); } }
  function onMessage(fn) {
    if (typeof fn !== 'function') throw new TypeError('Expected callback');
    listeners.add(fn);
    for (const message of kept.splice(0)) tell(fn, message);
    return () => listeners.delete(fn);
  }
  // While a handler is set it gets every key and the page's own listeners get none (an open file picker). Registered first, so nothing is ahead of it.
  function captureKeys(fn) {
    if (fn !== null && typeof fn !== 'function') throw new TypeError('Expected callback or null');
    keyHandler = fn;
  }
  for (const type of ['keydown', 'keyup', 'keypress']) window.addEventListener(type, e => {
    if (!keyHandler) return;
    e.stopImmediatePropagation();
    keyHandler(e);
  }, true);
  Object.defineProperty(window, 'qrazyHost', { configurable: false, writable: false, value: Object.freeze({
    version: 1,
    platform,
    nativeWindow,
    ops: Object.freeze([...host.ops]),
    call: rpc,                                                            // (op, payload, timeoutMs) -> Promise of the host's answer
    send: (op, payload = null) => { host(op, 0, JSON.stringify(payload)); },   // for an op without an answer
    onMessage,                                                            // returns the unsubscribe function
    captureKeys
  }) });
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
  return function dispatch(json, buffer) {
    const message = JSON.parse(json);
    if (message.type === 'reply') {
      if (buffer && message.value.ok) message.value.data.buffer = buffer;
      const fn = pending.get(message.id); pending.delete(message.id); fn?.(message.value);
      return;
    }
    if (listeners.size) for (const fn of listeners) tell(fn, message);
    else { kept.push(message); if (kept.length > KEPT) kept.shift(); }
    // Window focus, Escape and side buttons reach the page as ordinary events, whether or not it listens above.
    if (message.type === 'focus') {
      window.dispatchEvent(new Event(message.focused ? 'focus' : 'blur'));
    } else if (message.type === 'escape') { if (document.pointerLockElement) document.exitPointerLock(); }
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
  };
})
