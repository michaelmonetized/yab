#pragma once

namespace qi {

// Isolated page helper injected inside an anonymous closure on http(s) main frames.
// Receives a single private callback `send(op, jsonPayload)` bound to CefProcessMessage
// and NEVER exposes anything on `window`.
// Provides:
//   1. Shift+Click Link Peek (Yab/Arc)
//   2. Shift+Hover Link Preview Card (Yab LinkCard, Shadow DOM isolated)
//   3. Element Hider / Zap (Ctrl+Shift+H) + persistent per-site selector hiding
//   4. Reading Mode overlay (Ctrl+Alt+R, Shadow DOM isolated)
//   5. On-demand visible page text extraction for the AI Agent panel
inline const char* kPageHelperBootstrap = R"JS(
(function(send) {
  if (globalThis.__qiHelperInstalled) return;
  Object.defineProperty(globalThis, '__qiHelperInstalled', { value: true, enumerable: false });

  let cfg = {
    peekEnabled: true,
    linkPreviewCards: true,
    theme: {
      bg: '#1e1e2e', bgDark: '#161622', fg: '#cdd6f4', muted: '#6c7086',
      accent: '#89b4fa', selection: '#45475a', font: 'sans-serif', dark: true
    }
  };

  // ---- Hidden Elements (Boosts / Zap) ---------------------------------------
  let hiddenStyleEl = null;
  function applyHiddenSelectors(selectors) {
    if (!selectors || !selectors.length) {
      if (hiddenStyleEl) { hiddenStyleEl.remove(); hiddenStyleEl = null; }
      return;
    }
    const css = selectors.map(s => `${s} { display: none !important; visibility: hidden !important; }`).join('\n');
    if (!hiddenStyleEl) {
      hiddenStyleEl = document.createElement('style');
      hiddenStyleEl.setAttribute('data-qi-hidden', '1');
      (document.head || document.documentElement).appendChild(hiddenStyleEl);
    }
    hiddenStyleEl.textContent = css;
  }

  function bestSelector(el) {
    if (!el || el.nodeType !== 1) return '';
    if (el.id && /^[A-Za-z_][A-Za-z0-9_-]*$/.test(el.id)) return '#' + CSS.escape(el.id);
    const parts = [];
    let cur = el;
    for (let depth = 0; cur && cur.nodeType === 1 && depth < 5; depth++) {
      let part = cur.tagName.toLowerCase();
      if (cur.id && /^[A-Za-z_][A-Za-z0-9_-]*$/.test(cur.id)) {
        parts.unshift('#' + CSS.escape(cur.id));
        break;
      }
      const cls = Array.from(cur.classList || []).filter(c => c.length < 36 && !/[0-9]{4,}/.test(c)).slice(0, 2);
      if (cls.length) part += '.' + cls.map(c => CSS.escape(c)).join('.');
      else if (cur.parentElement) {
        const sibs = Array.from(cur.parentElement.children).filter(x => x.tagName === cur.tagName);
        if (sibs.length > 1) part += ':nth-of-type(' + (sibs.indexOf(cur) + 1) + ')';
      }
      parts.unshift(part);
      cur = cur.parentElement;
    }
    return parts.join(' > ');
  }

  let zapActive = false;
  let zapOverlay = null;
  let zapTarget = null;
  function stopZap() {
    zapActive = false;
    zapTarget = null;
    if (zapOverlay) { zapOverlay.remove(); zapOverlay = null; }
    document.removeEventListener('mousemove', onZapMove, true);
    document.removeEventListener('click', onZapClick, true);
    document.removeEventListener('keydown', onZapKey, true);
  }
  function onZapMove(e) {
    const el = document.elementFromPoint(e.clientX, e.clientY);
    if (!el || el === document.body || el === document.documentElement || (zapOverlay && zapOverlay.contains(el))) return;
    zapTarget = el;
    const r = el.getBoundingClientRect();
    if (zapOverlay) {
      zapOverlay.style.left = r.left + 'px';
      zapOverlay.style.top = r.top + 'px';
      zapOverlay.style.width = r.width + 'px';
      zapOverlay.style.height = r.height + 'px';
    }
  }
  function onZapClick(e) {
    if (!zapActive) return;
    e.preventDefault();
    e.stopPropagation();
    if (zapTarget) {
      const sel = bestSelector(zapTarget);
      if (sel) {
        zapTarget.style.setProperty('display', 'none', 'important');
        send('page.hideElement', JSON.stringify({ host: location.hostname, selector: sel }));
      }
    }
    stopZap();
  }
  function onZapKey(e) {
    if (e.key === 'Escape') { e.preventDefault(); stopZap(); }
  }
  function startZap() {
    if (zapActive) { stopZap(); return; }
    zapActive = true;
    zapOverlay = document.createElement('div');
    zapOverlay.style.cssText =
      'position:fixed;z-index:2147483647;pointer-events:none;border:2px solid ' + cfg.theme.accent +
      ';background:color-mix(in srgb,' + cfg.theme.accent + ' 18%, transparent);border-radius:6px;transition:all 60ms ease;';
    document.documentElement.appendChild(zapOverlay);
    document.addEventListener('mousemove', onZapMove, true);
    document.addEventListener('click', onZapClick, true);
    document.addEventListener('keydown', onZapKey, true);
  }

  // ---- Reading Mode (Shadow DOM isolated) -----------------------------------
  let readerHost = null;
  function toggleReader() {
    if (readerHost) { readerHost.remove(); readerHost = null; return; }
    const candidates = Array.from(document.querySelectorAll('article, main, [role="main"], .post, .article, .entry-content'));
    let best = candidates.sort((a, b) => (b.innerText || '').length - (a.innerText || '').length)[0] || document.body;
    const title = (document.querySelector('h1')?.innerText || document.title || '').trim();
    const paras = Array.from(best.querySelectorAll('h1,h2,h3,h4,p,blockquote,pre,ul,ol'))
      .filter(el => (el.innerText || '').trim().length > 0)
      .slice(0, 300);

    readerHost = document.createElement('div');
    readerHost.style.cssText = 'position:fixed;inset:0;z-index:2147483646;';
    const shadow = readerHost.attachShadow({ mode: 'closed' });
    const wrap = document.createElement('div');
    wrap.className = 'qi-reader';

    const style = document.createElement('style');
    style.textContent = `
      .qi-reader {
        position: fixed; inset: 0; overflow-y: auto;
        background: ${cfg.theme.bg}; color: ${cfg.theme.fg};
        font-family: Georgia, "Noto Serif", ui-serif, serif;
        line-height: 1.75; font-size: 19px; padding: 48px 24px 96px;
        box-sizing: border-box;
      }
      .qi-reader-inner { max-width: 700px; margin: 0 auto; }
      .qi-reader-bar {
        display: flex; align-items: center; justify-content: space-between;
        margin-bottom: 32px; padding-bottom: 14px;
        border-bottom: 1px solid ${cfg.theme.selection};
        font-family: "${cfg.theme.font}", ui-sans-serif, system-ui, sans-serif; font-size: 13px;
        color: ${cfg.theme.muted};
      }
      .qi-reader-btn {
        background: ${cfg.theme.selection}; color: ${cfg.theme.fg};
        border: none; border-radius: 6px; padding: 6px 12px; cursor: pointer; font-size: 12px;
      }
      .qi-reader-btn:hover { background: ${cfg.theme.accent}; color: ${cfg.theme.bg}; }
      h1 { font-size: 32px; line-height: 1.25; margin: 0 0 24px; }
      h2 { font-size: 23px; margin: 32px 0 12px; }
      h3 { font-size: 19px; margin: 24px 0 10px; }
      p { margin: 0 0 18px; }
      blockquote { border-left: 3px solid ${cfg.theme.accent}; margin: 20px 0; padding: 4px 0 4px 18px; opacity: 0.88; }
      pre { background: ${cfg.theme.bgDark}; padding: 14px 16px; border-radius: 8px; overflow-x: auto; font-size: 14px; }
      ul, ol { margin: 0 0 18px; padding-left: 24px; }
    `;
    const inner = document.createElement('div');
    inner.className = 'qi-reader-inner';
    const bar = document.createElement('div');
    bar.className = 'qi-reader-bar';
    const hostSpan = document.createElement('span');
    hostSpan.textContent = location.hostname + ' · Reading Mode';
    const actions = document.createElement('div');
    actions.style.cssText = 'display:flex;gap:8px;';
    let fontSize = 19;
    const mkBtn = (label, fn) => {
      const b = document.createElement('button');
      b.className = 'qi-reader-btn';
      b.textContent = label;
      b.onclick = fn;
      return b;
    };
    actions.appendChild(mkBtn('A-', () => { fontSize = Math.max(14, fontSize - 2); wrap.style.fontSize = fontSize + 'px'; }));
    actions.appendChild(mkBtn('A+', () => { fontSize = Math.min(28, fontSize + 2); wrap.style.fontSize = fontSize + 'px'; }));
    actions.appendChild(mkBtn('Exit Reading Mode (Esc)', () => toggleReader()));
    bar.appendChild(hostSpan);
    bar.appendChild(actions);
    inner.appendChild(bar);

    const h1 = document.createElement('h1');
    h1.textContent = title;
    inner.appendChild(h1);

    const seen = new Set();
    for (const el of paras) {
      const txt = (el.innerText || '').trim();
      if (!txt || txt === title || seen.has(txt)) continue;
      seen.add(txt);
      const tag = el.tagName.toLowerCase();
      const copy = document.createElement(tag === 'h1' ? 'h2' : tag);
      copy.textContent = txt;
      inner.appendChild(copy);
    }
    wrap.appendChild(inner);
    shadow.appendChild(style);
    shadow.appendChild(wrap);
    document.documentElement.appendChild(readerHost);
  }

  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && readerHost) { e.preventDefault(); toggleReader(); }
  }, true);

  // ---- Shift+Click Link Peek & Shift+Hover Link Preview Card ----------------
  function findAnchor(el) {
    while (el && el.nodeType === 1) {
      if (el.tagName === 'A' && el.href) {
        const href = el.href;
        if (href.startsWith('http://') || href.startsWith('https://')) return el;
      }
      el = el.parentElement;
    }
    return null;
  }

  function hasSelectionOrEditable() {
    const sel = window.getSelection();
    if (sel && sel.toString().trim().length > 0) return true;
    const ae = document.activeElement;
    if (ae && (ae.tagName === 'INPUT' || ae.tagName === 'TEXTAREA' || ae.isContentEditable)) return true;
    return false;
  }

  document.addEventListener('click', (e) => {
    if (!cfg.peekEnabled) return;
    if (zapActive) return;
    if (!e.shiftKey || e.ctrlKey || e.altKey || e.metaKey || e.button !== 0) return;
    if (hasSelectionOrEditable()) return;
    const a = findAnchor(e.target);
    if (!a) return;
    e.preventDefault();
    e.stopPropagation();
    hidePreviewCard();
    send('page.peek', JSON.stringify({ url: a.href }));
  }, true);

  // Shift+Hover Link Preview Card (Yab LinkCard)
  let previewHost = null;
  let previewTimer = null;
  let previewHideTimer = null;
  let previewUrl = '';
  let previewAnchor = null;
  let lastPointer = { x: 0, y: 0 };
  let shiftDown = false;
  let previewReqSeq = 0;
  let activePreviewReq = 0;

  function hidePreviewCard() {
    if (previewTimer) { clearTimeout(previewTimer); previewTimer = null; }
    if (previewHideTimer) { clearTimeout(previewHideTimer); previewHideTimer = null; }
    if (previewAnchor) {
      previewAnchor.style.outline = '';
      previewAnchor.style.outlineOffset = '';
      previewAnchor = null;
    }
    previewUrl = '';
    if (previewHost) { previewHost.remove(); previewHost = null; }
  }

  function showPreviewCard(anchor, data) {
    if (!anchor || previewUrl !== data.url) return;
    if (previewHost) previewHost.remove();

    const r = anchor.getBoundingClientRect();
    const cardW = 312;
    let left = Math.min(window.innerWidth - cardW - 14, Math.max(14, r.left));
    let top = r.bottom + 10;
    const placeAbove = (top + 190 > window.innerHeight) && (r.top > 200);
    if (placeAbove) top = Math.max(14, r.top - 10);

    previewHost = document.createElement('div');
    previewHost.style.cssText =
      `position:fixed;z-index:2147483645;left:${left}px;top:${top}px;` +
      (placeAbove ? 'transform:translateY(-100%);' : '') +
      'width:' + cardW + 'px;';

    const shadow = previewHost.attachShadow({ mode: 'closed' });
    const style = document.createElement('style');
    style.textContent = `
      .card {
        background: ${cfg.theme.bgDark}; color: ${cfg.theme.fg};
        border: 1px solid ${cfg.theme.selection};
        border-radius: 12px; overflow: hidden;
        box-shadow: 0 14px 36px rgba(0,0,0,0.42);
        font-family: "${cfg.theme.font}", ui-sans-serif, system-ui, sans-serif;
        animation: qiIn 110ms cubic-bezier(.2,.8,.2,1);
      }
      @keyframes qiIn { from { opacity: 0; transform: translateY(4px) scale(0.985); } to { opacity: 1; transform: none; } }
      .thumb { width: 100%; height: 128px; object-fit: cover; display: block; border-bottom: 1px solid ${cfg.theme.selection}; }
      .body { padding: 12px 14px; }
      .site { font-size: 11px; color: ${cfg.theme.accent}; letter-spacing: 0.02em; margin-bottom: 4px; display: flex; justify-content: space-between; align-items: center; }
      .title { font-size: 13.5px; font-weight: 600; line-height: 1.35; margin-bottom: 5px; display: -webkit-box; -webkit-line-clamp: 2; -webkit-box-orient: vertical; overflow: hidden; }
      .desc { font-size: 12px; line-height: 1.45; color: ${cfg.theme.muted}; display: -webkit-box; -webkit-line-clamp: 3; -webkit-box-orient: vertical; overflow: hidden; }
      .foot { padding: 8px 14px; border-top: 1px solid ${cfg.theme.selection}; display: flex; justify-content: space-between; align-items: center; font-size: 11px; color: ${cfg.theme.muted}; }
      .pill { background: ${cfg.theme.selection}; color: ${cfg.theme.fg}; border: none; border-radius: 6px; padding: 4px 8px; cursor: pointer; font-size: 11px; }
      .pill:hover { background: ${cfg.theme.accent}; color: ${cfg.theme.bg}; }
    `;
    const card = document.createElement('div');
    card.className = 'card';
    if (data.image) {
      const img = document.createElement('img');
      img.className = 'thumb';
      img.referrerPolicy = 'no-referrer';
      img.src = data.image;
      img.onerror = () => img.remove();
      card.appendChild(img);
    }
    const body = document.createElement('div');
    body.className = 'body';
    const site = document.createElement('div');
    site.className = 'site';
    site.textContent = data.site_name || new URL(data.url).hostname;
    const title = document.createElement('div');
    title.className = 'title';
    title.textContent = data.loading ? 'Loading preview...' : (data.title || data.url);
    body.appendChild(site);
    body.appendChild(title);
    if (data.description) {
      const desc = document.createElement('div');
      desc.className = 'desc';
      desc.textContent = data.description;
      body.appendChild(desc);
    }
    const foot = document.createElement('div');
    foot.className = 'foot';
    const hint = document.createElement('span');
    hint.textContent = 'Shift+Click to Peek';
    const openBtn = document.createElement('button');
    openBtn.className = 'pill';
    openBtn.textContent = 'Peek';
    openBtn.onclick = (ev) => {
      ev.preventDefault();
      ev.stopPropagation();
      const targetUrl = data.url;
      hidePreviewCard();
      send('page.peek', JSON.stringify({ url: targetUrl }));
    };
    foot.appendChild(hint);
    foot.appendChild(openBtn);
    card.appendChild(body);
    card.appendChild(foot);
    shadow.appendChild(style);
    shadow.appendChild(card);

    previewHost.addEventListener('mouseenter', () => {
      if (previewHideTimer) { clearTimeout(previewHideTimer); previewHideTimer = null; }
    });
    previewHost.addEventListener('mouseleave', () => {
      previewHideTimer = setTimeout(hidePreviewCard, 120);
    });
    document.documentElement.appendChild(previewHost);
  }

  function armPreviewAtPointer() {
    if (!cfg.linkPreviewCards || !shiftDown || zapActive || hasSelectionOrEditable()) return;
    const el = document.elementFromPoint(lastPointer.x, lastPointer.y);
    const a = findAnchor(el);
    if (!a) return;
    if (previewUrl === a.href && previewHost) return;
    if (previewTimer) clearTimeout(previewTimer);
    previewTimer = setTimeout(() => {
      if (!shiftDown) return;
      if (previewAnchor && previewAnchor !== a) {
        previewAnchor.style.outline = '';
        previewAnchor.style.outlineOffset = '';
      }
      previewAnchor = a;
      previewUrl = a.href;
      a.style.outline = '1.5px solid ' + cfg.theme.accent;
      a.style.outlineOffset = '2px';
      const seq = ++previewReqSeq;
      activePreviewReq = seq;
      showPreviewCard(a, { url: a.href, site_name: new URL(a.href).hostname, title: a.textContent.trim() || a.href, loading: true });
      send('page.previewReq', JSON.stringify({ seq, url: a.href }));
    }, 180);
  }

  document.addEventListener('mousemove', (e) => {
    lastPointer.x = e.clientX;
    lastPointer.y = e.clientY;
    shiftDown = e.shiftKey;
    if (!shiftDown) {
      if (previewHost && !previewHideTimer) previewHideTimer = setTimeout(hidePreviewCard, 120);
      return;
    }
    const a = findAnchor(e.target);
    if (a) {
      if (previewHideTimer) { clearTimeout(previewHideTimer); previewHideTimer = null; }
      if (a.href !== previewUrl) armPreviewAtPointer();
    } else if (previewHost && !(previewHost.contains(e.target))) {
      if (!previewHideTimer) previewHideTimer = setTimeout(hidePreviewCard, 140);
    }
  }, true);

  document.addEventListener('keydown', (e) => {
    if (e.key === 'Shift') { shiftDown = true; armPreviewAtPointer(); }
    if (e.key === 'Escape' && previewHost) hidePreviewCard();
  }, true);

  document.addEventListener('keyup', (e) => {
    if (e.key === 'Shift') {
      shiftDown = false;
      if (previewTimer) { clearTimeout(previewTimer); previewTimer = null; }
      if (previewHost && !previewHideTimer) previewHideTimer = setTimeout(hidePreviewCard, 160);
    }
  }, true);

  window.addEventListener('scroll', hidePreviewCard, { passive: true, capture: true });
  window.addEventListener('blur', hidePreviewCard);

  // ---- Commands coming from Qi browser process ------------------------------
  Object.defineProperty(globalThis, '__qiPageCmd', {
    enumerable: false,
    configurable: true,
    value: function(cmd, payloadJson) {
      let data = {};
      try { data = payloadJson ? JSON.parse(payloadJson) : {}; } catch (_) {}
      if (cmd === 'config') {
        if (typeof data.peekEnabled === 'boolean') cfg.peekEnabled = data.peekEnabled;
        if (typeof data.linkPreviewCards === 'boolean') cfg.linkPreviewCards = data.linkPreviewCards;
        if (data.theme) cfg.theme = Object.assign(cfg.theme, data.theme);
        if (Array.isArray(data.hiddenSelectors)) applyHiddenSelectors(data.hiddenSelectors);
      } else if (cmd === 'previewData') {
        if (data.seq === activePreviewReq && previewAnchor && data.url === previewUrl) {
          showPreviewCard(previewAnchor, data);
        }
      } else if (cmd === 'startZap') {
        startZap();
      } else if (cmd === 'toggleReader') {
        toggleReader();
      } else if (cmd === 'extractPage') {
        const maxChars = data.maxChars || 16000;
        const sel = (window.getSelection()?.toString() || '').trim();
        const text = (document.body?.innerText || '').trim().slice(0, maxChars);
        send('page.extracted', JSON.stringify({
          reqId: data.reqId || '',
          title: document.title || '',
          url: location.href,
          selection: sel.slice(0, 4000),
          text: text
        }));
      }
    }
  });

  // Left-edge Sidebar Peek trigger when sidebar is hidden/unpinned
  let lastEdgePing = 0;
  window.addEventListener('mousemove', (e) => {
    if (e.clientX <= 8 && e.buttons === 0) {
      const now = Date.now();
      if (now - lastEdgePing > 350) {
        lastEdgePing = now;
        send('page.edgeHover', '{}');
      }
    }
  }, { passive: true });

  // Ask browser process for initial per-site hidden selectors and theme config
  send('page.ready', JSON.stringify({ host: location.hostname, url: location.href }));
})
)JS";

}  // namespace qi
