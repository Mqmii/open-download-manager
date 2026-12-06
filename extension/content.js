'use strict';
/**
 * ODM — Floating Video Panel (content script, injected into every frame)
 *
 * ODM-style behaviour: hover a <video> (or press play) and a small dark
 * "Download" pill appears at its top-right corner. The stream URL comes from
 * the background sniffer (webRequest) — this script never talks to the
 * desktop bridge directly (the background relays for us).
 *
 * The panel lives in a Shadow DOM tree so the site's CSS cannot break it.
 *
 * HARD-LEARNED FIXES (do not regress):
 *  - NEVER put `all: initial !important` on the host: the browser expands
 *    `all` into `left/top: initial !important` longhands, which then beat
 *    any non-!important left/top we assign later -> panel never positions.
 *    Set left/top with setProperty(..., 'important') instead.
 *  - The panel must STAY visible (loading state) while the sniffer has not
 *    captured a stream yet — HLS manifests only appear once playback
 *    starts; hiding on an empty list made the panel vanish on real sites.
 *  - Reddit (and other web-component players) bury the <video> inside open
 *    Shadow DOM trees: document.querySelectorAll('video') finds NOTHING and
 *    media events are composed:false so 'play' never reaches the document,
 *    even in the capture phase. Discovery must pierce open shadow roots and
 *    'play' must be hooked directly on each discovered video.
 */
(function () {
  if (window.__odmPanelLoaded) return;
  window.__odmPanelLoaded = true;

  const MIN_W = 200, MIN_H = 120;          // ignore tiny/tracker videos
  const DL_KINDS = new Set(['video', 'audio', 'hls']);
  // Single source of truth for "can this entry be handed to the app". A Meta
  // DASH entry qualifies once both rungs are known: the app downloads video +
  // audio and muxes them. Used by the main button, its click handler AND the
  // list rows — they disagreed once, which left the button dead while the
  // entry was perfectly downloadable.
  const canDownload = it => !!it && (DL_KINDS.has(it.kind) ||
                                     it.kind === 'youtube' ||
                                     it.kind === 'vimeo' ||
                                     (it.kind === 'dash' &&
                                      (it.paired || it.videoOnly ||
                                       (it.isMpd && !it.drm && !it.live))));
  const KIND_TAGS = { dash: 'DASH' };
  // Nicer display names than raw extensions for stream types.
  const KIND_LABEL = { hls: 'HLS', dash: 'DASH', youtube: 'YT', vimeo: 'Vimeo' };

  // page URL -> [2160, 1440, ...] as answered by the app (which asks yt-dlp).
  // Only the yt-dlp-routed sites (YouTube, Vimeo) have a quality menu: every
  // other source here is a single file or a manifest, and there is nothing
  // to choose between.
  const ytHeights = new Map();
  let ytHeightsPending = '';

  function ensureYtHeights() {
    const key = location.href;
    if (ytHeights.has(key) || ytHeightsPending === key) return;
    ytHeightsPending = key;
    chrome.runtime.sendMessage({ t: 'ODM_YT_FORMATS', pageUrl: key })
      .then(r => {
        if (ytHeightsPending === key) ytHeightsPending = '';
        const list = (r && Array.isArray(r.heights)) ? r.heights : [];
        // Only cache non-empty results so starting ODM later populates the menu.
        if (list.length) {
          ytHeights.set(key, list);
          if (ytHeights.size > 32) ytHeights.delete(ytHeights.keys().next().value);
          if (visible && location.href === key) render(itemsCache);
        }
      })
      .catch(() => { if (ytHeightsPending === key) ytHeightsPending = ''; });
  }

  // blob: url -> Set(segment urls) and Set(xpv_asset_id) reported by
  // mse_probe.js. Watching which CDN segment bytes the player feeds into each
  // <video>'s MediaSource makes "which video did the user hover" a site-
  // agnostic fact instead of a guess.
  const MAX_BLOBS = 64;
  const blobAssets = new Map();
  const blobUrls = new Map();

  // The asset id lives in the base64 `efg` param Meta puts on every rung URL.
  function assetOfUrl(u) {
    try {
      const efg = new URL(u).searchParams.get('efg');
      if (!efg) return '';
      const b64 = efg.replace(/-/g, '+').replace(/_/g, '/');
      return String(JSON.parse(atob(b64)).xpv_asset_id || '');
    } catch (e) { return ''; }
  }

  function bindAsset(blob, url) {
    if (!blob || !url) return false;
    let changed = false;
    let uset = blobUrls.get(blob);
    if (!uset) {
      if (blobUrls.size >= MAX_BLOBS) blobUrls.delete(blobUrls.keys().next().value);
      uset = new Set();
      blobUrls.set(blob, uset);
    }
    if (!uset.has(url)) {
      uset.add(url);
      changed = true;
    }
    const id = assetOfUrl(url);
    if (id) {
      let aset = blobAssets.get(blob);
      if (!aset) {
        if (blobAssets.size >= MAX_BLOBS) blobAssets.delete(blobAssets.keys().next().value);
        aset = new Set();
        blobAssets.set(blob, aset);
      }
      if (!aset.has(id)) {
        aset.add(id);
        changed = true;
      }
    }
    return changed;
  }

  window.addEventListener('message', (e) => {
    if (e.source !== window) return;
    const d = e.data;
    if (!d) return;
    let changed = false;
    if (d.source === 'odm-mse') {
      changed = bindAsset(d.blob, d.url);
    } else if (d.source === 'odm-mse-snapshot' && Array.isArray(d.data)) {
      // Answer to askProbe(): bindings made before this script attached.
      for (const [blob, urls] of d.data)
        for (const u of urls) changed = bindAsset(blob, u) || changed;
    } else {
      return;
    }
    // The panel can now resolve the hovered video exactly — re-render it.
    if (changed && visible) refreshPanelMedia();
  });

  // The probe starts at document_start, this script at document_idle, so the
  // clip playing on arrival was bound before anyone was listening. Ask.
  function askProbe() {
    try { window.postMessage({ source: 'odm-mse-req' }, location.origin); } catch (e) {}
  }
  askProbe();

  // Driven by the popup's "Video download panel" switch (global + per-site).
  let globalVideoEnabled = true;
  let disabledVideoSites = [];
  let captureEnabled = true;
  let host = null, shadow = null;
  let btnEl = null, listEl = null, barEl = null, lblEl = null;
  let activeVideo = null;
  let itemsCache = [];
  let visible = false;
  let feedbackActive = false;
  let querySeq = 0;
  let hideTimer = 0;
  let feedbackTimer = 0;
  let lastMoveCheck = 0;
  let repositionTimer = 0;
  let repositionRaf = 0;

  function siteHost(urlOrHost) {
    if (!urlOrHost) return '';
    const s = String(urlOrHost).trim();
    try {
      if (/^[a-z][a-z0-9+.-]*:\/\//i.test(s)) {
        const u = new URL(s);
        if (u.protocol !== 'http:' && u.protocol !== 'https:') return '';
        return u.hostname.toLowerCase().replace(/^www\./, '').replace(/\.$/, '');
      }
    } catch (e) {
      return '';
    }
    return s.toLowerCase().replace(/^www\./, '').replace(/\.$/, '');
  }

  function isSiteDisabled(urlOrHost, list) {
    if (!Array.isArray(list) || !list.length) return false;
    const h = siteHost(urlOrHost);
    if (!h) return false;
    for (const raw of list) {
      const d = siteHost(raw);
      if (d && (h === d || h.endsWith('.' + d))) return true;
    }
    return false;
  }

  function computePanelEnabled() {
    if (!globalVideoEnabled) return false;
    if (!disabledVideoSites.length) return true;
    if (isSiteDisabled(location.hostname, disabledVideoSites)) return false;
    if (location.ancestorOrigins) {
      for (let i = 0; i < location.ancestorOrigins.length; i++) {
        if (isSiteDisabled(location.ancestorOrigins[i], disabledVideoSites)) return false;
      }
    }
    if (window !== window.top && document.referrer &&
        isSiteDisabled(document.referrer, disabledVideoSites)) {
      return false;
    }
    return true;
  }

  // ---- settings (same toggle as the popup) --------------------------------
  try {
    chrome.storage.local.get({ videoPanelEnabled: true, disabledVideoSites: [] }, d => {
      globalVideoEnabled = !!d.videoPanelEnabled;
      disabledVideoSites = Array.isArray(d.disabledVideoSites) ? d.disabledVideoSites : [];
      captureEnabled = computePanelEnabled();
      // The read is async and defaults to ON: a play/hover landing in that
      // window opens the panel while the toggle is actually OFF. Nothing
      // else ever hides it (mousemove early-returns once disabled, and
      // scheduleHide keeps it while the video plays), so reconcile here.
      if (!captureEnabled) hide();
    });
    chrome.storage.onChanged.addListener((changes, area) => {
      if (area !== 'local') return;
      if (changes.videoPanelEnabled) {
        globalVideoEnabled = !!changes.videoPanelEnabled.newValue;
      }
      if (changes.disabledVideoSites) {
        disabledVideoSites = Array.isArray(changes.disabledVideoSites.newValue)
          ? changes.disabledVideoSites.newValue : [];
      }
      if (changes.videoPanelEnabled || changes.disabledVideoSites) {
        captureEnabled = computePanelEnabled();
        if (!captureEnabled) hide();
      }
    });
  } catch (e) { /* extension context invalidated after reload */ }

  // ---- video discovery ------------------------------------------------------
  // Light-DOM videos come from the live O(1) HTMLCollection; open shadow roots
  // (Reddit's <shreddit-player> & co.) are discovered lazily and cached so
  // background tabs or plain pages never run querySelectorAll('*') in a loop.
  const SHADOW_TTL = 2500;
  const lightVideos = document.getElementsByTagName('video');
  let shadowCache = [];
  let shadowScanAt = 0;
  let pageHasShadow = false;

  function collectShadowVideos(root, out, depth) {
    if (depth > 6) return;
    if (root !== document) {
      const vids = root.querySelectorAll('video');
      for (let i = 0; i < vids.length; i++) out.push(vids[i]);
    }
    const nodes = root.querySelectorAll('*');
    for (let i = 0; i < nodes.length; i++) {
      const sr = nodes[i].shadowRoot;
      if (sr) {
        pageHasShadow = true;
        collectShadowVideos(sr, out, depth + 1);
      }
    }
  }

  function scanShadowVideos(force) {
    const now = Date.now();
    if (!force && now - shadowScanAt < SHADOW_TTL) return shadowCache;
    shadowScanAt = now;
    const out = [];
    try { collectShadowVideos(document, out, 0); } catch (e) { /* detached roots */ }
    shadowCache = out;
    if (out.length) hookPlay(out);
    return out;
  }

  function allVideos(allowShadowScan) {
    const out = [];
    for (let i = 0; i < lightVideos.length; i++) out.push(lightVideos[i]);
    if (allowShadowScan || pageHasShadow) {
      const sv = scanShadowVideos(false);
      for (let i = 0; i < sv.length; i++) out.push(sv[i]);
    }
    return out;
  }

  function videos(allowShadowScan) {
    const out = [];
    for (const v of allVideos(allowShadowScan)) {
      const r = v.getBoundingClientRect();
      if (r.width >= MIN_W && r.height >= MIN_H) out.push({ v, r });
    }
    return out;
  }

  // Media events are composed:false — a shadow video's 'play' never reaches
  // the document listener below. Hook each discovered video directly.
  const hooked = new WeakSet();
  function hookPlay(vids) {
    for (const v of vids) {
      if (hooked.has(v)) continue;
      hooked.add(v);
      v.addEventListener('play', () => {
        if (!captureEnabled) return;
        const r = v.getBoundingClientRect();
        if (r.width >= MIN_W && r.height >= MIN_H) showFor(v);
      });
    }
  }

  function bgAlpha(color) {
    if (!color || color === 'transparent') return 0;
    const m = color.match(/^rgba?\(\s*[\d.]+\s*,\s*[\d.]+\s*,\s*[\d.]+(?:\s*,\s*([\d.]+))?\s*\)$/);
    if (!m) return 0;
    return m[1] === undefined ? 1 : parseFloat(m[1]) || 0;
  }

  function containsPiercing(ancestor, node) {
    let cur = node;
    let depth = 0;
    while (cur && depth++ < 32) {
      if (cur === ancestor) return true;
      if (ancestor.contains && ancestor.contains(cur)) return true;
      const root = cur.getRootNode ? cur.getRootNode() : null;
      cur = (typeof ShadowRoot !== 'undefined' && root instanceof ShadowRoot) ? root.host : null;
    }
    return false;
  }

  function isVideoEligible(v) {
    if (!v || v.tagName !== 'VIDEO') return false;
    const r = v.getBoundingClientRect();
    if (r.width < MIN_W || r.height < MIN_H) return false;
    try {
      const cs = getComputedStyle(v);
      if (cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity) <= 0.05) {
        return false;
      }
    } catch (e) {}
    return true;
  }

  // True when an element painted in front of underlying page content is a real
  // visual barrier (modal dialog, comments pane, sidebar, dimmed fixed backdrop)
  // rather than a transparent player click-catcher or small control button.
  function isOccludingLayer(el) {
    if (!el || el === host || el === document.documentElement || el === document.body) {
      return false;
    }
    try {
      const cs = getComputedStyle(el);
      if (cs.display === 'none' || cs.visibility === 'hidden') return false;
      const op = parseFloat(cs.opacity);
      if (isFinite(op) && op < 0.3) return false;
      const a = bgAlpha(cs.backgroundColor) * (isFinite(op) ? op : 1);
      if (a < 0.3) return false;
      const r = el.getBoundingClientRect();
      if (a >= 0.85 && r.width >= MIN_W && r.height >= MIN_H) return true;
      if (cs.position === 'fixed' && r.width >= innerWidth * 0.5 && r.height >= innerHeight * 0.5) {
        return true;
      }
    } catch (e) {}
    return false;
  }

  function collectHitStack(root, x, y, out, seen, depth) {
    if (!root || typeof root.elementsFromPoint !== 'function' || depth > 6) return;
    let els;
    try { els = root.elementsFromPoint(x, y); } catch (e) { return; }
    for (let i = 0; i < els.length; i++) {
      const el = els[i];
      if (!el || el === host || seen.has(el)) continue;
      seen.add(el);
      if (el.shadowRoot && typeof el.shadowRoot.elementsFromPoint === 'function') {
        collectHitStack(el.shadowRoot, x, y, out, seen, depth + 1);
      }
      out.push(el);
    }
  }

  function hitStackAt(x, y) {
    if (typeof document.elementsFromPoint !== 'function') return null;
    const out = [];
    collectHitStack(document, x, y, out, new Set(), 0);
    return out;
  }

  // Returns true if another video or an unrelated opaque modal/panel/backdrop
  // sits in front of `v` at viewport point (x, y).
  function isVideoOccludedAt(v, x, y, prebuiltStack) {
    const stack = prebuiltStack || hitStackAt(x, y);
    if (!stack || !stack.length) return false;
    for (let i = 0; i < stack.length; i++) {
      const el = stack[i];
      if (el === v) return false;
      if (el.tagName === 'VIDEO' && isVideoEligible(el)) return true;
      if (containsPiercing(el, v)) return false;
      if (isOccludingLayer(el)) return true;
    }
    return false;
  }

  function isVideoOccluded(v) {
    if (!v) return false;
    const r = v.getBoundingClientRect();
    const vl = Math.max(0, r.left), vr = Math.min(innerWidth, r.right);
    const vt = Math.max(0, r.top),  vb = Math.min(innerHeight, r.bottom);
    if (vr - vl < 20 || vb - vt < 20) return true;
    return isVideoOccludedAt(v, (vl + vr) * 0.5, (vt + vb) * 0.5);
  }

  function videoAtPoint(x, y) {
    const stack = hitStackAt(x, y);
    if (stack) {
      // Pass 1: exact front-to-back paint order via elementsFromPoint so a
      // modal/lightbox video beats hidden background feed videos behind it,
      // and hovering an opaque comments pane never wakes a video underneath.
      for (let i = 0; i < stack.length; i++) {
        const el = stack[i];
        if (el.tagName === 'VIDEO' && isVideoEligible(el)) {
          if (typeof ShadowRoot !== 'undefined' && el.getRootNode() instanceof ShadowRoot) {
            hookPlay([el]);
          }
          return el;
        }
        if (isOccludingLayer(el)) break;
      }
      // Pass 2: fallback for players that set `pointer-events: none` on <video>
      // (omitted from elementsFromPoint), still rejecting occluded videos.
      const cands = [];
      for (let i = lightVideos.length - 1; i >= 0; i--) cands.push(lightVideos[i]);
      const sv = scanShadowVideos(false);
      for (let i = sv.length - 1; i >= 0; i--) cands.push(sv[i]);
      for (let i = 0; i < cands.length; i++) {
        const v = cands[i];
        const r = v.getBoundingClientRect();
        if (r.width >= MIN_W && r.height >= MIN_H &&
            x >= r.left && x <= r.right && y >= r.top && y <= r.bottom &&
            isVideoEligible(v) && !isVideoOccludedAt(v, x, y, stack)) {
          return v;
        }
      }
      return null;
    }

    // Fallback when elementsFromPoint is unavailable: check in reverse DOM order.
    for (let i = lightVideos.length - 1; i >= 0; i--) {
      const v = lightVideos[i];
      const r = v.getBoundingClientRect();
      if (r.width >= MIN_W && r.height >= MIN_H &&
          x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) {
        return v;
      }
    }
    const sv = scanShadowVideos(false);
    for (let i = sv.length - 1; i >= 0; i--) {
      const v = sv[i];
      const r = v.getBoundingClientRect();
      if (r.width >= MIN_W && r.height >= MIN_H &&
          x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) {
        return v;
      }
    }
    return null;
  }

  // ---- panel construction (Shadow DOM => site CSS can't touch it) ----------
  function ensurePanel() {
    if (host && host.isConnected) return;
    host = document.createElement('div');
    host.setAttribute('data-odm-panel', '');
    // NOTE: no `all: initial` here — see the header comment.
    host.style.cssText = 'position:fixed !important; z-index:2147483647 !important; display:none;';
    shadow = host.attachShadow({ mode: 'open' });
    shadow.innerHTML =
      '<style>' +
      '*{box-sizing:border-box;margin:0;padding:0;' +
      'font-family:"Segoe UI",Inter,Arial,sans-serif;}' +
      '.wrap{position:relative;font-size:12px;}' +
      '.bar{display:flex;border-radius:8px;overflow:hidden;' +
      'box-shadow:0 4px 18px rgba(0,0,0,.45);}' +
      'button{border:0;cursor:pointer;font-size:12px;font-weight:600;' +
      'color:#fff;background:#1c1c26;padding:7px 11px;display:flex;' +
      'align-items:center;gap:6px;transition:background .15s;white-space:nowrap;}' +
      'button:hover:not(:disabled){background:#6a5cff;}' +
      'button:disabled{opacity:.55;cursor:default;}' +
      '.main{border-radius:8px 0 0 8px;}' +
      '.caret{border-radius:0 8px 8px 0;border-left:1px solid #33333f;' +
      'padding:7px 8px;}' +
      '.caret:hover{background:#5a4ce0;}' +
      '.single .main{border-radius:8px;}' +
      '.single .caret{display:none;}' +
      '.ico{font-size:13px;line-height:1;}' +
      '.list{position:absolute;right:0;top:calc(100% + 6px);min-width:230px;' +
      'max-width:340px;max-height:300px;overflow-y:auto;background:#18181f;' +
      'border:1px solid #2c2c38;border-radius:10px;' +
      'box-shadow:0 8px 28px rgba(0,0,0,.55);}' +
      '.list.up{top:auto;bottom:calc(100% + 6px);}' +
      '.list.lft{right:auto;left:0;}' +
      '.row{display:flex;align-items:center;gap:8px;padding:8px 11px;' +
      'cursor:pointer;}' +
      '.row:hover:not(.off){background:#262633;}' +
      '.row .ext{font-weight:700;color:#8f83ff;min-width:36px;' +
      'text-transform:uppercase;}' +
      '.row .meta{flex:1;color:#c9c9d6;overflow:hidden;' +
      'text-overflow:ellipsis;white-space:nowrap;}' +
      '.row .tag{font-size:10px;color:#9a9aa8;background:#262633;' +
      'border-radius:4px;padding:2px 6px;}' +
      '.row.off{cursor:default;opacity:.5;}' +
      '.ok{background:#1f6f43 !important;}' +
      '.err{background:#8c2f39 !important;}' +
      '</style>' +
      '<div class="wrap">' +
      '<div class="bar" id="bar">' +
      '<button class="main" id="main" type="button">' +
      '<span class="ico">⬇</span><span id="lbl">Download</span>' +
      '</button>' +
      '<button class="caret" id="caret" type="button" title="Other streams">▾</button>' +
      '</div>' +
      '<div class="list" id="list" hidden></div>' +
      '</div>';
    (document.documentElement || document.body).appendChild(host);

    barEl = shadow.getElementById('bar');
    btnEl = shadow.getElementById('main');
    lblEl = shadow.getElementById('lbl');
    listEl = shadow.getElementById('list');
    const caret = shadow.getElementById('caret');

    btnEl.addEventListener('click', () => {
      const p = itemsCache[0];
      if (canDownload(p)) download(p);
    });
    caret.addEventListener('click', () => {
      listEl.hidden = !listEl.hidden;
      if (!listEl.hidden) positionList();
    });
    barEl.addEventListener('mouseenter', () => clearTimeout(hideTimer));
    listEl.addEventListener('mouseenter', () => clearTimeout(hideTimer));
    barEl.addEventListener('mouseleave', scheduleHide);
    listEl.addEventListener('mouseleave', scheduleHide);
  }

  // ---- show / hide / position ----------------------------------------------
  // Observe DOM removals only while the panel is actually visible so idle tabs
  // pay zero MutationObserver cost on React/YouTube/X DOM churn.
  const detachObserver = new MutationObserver(() => {
    if (activeVideo && !activeVideo.isConnected) hide();
  });

  function refreshPanelMedia() {
    const seq = ++querySeq;
    const targetVideo = activeVideo;
    queryMedia(targetVideo).then(items => {
      if (seq !== querySeq || !visible || activeVideo !== targetVideo) return;
      itemsCache = items;
      render(items);
    });
  }

  function showFor(video) {
    if (!captureEnabled || isFullscreenLike(video) || isVideoOccluded(video)) return;
    const switched = activeVideo !== video;
    activeVideo = video;
    askProbe();                 // pick up bindings made since the last panel
    ensurePanel();
    if (switched) {
      clearTimeout(feedbackTimer);
      feedbackActive = false;
      if (barEl) barEl.classList.remove('ok', 'err');
      if (listEl) listEl.hidden = true;
    }
    visible = true;
    host.style.display = 'block';
    try {
      detachObserver.disconnect();
      if (document.documentElement) {
        detachObserver.observe(document.documentElement, { childList: true, subtree: true });
      }
    } catch (e) {}
    reposition();
    refreshPanelMedia();
  }

  function hide() {
    ++querySeq;
    clearTimeout(hideTimer);
    clearTimeout(feedbackTimer);
    if (repositionRaf) { cancelAnimationFrame(repositionRaf); repositionRaf = 0; }
    detachObserver.disconnect();
    visible = false;
    feedbackActive = false;
    activeVideo = null;
    itemsCache = [];
    if (barEl) barEl.classList.remove('ok', 'err');
    if (listEl) listEl.hidden = true;
    if (host) host.style.display = 'none';
  }

  function scheduleHide() {
    clearTimeout(hideTimer);
    hideTimer = setTimeout(() => {
      // ODM keeps the panel while the video is playing, even if the mouse
      // has wandered off; a paused video loses it after the grace period.
      if (activeVideo && !activeVideo.paused && !activeVideo.ended) return;
      hide();
    }, 1100);
  }


  // True fullscreen (Fullscreen API) or a player's CSS fake-fullscreen (a
  // fixed-position ancestor of the video covering the viewport, e.g. JW
  // Player's jw-flag-fullscreen) must hide the panel — the user is watching.
  function isFullscreenLike(videoEl) {
    if (document.fullscreenElement || document.webkitFullscreenElement) return true;
    // CSS-fake check runs at TOP LEVEL only: inside an iframe a "fake
    // fullscreen" can never exceed the frame (embeds legitimately fill 100%
    // of their frame by design) — there the Fullscreen API is the only signal.
    if (window !== window.top) return false;
    let el = videoEl || activeVideo;
    let depth = 0;
    while (el && el !== document.body && el !== document.documentElement && depth++ < 24) {
      if (getComputedStyle(el).position === 'fixed') {
        const r = el.getBoundingClientRect();
        if (r.width >= innerWidth * 0.95 && r.height >= innerHeight * 0.95)
          return true;
      }
      el = el.parentElement ||
           (el.getRootNode() instanceof ShadowRoot ? el.getRootNode().host : null);
    }
    return false;
  }

  function scheduleReposition() {
    if (!visible || repositionRaf) return;
    repositionRaf = requestAnimationFrame(() => {
      repositionRaf = 0;
      reposition();
    });
  }

  // IMPORTANT: left/top need !important — player stylesheets (JW & co.) ship
  // !important rules, and plain inline assignments lose against them.
  function reposition() {
    if (!visible || !activeVideo || !host) return;
    const r = activeVideo.getBoundingClientRect();
    if (isFullscreenLike()) { host.style.display = 'none'; return; }
    if (r.width < MIN_W || r.height < MIN_H ||
        r.bottom < 0 || r.right < 0 ||
        r.top > innerHeight || r.left > innerWidth ||
        isVideoOccluded(activeVideo)) {
      host.style.display = 'none';
      return;
    }
    host.style.display = 'block';
    const pw = host.offsetWidth || 130;
    const ph = host.offsetHeight || 34;
    // Clamp into the viewport so the pill never slides off-screen.
    const left = Math.max(4, Math.min(r.right - pw - 8, innerWidth - pw - 4));
    const top = Math.max(4, Math.min(r.top + 8, innerHeight - ph - 4));
    host.style.setProperty('left', left + 'px', 'important');
    host.style.setProperty('top', top + 'px', 'important');
    if (listEl && !listEl.hidden) positionList();
  }

  // Keep the dropdown fully inside the viewport: open upwards when the panel
  // hugs the bottom edge, flip to left alignment only when the default
  // right-aligned list would spill off the LEFT edge, and cap its height
  // with an inner scrollbar.
  function positionList() {
    if (!host || !listEl) return;
    const hr = host.getBoundingClientRect();
    const lw = listEl.offsetWidth || 260;
    listEl.classList.toggle('up', hr.bottom + 6 + 300 > innerHeight && hr.top > 310);
    const overflowLeft = hr.right - lw < 4;
    const canFlipRight = hr.left + lw <= innerWidth - 4;
    listEl.classList.toggle('lft', overflowLeft && canFlipRight);
    listEl.style.maxHeight = Math.min(300, innerHeight - 16) + 'px';
  }

  // ---- media list (from the background sniffer) -----------------------------
  // Feed pages (Reddit home & co.) autoplay MANY videos into one tab list.
  // To pin the panel to the HOVERED video, harvest media-URL hints from the
  // element and its (shadow-host) ancestors: players carry the stream URL in
  // attributes (<shreddit-player src="…m3u8" preview="…mp4">). Streams from
  // the same CDN directory belong to the same video.
  function mediaDir(u) {
    try {
      const x = new URL(u);
      return x.origin + x.pathname.slice(0, x.pathname.lastIndexOf('/') + 1);
    } catch (e) { return ''; }
  }

  function mediaDirHints(video) {
    const dirs = new Set();
    const consider = u => {
      if (!/^https?:\/\//i.test(u)) return;
      const path = u.split('?')[0].split('#')[0];
      if (/\.(m3u8|mpd|mp4|webm|mov|m4v|mp3|m4a)$/i.test(path))
        dirs.add(mediaDir(u));
    };
    if (video && /^https?:/i.test(video.currentSrc || ''))
      consider(video.currentSrc);
    let el = video, depth = 0;
    while (el && depth++ < 12) {
      if (el.attributes)
        for (const a of el.attributes) consider(a.value || '');
      el = el.parentElement ||
           (el.getRootNode() instanceof ShadowRoot ? el.getRootNode().host : null);
    }
    return dirs;
  }

  // X.com / Twitter serves every video from video.twimg.com and its poster from
  // pbs.twimg.com using the SAME media type + id:
  //   pbs.twimg.com/amplify_video_thumb/<id>/img/...  <-> video.twimg.com/amplify_video/<id>/pl/...m3u8
  //   pbs.twimg.com/ext_tw_video_thumb/<id>/pu/img/... <-> video.twimg.com/ext_tw_video/<id>/pu/pl/...m3u8
  //   pbs.twimg.com/tweet_video_thumb/<key>.jpg       <-> video.twimg.com/tweet_video/<key>.mp4
  // Normalising both to "<type>:<id>" pins each <video> on a feed or reply
  // thread to its own stream instead of whichever preloaded video arrived last.
  function twimgVideoKey(u) {
    if (!u || typeof u !== 'string') return '';
    let x;
    try { x = new URL(u); } catch (e) { return ''; }
    if (!/(?:^|\.)twimg\.com$/i.test(x.hostname)) return '';
    const m = x.pathname.match(/^\/(amplify_video|ext_tw_video)(?:_thumb)?\/(\d+)(?:\/|$)/i);
    if (m) return m[1].toLowerCase() + ':' + m[2];
    const gif = x.pathname.match(/^\/tweet_video(?:_thumb)?\/([^/.]+)/i);
    if (gif) return 'tweet_video:' + gif[1];
    return '';
  }

  function videoTwimgKeys(video) {
    const keys = new Set();
    if (!video) return keys;
    const add = u => { const k = twimgVideoKey(u); if (k) keys.add(k); };
    add(video.poster || '');
    add(video.currentSrc || '');
    add(video.src || '');
    // Fallback: X sometimes renders the thumbnail on a sibling <img> inside the
    // single-video player wrapper before poster is set. Stay inside videoPlayer
    // (never the whole <article>) so quoted-tweet videos cannot collide.
    if (!keys.size && typeof video.closest === 'function') {
      const player = video.closest('[data-testid="videoPlayer"], [data-testid="videoComponent"]');
      if (player && typeof player.querySelectorAll === 'function') {
        for (const img of player.querySelectorAll('img[src]')) {
          add(img.getAttribute('src') || img.src || '');
        }
      }
    }
    return keys;
  }

  function titleForVideo(video) {
    if (video && videoTwimgKeys(video).size && typeof video.closest === 'function') {
      const article = video.closest('article');
      if (article && typeof article.querySelector === 'function') {
        const textEl = article.querySelector('[data-testid="tweetText"]');
        const rawText = textEl ? String(textEl.innerText || textEl.textContent || '') : '';
        const text = rawText.replace(/\s+/g, ' ').trim().slice(0, 80);
        const userEl = article.querySelector('[data-testid="User-Name"]');
        const userRaw = userEl ? String(userEl.innerText || userEl.textContent || '') : '';
        const handleMatch = userRaw.match(/@[A-Za-z0-9_]+/);
        const handle = handleMatch ? handleMatch[0] : '';
        if (handle && text) return handle + ' - ' + text;
        if (text) return text;
        if (handle) return handle + ' video';
      }
    }
    return document.title || '';
  }

  const MANIFEST_SUBDIRS = new Set([
    'pl', 'playlist', 'playlists', 'manifest', 'manifests',
    'hls', 'dash', 'm3u8', 'mpd', 'master', 'smil', 'index'
  ]);

  function looksLikeVideoId(seg) {
    if (!seg || seg.length < 6) return false;
    return /\d{5,}/.test(seg) ||
      (/^[a-f0-9_-]{12,}$/i.test(seg) && /\d/.test(seg)) ||
      (/^[a-z0-9_-]{10,}$/i.test(seg) && /\d/.test(seg) && /[a-z]/i.test(seg));
  }

  function dirSegments(u) {
    try {
      const x = new URL(u);
      const dir = x.pathname.slice(0, x.pathname.lastIndexOf('/') + 1);
      return { origin: x.origin, pathname: x.pathname, segs: dir.split('/').filter(Boolean) };
    } catch (e) { return null; }
  }

  function urlStemOf(u) {
    try {
      const p = new URL(u).pathname;
      const base = p.slice(p.lastIndexOf('/') + 1);
      const dot = base.lastIndexOf('.');
      return dot > 0 ? base.slice(0, dot) : base;
    } catch (e) { return ''; }
  }

  // Site-agnostic match score between an MSE segment URL fed into a <video>'s
  // SourceBuffer and a sniffed manifest/media entry. Higher scores win so flat
  // shared directories prefer exact stem/refDir matches over coarse dir matches.
  function scoreUrlMatch(segUrl, item) {
    if (!segUrl || !item || !item.url) return 0;

    if (item.asset) {
      const a = typeof assetOfUrl === 'function' ? assetOfUrl(segUrl) : '';
      if (a && a === item.asset) return 1000;
    }

    const s = dirSegments(segUrl);
    const m = dirSegments(item.url);
    if (!s || !m) return 0;

    if (s.origin === m.origin && s.pathname === m.pathname) return 900;

    let best = 0;

    // Cross-origin or nested manifest reference directories from enrichHls/enrichMpd.
    if (Array.isArray(item.refDirs) && item.refDirs.length) {
      const segClean = segUrl.split('?')[0].split('#')[0];
      for (const rd of item.refDirs) {
        if (!rd) continue;
        const rdInfo = dirSegments(rd);
        if (rdInfo && rdInfo.segs.length >= 1 && segClean.startsWith(rd)) {
          best = Math.max(best, 600 + rdInfo.segs.length);
        }
      }
    }

    if (s.origin !== m.origin) return best;

    // Flat-directory stem match (e.g. /videos/clipA.m3u8 + /videos/clipA_720.mp4).
    if (Array.isArray(item.refStems) && item.refStems.length &&
        mediaDir(segUrl) === mediaDir(item.url)) {
      const segStem = urlStemOf(segUrl);
      if (segStem && item.refStems.includes(segStem)) {
        best = Math.max(best, 700);
      }
    }

    // Same-origin path hierarchy:
    //  (a) Segment inside the manifest's directory (Reddit, generic CDNs).
    //  (b) Segment & manifest in sibling subdirs (/pl/ vs /vid/, /manifest/ vs
    //      /media/) under a shared video-id parent (X.com, Cloudflare, Mux).
    let common = 0;
    const minLen = Math.min(m.segs.length, s.segs.length);
    while (common < minLen && m.segs[common] === s.segs[common]) common++;

    if (m.segs.length >= 1 && common === m.segs.length) {
      best = Math.max(best, 400 + common);
    } else if (m.segs.length >= 2 && common === m.segs.length - 1) {
      const mTail = m.segs[common].toLowerCase();
      const parent = m.segs[common - 1];
      if (MANIFEST_SUBDIRS.has(mTail) || looksLikeVideoId(parent)) {
        best = Math.max(best, 300 + common);
      }
    }
    return best;
  }

  async function queryMedia(targetVideo) {
    const vid = targetVideo || activeVideo;
    let items = [];
    try {
      const resp = await chrome.runtime.sendMessage({ t: 'ODM_MEDIA_QUERY' });
      if (resp && Array.isArray(resp.items)) items = resp.items;
    } catch (e) { /* worker waking up or extension reloaded */ }

    let pinned = false;
    const blob = vid ? (vid.currentSrc || vid.src || '') : '';
    const boundUrls = blob && typeof blobUrls !== 'undefined' ? blobUrls.get(blob) : null;
    const boundAssets = blob ? blobAssets.get(blob) : null;

    // 1. Universal MSE identity match (site-agnostic): mse_probe.js tells us
    //    which exact CDN segment URLs were fed into this <video>'s MediaSource.
    //    Searches ALL tab items including prevNav entries retained across SPA
    //    transitions so reused players match immediately.
    if (boundUrls && boundUrls.size && items.length) {
      let maxScore = 0;
      const scored = [];
      for (const it of items) {
        if (it.kind === 'youtube' || it.kind === 'vimeo') {
          scored.push({ it, score: Infinity });
          continue;
        }
        let s = 0;
        for (const u of boundUrls) s = Math.max(s, scoreUrlMatch(u, it));
        if (s > 0) {
          scored.push({ it, score: s });
          if (s > maxScore) maxScore = s;
        }
      }
      if (maxScore > 0) {
        // Keep items at the best specificity tier (yt/vimeo + best-scoring media).
        const minAccept = maxScore >= 700 ? 700 : (maxScore >= 600 ? 600 : maxScore);
        items = scored.filter(x => x.score === Infinity || x.score >= minAccept).map(x => x.it);
        pinned = true;
      } else if (boundAssets && boundAssets.size) {
        // Meta video bound to an asset whose entry isn't downloadable yet:
        // drop unrelated Meta DASH entries rather than offering a neighbour.
        items = items.filter(i => !(i.kind === 'dash' && i.asset));
        pinned = true;
      } else {
        // MSE proved this <video> is playing segments that matched NONE of the
        // sniffed manifests yet. Drop stale prevNav items; if multiple distinct
        // streams exist on the page, stay in "Searching for stream…" rather than
        // guessing the wrong feed video.
        const fresh = items.filter(i => !i.prevNav);
        const ytVimeo = fresh.filter(i => i.kind === 'youtube' || i.kind === 'vimeo');
        const masters = fresh.filter(i => (i.kind === 'hls' && i.master !== false) ||
                                          (i.kind === 'dash' && (i.isMpd || i.asset)) ||
                                          (i.kind === 'video' && !i.trackOf));
        if (ytVimeo.length) {
          items = ytVimeo;
          pinned = true;
        } else if (masters.length > 1) {
          items = [];
          pinned = true;
        }
      }
    } else if (boundAssets && boundAssets.size && items.length) {
      const dashItems = items.filter(i => i.kind === 'dash' && i.asset);
      if (dashItems.length) {
        const own = dashItems.filter(i => boundAssets.has(i.asset));
        items = items.filter(i => !(i.kind === 'dash' && i.asset) || own.includes(i));
        pinned = true;
      }
    }

    // 2. DOM media-URL directory hints (e.g. <shreddit-player src="...m3u8"> or
    //    direct <video src="https://...">): also matches retained prevNav items.
    const dirs = (!pinned && vid) ? mediaDirHints(vid) : new Set();
    if (dirs.size && items.length) {
      items = items.filter(i => i.kind === 'youtube' || i.kind === 'vimeo' ||
                                dirs.has(mediaDir(i.url)));
      pinned = true;
    }

    // 3. X.com / Twitter poster media-id fallback: pins paused or pre-buffered
    //    tweets even before MSE sees a segment append.
    const twKeys = (!pinned && vid) ? videoTwimgKeys(vid) : new Set();
    if (twKeys.size && items.length) {
      items = items.filter(i => {
        const k = twimgVideoKey(i.url);
        return k && twKeys.has(k);
      });
      pinned = true;
    }

    // 4. Unpinned fallback: never serve pre-SPA prevNav entries without an
    //    identity match, so navigating between unbound videos stays clean.
    if (!pinned) {
      items = items.filter(i => !i.prevNav);
      if (vid && isFinite(vid.duration) && vid.duration > 0) {
        const vdur = vid.duration;
        const near = i => i.dur && Math.abs(i.dur - vdur) <= 1.5;
        if (items.some(near))
          items = items.filter(i => !(i.kind === 'dash' && i.dur) || near(i));
      }
    }

    if (!items.length && vid) {
      // Fallback: plain <video src="https://..."> pages the sniffer missed or
      // served from browser cache. Only currentSrc, and only once the element
      // actually has metadata so a hostile page cannot trigger a credentialed
      // download for an unloaded URL.
      const src = vid.currentSrc || '';
      if (/^https?:\/\//i.test(src) && vid.readyState >= 1) {
        items = [{ url: src, kind: 'video', ext: extOf(src) || 'mp4',
                   size: 0, timeStamp: Date.now() }];
      }
    }

    // One HLS master = the whole video (all qualities + audio). Its variant
    // and audio-rendition playlists are subsets — pure noise, drop them.
    if (items.some(i => i.kind === 'hls' && i.master))
      items = items.filter(i => i.kind !== 'hls' || i.master);

    // HLS master beats progressive files: CMAF sites (Reddit & co.) expose
    // the video and audio tracks as SEPARATE .mp4 range-files — the biggest
    // "video" there is silent. The manifest is the only complete choice.
    // Known track files (trackOf) sink below untagged progressive media.
    // YouTube and Vimeo outrank everything: a watch page also streams small
    // audio-only responses (ads, the sound of a preview) that the sniffer
    // files as plain audio, and those were ranking above the video itself —
    // the panel offered a 6 KB MP3 as the headline choice for a 45 MB video.
    const PRIO = { youtube: 4, vimeo: 4, hls: 3, dash: 3, video: 2, audio: 1 };
    const prio = it => (PRIO[it.kind] || 0) - (it.trackOf ? 1.5 : 0);
    return items.slice().sort((a, b) =>
      (canDownload(b) - canDownload(a)) ||
      (prio(b) - prio(a)) ||
      ((b.size || 0) - (a.size || 0)) ||
      ((b.timeStamp || 0) - (a.timeStamp || 0)));
  }

  // An empty list is NOT a reason to vanish: on HLS sites the manifest only
  // reaches the sniffer once playback starts. Stay put in a loading state —
  // ODM_MEDIA_REFRESH upgrades us as soon as a stream arrives.
  function render(items) {
    if (!visible || !host) return;
    const p = items[0];
    if (!p) {
      if (!feedbackActive) lblEl.textContent = 'Searching for stream…';
      btnEl.disabled = true;
      barEl.classList.add('single');
      listEl.hidden = true;
      reposition();
      return;
    }
    if (!feedbackActive) lblEl.textContent = 'Download ' + shortLabel(p);
    btnEl.disabled = !canDownload(p);
    // A yt-dlp-routed video (YouTube, Vimeo) is one entry but many choices,
    // so the dropdown has to open even when it is the only thing on the page.
    let extra = 0;
    if (p.kind === 'youtube' || p.kind === 'vimeo') {
      ensureYtHeights();
      extra = (ytHeights.get(location.href) || []).length;
    }
    barEl.classList.toggle('single', items.length + extra < 2);
    if (items.length + extra > 1) renderList(items); else listEl.hidden = true;
    reposition();
  }

  // One row: `label` is the left badge, `meta` the description, `tag` the
  // greyed note. `onClick` null makes the row inert (an entry we can name but
  // not hand over).
  function addRow(label, meta, tag, onClick) {
    const row = document.createElement('div');
    row.className = 'row' + (onClick ? '' : ' off');
    const ext = document.createElement('span');
    ext.className = 'ext';
    ext.textContent = label;
    const m = document.createElement('span');
    m.className = 'meta';
    m.textContent = meta;
    row.append(ext, m);
    if (tag) {
      const t = document.createElement('span');
      t.className = 'tag';
      t.textContent = tag;
      row.append(t);
    }
    if (onClick) row.addEventListener('click', onClick);
    listEl.append(row);
    return row;
  }

  function renderList(items) {
    listEl.innerHTML = '';
    for (const it of items) {
      // YouTube & Vimeo: one row for "best", then one per quality the video
      // really has, highest first. The list comes from the app, so it never
      // offers a 4K rung for a video that was uploaded at 720p.
      if (it.kind === 'youtube' || it.kind === 'vimeo') {
        const tag = it.kind === 'youtube' ? 'YT' : 'Vimeo';
        addRow(tag, 'best quality · video + audio', null, () => download(it));
        for (const h of (ytHeights.get(location.href) || []))
          addRow(h + 'p', 'video + audio', null, () => download(it, h));
        continue;
      }
      const row = document.createElement('div');
      const dl = canDownload(it);
      row.className = 'row' + (dl ? '' : ' off');
      const ext = document.createElement('span');
      ext.className = 'ext';
      ext.textContent = KIND_LABEL[it.kind] || (it.ext || '?').slice(0, 5);
      const meta = document.createElement('span');
      meta.className = 'meta';
      if (it.kind === 'hls') {
        // Playlist byte size is meaningless; say what the user really gets.
        // "video + audio" only when the manifest was VERIFIED as a master.
        meta.textContent = it.master
          ? (it.res ? it.res + ' · ' : '') + 'video + audio'
          : 'stream';
      } else if (it.kind === 'dash' && it.paired) {
        // Size is the sum of both rungs, measured by HEAD in the worker.
        meta.textContent = (it.size ? fmtSize(it.size) + ' · ' : '') + 'video + audio';
      } else if (it.kind === 'dash' && it.videoOnly) {
        meta.textContent = (it.size ? fmtSize(it.size) + ' · ' : '') + 'video only (silent)';
      } else if (it.kind === 'dash' && it.isMpd) {
        meta.textContent = (it.res ? it.res + ' · ' : '') + 'video + audio';
      } else {
        meta.textContent = it.size ? fmtSize(it.size) : (dl ? 'size unknown' : '');
      }
      row.append(ext, meta);
      // CMAF track files download fine but are incomplete — say so.
      let tag = null;
      if (it.kind === 'dash') {
        if (it.drm) tag = 'DRM protected';
        else if (it.live) tag = 'live stream';
        else if (!it.paired && !it.videoOnly && !it.isMpd) tag = KIND_TAGS.dash;
      } else {
        tag = KIND_TAGS[it.kind];
      }
      if (!tag && it.trackOf)
        tag = it.trackOf === 'audio' ? 'audio only' : 'video only (silent)';
      if (tag) {
        const t = document.createElement('span');
        t.className = 'tag';
        t.textContent = tag;
        row.append(t);
      }
      if (dl) row.addEventListener('click', () => download(it));
      listEl.append(row);
    }
  }

  // ---- download hand-off ----------------------------------------------------
  // `height` is the quality picked from the YouTube menu (0 = best).
  async function download(it, height) {
    setFeedback(null);
    let ok = false;
    try {
      const resp = await chrome.runtime.sendMessage({
        t: 'ODM_MEDIA_DOWNLOAD',
        url: it.url,
        height: height || 0,
        audioUrl: it.audioUrl || '',   // paired DASH: muxed in by the app
        videoOnly: !!it.videoOnly,
        ext: it.ext,
        kind: it.kind,
        title: titleForVideo(activeVideo),
        // Read here, at click time, and never in the worker: YouTube is a
        // single-page app, so the URL the background remembers for this frame
        // can still be the page the user arrived from — which is how a watch
        // page was handed over as "https://www.youtube.com/".
        pageUrl: location.href
      });
      ok = !!(resp && resp.ok);
    } catch (e) { ok = false; }
    setFeedback(ok ? 'ok' : 'err');
    if (ok) listEl.hidden = true;
  }

  function setFeedback(kind) {
    clearTimeout(feedbackTimer);
    barEl.classList.remove('ok', 'err');
    feedbackActive = true;
    if (!kind) { lblEl.textContent = 'Download…'; return; }
    if (kind === 'ok') {
      barEl.classList.add('ok');
      lblEl.textContent = '✓ Sent to ODM';
    } else {
      barEl.classList.add('err');
      lblEl.textContent = 'ODM is not running!';
    }
    feedbackTimer = setTimeout(() => {
      feedbackActive = false;
      if (barEl) barEl.classList.remove('ok', 'err');
      if (visible) render(itemsCache);
    }, 2200);
  }

  // ---- small helpers --------------------------------------------------------
  function fmtSize(b) {
    if (!b) return '';
    const u = ['B', 'KB', 'MB', 'GB'];
    let i = 0, n = b;
    while (n >= 1024 && i < u.length - 1) { n /= 1024; i++; }
    return (n >= 100 ? Math.round(n) : n.toFixed(1)) + ' ' + u[i];
  }

  function shortLabel(it) {
    // HLS: never show a byte count — it would be the PLAYLIST's size (447 B),
    // not the video's. Resolution is the honest, useful bit of info.
    if (it.kind === 'hls')
      return '(HLS' + (it.res ? ' · ' + it.res : '') + ')';
    if (it.kind === 'dash' && it.isMpd)
      return '(DASH' + (it.res ? ' · ' + it.res : '') + ')';
    // Same reasoning: the byte count of one sniffed googlevideo chunk says
    // nothing about the video the app is going to fetch.
    if (it.kind === 'youtube') return '(YouTube)';
    if (it.kind === 'vimeo') return '(Vimeo)';
    let s = '(' + (KIND_LABEL[it.kind] || (it.ext || 'video').toUpperCase());
    if (it.size) s += ' · ' + fmtSize(it.size);
    return s + ')';
  }

  function extOf(u) {
    try {
      const p = new URL(u).pathname;
      const i = p.lastIndexOf('.');
      return i >= 0 ? p.slice(i + 1).toLowerCase().replace(/[^a-z0-9].*$/, '') : '';
    } catch (e) { return ''; }
  }

  // ---- event wiring -----------------------------------------------------------
  // Pointer tracking by rect (not mouseover on <video>) because most players
  // cover the element with a controls overlay — the video never gets events.
  document.addEventListener('mousemove', e => {
    const now = Date.now();
    if (now - lastMoveCheck < 150) return;
    lastMoveCheck = now;
    if (!captureEnabled) return;
    if (host && e.target === host) return;              // pointer over our panel
    const v = videoAtPoint(e.clientX, e.clientY);
    if (v) {
      if (v !== activeVideo) showFor(v);
      clearTimeout(hideTimer);
    } else if (visible) {
      scheduleHide();
    }
  }, true);

  document.addEventListener('play', e => {
    // Light-DOM videos only — shadow videos are covered by hookPlay().
    if (!captureEnabled) return;
    if (e.target && e.target.tagName === 'VIDEO') {
      const r = e.target.getBoundingClientRect();
      if (r.width >= MIN_W && r.height >= MIN_H) showFor(e.target);
    }
  }, true);

  // scroll doesn't bubble, but capture-phase on document still sees it.
  // Coalesce into rAF so scrolling doesn't force synchronous layout every pixel.
  document.addEventListener('scroll', scheduleReposition, { passive: true, capture: true });
  window.addEventListener('resize', scheduleReposition, { passive: true });
  document.addEventListener('fullscreenchange', hide);
  document.addEventListener('webkitfullscreenchange', hide);

  // Close the quality/stream dropdown when clicking outside the panel.
  document.addEventListener('mousedown', e => {
    if (visible && listEl && !listEl.hidden && host && e.target !== host) {
      listEl.hidden = true;
    }
  }, true);

  let lastHref = location.href;
  function checkSpaNav() {
    if (window !== window.top || location.href === lastHref) return;
    lastHref = location.href;
    hide();
    // Keep blobUrls / blobAssets (already FIFO-capped at MAX_BLOBS and keyed
    // by unique blob: UUIDs) so MSE players reused across SPA transitions
    // stay bound with zero async gap, and still sync with the probe.
    askProbe();
    try {
      chrome.runtime.sendMessage({ t: 'ODM_MEDIA_SPA_NAV' },
        () => chrome.runtime.lastError);
    } catch (e) { /* extension context invalidated */ }
  }

  if (window === window.top) {
    window.addEventListener('popstate', checkSpaNav);
    window.addEventListener('hashchange', checkSpaNav);
  }

  // One initial shadow scan on foreground load so autoplaying shadow-DOM
  // players (Reddit's <shreddit-player>) get play-hooks immediately.
  if (!document.hidden && captureEnabled) scanShadowVideos(true);

  // Players move/resize without firing scroll or resize (theater mode,
  // sticky players...). Pause polling completely while the tab is hidden or
  // the panel is disabled so background tabs spend zero CPU.
  function startTick() {
    if (repositionTimer) return;
    repositionTimer = setInterval(() => {
      if (document.hidden) return;
      if (visible) reposition();
      else if (captureEnabled && pageHasShadow) scanShadowVideos(false);
      checkSpaNav();
    }, 500);
  }
  function stopTick() {
    if (repositionTimer) { clearInterval(repositionTimer); repositionTimer = 0; }
  }
  if (!document.hidden) startTick();
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) {
      stopTick();
    } else {
      startTick();
      checkSpaNav();
      if (visible) reposition();
      else if (captureEnabled && pageHasShadow) scanShadowVideos(false);
    }
  });

  // Background pushes "new stream found" -> refresh an open panel.
  try {
    chrome.runtime.onMessage.addListener(msg => {
      if (msg && msg.t === 'ODM_MEDIA_REFRESH' && visible) {
        refreshPanelMedia();
      }
    });
  } catch (e) { /* extension context invalidated */ }
})();
