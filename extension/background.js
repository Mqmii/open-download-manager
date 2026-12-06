'use strict';
/**
 * ODM — Download Interceptor + Media Sniffer (service worker, Manifest V3)
 *
 * Flow (file downloads):
 *  1. User starts a download in Chrome (or right-clicks a link -> "Download with ODM").
 *  2. We POST the URL (+ cookies / referrer / User-Agent / suggested filename)
 *     to the ODM desktop app listening on http://127.0.0.1:47923.
 *  3. Only AFTER the app answers {"ok":true} do we cancel Chrome's own
 *     download — so a failed hand-off never loses the user's download.
 *
 * Flow (video sniffer, Phase 1):
 *  1. webRequest observes media responses (mp4/webm/... + HLS/DASH manifests).
 *  2. Findings are kept per-tab (persisted in chrome.storage.session so the
 *     list survives service-worker restarts) and shown as a badge.
 *  3. The content script's floating "Download" panel asks for the tab's media
 *     list and hands the chosen URL to the desktop app via sendToOdm().
 */

const ODM_BASE  = 'http://127.0.0.1:47923';
const PING_URL  = ODM_BASE + '/ping';
const ADD_URL   = ODM_BASE + '/add';
const YTFMT_URL = ODM_BASE + '/ytformats';
const PING_ALARM = 'odm-ping';

// ---------------------------------------------------------------------------
// In-memory state (service workers are killed after ~30s idle, so anything
// read in a synchronous event gate — like captureEnabled — must be cached in
// memory and kept in sync via storage.onChanged).
// ---------------------------------------------------------------------------
let token = null;
let connected = false;
let captureEnabled = true;
let disabledCaptureSites = [];
let disabledVideoSites = [];
let stateLoaded = false;

function fetchWithTimeout(url, opts, timeoutMs) {
  const ctrl = new AbortController();
  const id = setTimeout(() => ctrl.abort(), timeoutMs);
  const merged = Object.assign({}, opts, { signal: ctrl.signal });
  return fetch(url, merged).finally(() => clearTimeout(id));
}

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
  const host = siteHost(urlOrHost);
  if (!host) return false;
  for (const raw of list) {
    const d = siteHost(raw);
    if (d && (host === d || host.endsWith('.' + d))) return true;
  }
  return false;
}

function isCaptureAllowedFor(urls) {
  if (!captureEnabled) return false;
  if (!disabledCaptureSites.length) return true;
  for (const u of urls) {
    if (u && isSiteDisabled(u, disabledCaptureSites)) return false;
  }
  return true;
}

async function loadState() {
  const data = await chrome.storage.local.get({
    odmToken: null,
    captureEnabled: true,
    disabledCaptureSites: [],
    disabledVideoSites: []
  });
  token = data.odmToken;
  captureEnabled = !!data.captureEnabled;
  disabledCaptureSites = Array.isArray(data.disabledCaptureSites) ? data.disabledCaptureSites : [];
  disabledVideoSites = Array.isArray(data.disabledVideoSites) ? data.disabledVideoSites : [];
  stateLoaded = true;
}

const stateReady = loadState();

chrome.storage.onChanged.addListener((changes, area) => {
  if (area !== 'local') return;
  if (changes.captureEnabled) captureEnabled = !!changes.captureEnabled.newValue;
  if (changes.disabledCaptureSites) {
    disabledCaptureSites = Array.isArray(changes.disabledCaptureSites.newValue)
      ? changes.disabledCaptureSites.newValue : [];
  }
  if (changes.disabledVideoSites) {
    disabledVideoSites = Array.isArray(changes.disabledVideoSites.newValue)
      ? changes.disabledVideoSites.newValue : [];
  }
  if (changes.odmToken)       token = changes.odmToken.newValue;
});

function isNewerVersion(candidate, current) {
  const parse = v => {
    const s = String(v || '').replace(/^v/i, '').trim();
    if (!/^\d+(?:\.\d+)*$/.test(s)) return null;
    return s.split('.').map(n => parseInt(n, 10));
  };
  const a = parse(candidate);
  const b = parse(current);
  if (!a || !b) return false;
  const len = Math.max(a.length, b.length);
  for (let i = 0; i < len; i++) {
    const x = i < a.length ? a[i] : 0;
    const y = i < b.length ? b[i] : 0;
    if (x !== y) return x > y;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Ping / token handshake
// ---------------------------------------------------------------------------
async function ping() {
  try {
    const r = await fetchWithTimeout(PING_URL, { cache: 'no-store' }, 1500);
    if (!r.ok) throw new Error('http ' + r.status);
    const j = await r.json();
    if (j && j.token) {
      token = j.token;
      await chrome.storage.local.set({ odmToken: token });
    }
    connected = true;
    // After an in-app ODM update, the bundled extension/ folder on disk is
    // already replaced. If Chrome is still running an older unpacked copy,
    // reload once so Chrome picks up the updated scripts automatically.
    // Guarded by lastAutoReloadForVersion so an extension loaded from a
    // different folder never enters a reload loop.
    if (j && j.extensionVersion && typeof chrome.runtime.getManifest === 'function') {
      const myVer = (chrome.runtime.getManifest() || {}).version || '';
      if (isNewerVersion(j.extensionVersion, myVer)) {
        const stored = await chrome.storage.local.get({ lastAutoReloadForVersion: '' });
        if (stored.lastAutoReloadForVersion !== j.extensionVersion) {
          await chrome.storage.local.set({ lastAutoReloadForVersion: j.extensionVersion });
          if (typeof chrome.runtime.reload === 'function') chrome.runtime.reload();
        }
      }
    }
  } catch (e) {
    connected = false;
  }
  return connected;
}

function ensurePingAlarm() {
  try {
    chrome.alarms.get(PING_ALARM, existing => {
      void chrome.runtime.lastError;
      if (!existing) chrome.alarms.create(PING_ALARM, { periodInMinutes: 1 });
    });
  } catch (e) {}
}

// Keep the connection state fresh without resetting the alarm on every SW wake.
ensurePingAlarm();
chrome.alarms.onAlarm.addListener(alarm => {
  if (alarm.name === PING_ALARM) ping();
});
chrome.runtime.onStartup.addListener(() => {
  ensurePingAlarm();
  createMenus();
  ping();
});
chrome.runtime.onInstalled.addListener(async () => {
  await stateReady;
  ensurePingAlarm();
  createMenus();
  await ping();
});

// Cold start of the service worker.
stateReady.then(ping);

// ---------------------------------------------------------------------------
// Context menu: "Download with ODM" on links / media / pages
// ---------------------------------------------------------------------------
function createMenus() {
  chrome.contextMenus.removeAll(() => {
    void chrome.runtime.lastError;
    chrome.contextMenus.create({
      id: 'odm-download',
      title: 'Download with ODM',
      contexts: ['link', 'video', 'audio', 'page']
    }, () => { void chrome.runtime.lastError; });
  });
}

chrome.contextMenus.onClicked.addListener(async (info, tab) => {
  if (info.menuItemId !== 'odm-download') return;
  const url = info.linkUrl || info.srcUrl || info.pageUrl || '';
  if (!/^https?:\/\//i.test(url)) {
    notify('ODM', 'This link type is not supported (http/https only).');
    return;
  }
  const referrer = info.pageUrl || (tab && tab.url) || '';
  // YouTube / Vimeo watch pages resolve through yt-dlp on the native side;
  // omit filename so the app names the file after the video title instead of "watch".
  const payload = (isYouTubeVideoUrl(url) || isVimeoVideoUrl(url))
    ? { url, type: 'ytdlp', referrer: url }
    : { url, filename: filenameFromUrl(url), referrer };
  const ok = await sendToOdm(payload);
  if (!ok) {
    notify('ODM is not running',
           'Could not hand off the download. Please start the ODM app first.');
  }
});

// ---------------------------------------------------------------------------
// Download interception
// ---------------------------------------------------------------------------
// onDeterminingFilename fires BEFORE Chrome writes anything to disk, which
// makes it the correct interception point. Returning true holds Chrome's file
// creation while we await MV3 cold-start state and hand off to localhost so
// disabled sites are never hijacked on a cold wake and small files don't race.
chrome.downloads.onDeterminingFilename.addListener((item, suggest) => {
  if (item.byExtId === chrome.runtime.id) return false;  // loop prevention
  const url = item.finalUrl || item.url || '';
  if (!/^https?:\/\//i.test(url)) return false;          // skip blob:, data:, file:
  // Fast synchronous bail-out when state is already warm and capture is off.
  if (stateLoaded) {
    if (!captureEnabled) return false;
    if (!isCaptureAllowedFor([item.referrer, item.url, item.finalUrl])) return false;
  }
  takeOver(item, url, suggest);
  return true;
});

async function takeOver(item, url, suggest) {
  let suggested = false;
  const releaseToChrome = () => {
    if (suggested) return;
    suggested = true;
    try { if (typeof suggest === 'function') suggest(); } catch (e) {}
  };

  try {
    await stateReady;
    if (!captureEnabled) { releaseToChrome(); return; }
    if (!isCaptureAllowedFor([item.referrer, item.url, item.finalUrl])) {
      releaseToChrome();
      return;
    }
    if (!item.referrer && disabledCaptureSites.length) {
      try {
        const [tab] = await chrome.tabs.query({ active: true, lastFocusedWindow: true });
        if (tab && tab.url && isSiteDisabled(tab.url, disabledCaptureSites)) {
          releaseToChrome();
          return;
        }
      } catch (e) {}
    }

    const ok = await sendToOdm({
      url,
      filename: baseName(item.filename || '') || filenameFromUrl(url),
      referrer: item.referrer || ''
    });

    if (!ok) {
      // App not reachable: Chrome keeps downloading — no data loss.
      releaseToChrome();
      notify('ODM is not running',
             'Could not take over the download; Chrome keeps downloading. ' +
             'Start the ODM app to enable takeover.');
      return;
    }

    // Hand-off accepted — cancel Chrome's download before any bytes hit disk.
    suggested = true;
    try { await chrome.downloads.cancel(item.id); } catch (e) {}
    try { await chrome.downloads.removeFile(item.id); } catch (e) {}
    try { await chrome.downloads.erase({ id: item.id }); } catch (e) {}
  } catch (e) {
    releaseToChrome();
  }
}

// ---------------------------------------------------------------------------
// Bridge communication
// ---------------------------------------------------------------------------
async function sendToOdm(payload) {
  await stateReady;
  if (!connected || !token) await ping();
  if (!connected || !token) return false;

  // One POST attempt; on 401 the app restarted with a new token -> refresh
  // once and retry.
  for (let attempt = 0; attempt < 2; ++attempt) {
    try {
      if (!payload.cookies) {
        const jar = await cookieContext(payload.url);
        payload.cookies   = jar.header;
        payload.cookieJar = jar.jar;
      }
      if (!payload.userAgent) payload.userAgent = navigator.userAgent;
      const r = await fetchWithTimeout(ADD_URL, {
        method: 'POST',
        headers: {
          'Content-Type': 'application/json',
          'X-ODM-Token': token
        },
        body: JSON.stringify(payload)
      }, 2500);
      if (r.ok) return true;
      if (r.status === 401 && attempt === 0) {
        token = null;
        await ping();           // fetch the fresh token, then loop retries
        continue;
      }
      return false;
    } catch (e) {
      connected = false;
      return false;
    }
  }
  return false;
}

// Quality menu for one video. The app answers this by running yt-dlp, which
// costs a second or two, so the answer is cached per video URL and concurrent
// requests for the same URL share one in-flight promise.
const ytFormatCache = new Map();
const ytFormatInFlight = new Map();

async function ytHeights(url) {
  if (ytFormatCache.has(url)) return ytFormatCache.get(url);
  if (ytFormatInFlight.has(url)) return ytFormatInFlight.get(url);

  const pending = (async () => {
    await stateReady;
    if (!connected || !token) await ping();
    if (!connected || !token) return [];
    for (let attempt = 0; attempt < 2; ++attempt) {
      try {
        const r = await fetchWithTimeout(YTFMT_URL, {
          method: 'POST',
          headers: { 'Content-Type': 'application/json', 'X-ODM-Token': token },
          body: JSON.stringify({ url })
        }, 15000);
        if (r.status === 401 && attempt === 0) {
          token = null;
          await ping();
          if (!connected || !token) return [];
          continue;
        }
        if (!r.ok) return [];
        const j = await r.json();
        const heights = Array.isArray(j.heights) ? j.heights : [];
        // Only cache non-empty results so a transient 503 or offline app does
        // not lock out the quality menu for the rest of the session.
        if (heights.length) {
          ytFormatCache.set(url, heights);
          if (ytFormatCache.size > 32) ytFormatCache.delete(ytFormatCache.keys().next().value);
        }
        return heights;
      } catch (e) {
        return [];
      }
    }
    return [];
  })();

  ytFormatInFlight.set(url, pending);
  try {
    return await pending;
  } finally {
    ytFormatInFlight.delete(url);
  }
}

// The app needs the cookies for `url`, but it also needs to know WHICH HOST
// each one belongs to. A flat "Cookie:" header cannot say that, and the app
// sends whatever it is given to every host a redirect leads to — so a download
// that hops from the site to somewhere else hands over the session cookie.
// Chrome knows every cookie's real scope, so send that too: one Netscape
// cookie-file line each, which is the format the app's HTTP layer reads.
//   domain <TAB> subdomains <TAB> path <TAB> secure <TAB> expiry <TAB> name <TAB> value
async function cookieContext(url) {
  try {
    const cookies = await chrome.cookies.getAll({ url });
    const header = cookies.map(c => c.name + '=' + c.value).join('; ');
    const lines = [];
    for (const c of cookies) {
      // A tab or newline inside a name/value would split the line and
      // redefine the cookies after it. RFC 6265 forbids both.
      if (/[\t\r\n]/.test(c.name) || /[\t\r\n]/.test(c.value)) continue;
      const tail = !c.hostOnly;
      let domain = c.domain || '';
      if (tail && domain[0] !== '.') domain = '.' + domain;
      // 0 = session cookie: it lives as long as the transfer does.
      const exp = (c.session || !c.expirationDate)
        ? 0 : Math.floor(c.expirationDate);
      lines.push([
        domain, tail ? 'TRUE' : 'FALSE', c.path || '/',
        c.secure ? 'TRUE' : 'FALSE', String(exp), c.name, c.value
      ].join('\t'));
    }
    return { header, jar: lines.join('\n') };
  } catch (e) {
    return { header: '', jar: '' };
  }
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
function filenameFromUrl(u) {
  try {
    const path = new URL(u).pathname;
    const base = path.substring(path.lastIndexOf('/') + 1);
    return decodeURIComponent(base) || 'download.bin';
  } catch (e) {
    return 'download.bin';
  }
}

function baseName(p) {
  if (!p) return '';
  p = String(p).replace(/\\/g, '/');
  return p.substring(p.lastIndexOf('/') + 1);
}

function notify(title, message) {
  try {
    chrome.notifications.create({
      type: 'basic',
      iconUrl: 'icons/icon128.png',
      title,
      message
    });
  } catch (e) { /* notifications permission missing or suppressed */ }
}

// ===========================================================================
// MEDIA SNIFFER (Phase 1)
// ---------------------------------------------------------------------------
// Observes every response via webRequest (non-blocking — the only mode MV3
// allows) and classifies media by extension + MIME. Segments (.ts/.m4s,
// video/mp2t) are HLS/DASH noise and skipped; only whole files and manifests
// are listed. HLS/DASH/YouTube entries are DETECTED (shown disabled in the
// panel as "coming soon") but only progressive video/audio is handed to the app —
// stream engines land in Phase 2/3.
// ===========================================================================

const MEDIA_PREFIX = 'media_';          // storage.session key prefix per tab
const MAX_MEDIA_PER_TAB = 100;

const VIDEO_EXT = new Set(
  ['mp4', 'webm', 'mkv', 'flv', 'avi', 'mov', 'm4v', '3gp', 'mpg', 'mpeg', 'wmv']);
const AUDIO_EXT = new Set(
  ['mp3', 'm4a', 'aac', 'ogg', 'oga', 'opus', 'wav', 'flac', 'wma']);
const SKIP_EXT = new Set(
  ['ts', 'm2ts', 'm4s', 'cmfv', 'cmfa', 'fmp4']);   // HLS/DASH segment noise

// tabId -> Map(dedupeKey -> MediaItem). chrome.storage.session is the source
// of truth across service-worker restarts; this is the hot cache.
const mediaCache = new Map();
const persistTimers = new Map();
const notifyTimers = new Map();
// tabId -> Map(stem -> 'video'|'audio'): track names harvested from enriched
// HLS masters, used to label raw CMAF track files (see enrichHls).
const trackStems = new Map();
// tabId -> Set(origin+dir of enriched masters): CMAF CDNs (v.redd.it & co.)
// keep ALL track files beside the master — same-directory progressive media
// is a track even when the master doesn't list its stem (preview streams).
const trackDirs = new Map();
// tabId -> Set(url prefixes of .mpd manifests): DASH players that name fMP4
// chunks .m4v/.m4a/.mp4 under the manifest's directory otherwise flood the tab
// list with hundreds of 4-second segments and evict the .mpd itself.
const mpdPrefixes = new Map();

function isMpdSegment(tabId, url) {
  const prefixes = mpdPrefixes.get(tabId);
  if (!prefixes || !prefixes.size) return false;
  for (const p of prefixes) {
    if (url.startsWith(p)) return true;
  }
  return false;
}

function registerMpdPrefix(tabId, prefix) {
  if (!prefix) return;
  let set = mpdPrefixes.get(tabId);
  if (!set) { set = new Set(); mpdPrefixes.set(tabId, set); }
  set.add(prefix);
  const m = mediaCache.get(tabId);
  if (!m) return;
  let removed = false;
  for (const [k, it] of m) {
    if ((it.kind === 'video' || it.kind === 'audio') && it.url.startsWith(prefix)) {
      m.delete(k);
      removed = true;
    }
  }
  if (removed) {
    updateBadge(tabId);
    notifyTabMedia(tabId);
    persistTabMedia(tabId);
  }
}

// Origin + path up to the last '/' ("https://v.redd.it/abc/").
function urlDir(u) {
  try {
    const x = new URL(u);
    return x.origin + x.pathname.substring(0, x.pathname.lastIndexOf('/') + 1);
  } catch (e) {
    return '';
  }
}

// 'video' | 'audio' | undefined for a progressive item, per the tab's masters.
function trackTypeOf(tabId, url) {
  const stems = trackStems.get(tabId);
  const stem = urlStem(url);
  const byStem = stems && stems.get(stem);
  if (byStem) return byStem;
  const dirs = trackDirs.get(tabId);
  if (dirs && dirs.has(urlDir(url)))
    return /audio/i.test(stem) ? 'audio' : 'video';
  return undefined;
}

function extOfUrl(u) {
  try {
    const p = new URL(u).pathname;
    const i = p.lastIndexOf('.');
    if (i < 0) return '';
    return p.slice(i + 1).toLowerCase().replace(/[^a-z0-9].*$/, '');
  } catch (e) {
    return '';
  }
}

// Basename without extension ("…/CMAF_720.mp4" and "CMAF_720.m3u8" share the
// stem "CMAF_720" — that is how a track file is tied to its master).
function urlStem(u) {
  try {
    const p = new URL(u, 'https://x/').pathname;
    const base = p.substring(p.lastIndexOf('/') + 1);
    const dot = base.lastIndexOf('.');
    return dot > 0 ? base.slice(0, dot) : base;
  } catch (e) {
    return '';
  }
}

function headerValue(headers, name) {
  if (!headers) return '';
  const n = name.toLowerCase();
  for (const h of headers) {
    if (h.name && h.name.toLowerCase() === n) return h.value || '';
  }
  return '';
}

// Meta's CDNs stream DASH as ordinary .mp4 files: one file per quality rung
// plus a separate audio-only one, fetched with ?bytestart=&byteend= instead of
// Range headers and served as video/mp4. None of the generic rules below can
// tell those apart from a whole file, so one Instagram reel showed up as ten
// "MP4"s and downloading any of them produced a silent, fragmented VP9 file
// that players reject (verified: ftyp brands `dash vp09 cmfc`, one video trak,
// zero audio traks).
//
// The `efg` param carries base64 JSON describing the rung:
//   vencode_tag   "...dash_r2evevp9-..._q90" (video) | "...dash_..._audio"
//   xpv_asset_id  shared by every rung of the SAME video — the key that pairs
//                 a video rung with its audio track.
//
// Host-gated on purpose: no URL outside Meta's CDNs can reach this path, so
// HLS/CMAF handling for Reddit and streaming sites is untouched. Progressive
// files on the same CDNs (no range params, no dash_ tag) still classify as
// plain video below.
function fbDashInfo(url, parsedUrl) {
  try {
    const u = parsedUrl ? new URL(parsedUrl.href) : new URL(url);
    if (!/(^|\.)(fbcdn\.net|cdninstagram\.com)$/.test(u.hostname)) return null;
    let tag = '', assetId = '', bitrate = 0, dur = 0;
    const efg = u.searchParams.get('efg');
    if (efg) {
      const b64 = efg.replace(/-/g, '+').replace(/_/g, '/');
      const j = JSON.parse(atob(b64));
      tag = String(j.vencode_tag || '');
      assetId = String(j.xpv_asset_id || '');
      bitrate = Number(j.bitrate) || 0;
      dur = Number(j.duration_s) || 0;
    }
    const ranged = u.searchParams.has('bytestart') || u.searchParams.has('byteend');
    if (!ranged && !/(^|\.)dash_/.test(tag)) return null;   // whole file
    // The player asks for slices via ?bytestart=&byteend=; without them the
    // same URL serves the whole representation, which is what we download.
    u.searchParams.delete('bytestart');
    u.searchParams.delete('byteend');
    return {
      assetId, tag,
      audio: /audio/.test(tag),
      bitrate: bitrate,
      dur: dur,
      clean: u.toString()
    };
  } catch (e) {
    return null;
  }
}

// True for the vimeocdn URLs of Vimeo's adaptive pipeline: the proprietary
// playlist.json manifest the MSE player drives (/v2/playlist/), its CMAF
// segments (/v2/remux/) and the older skyfire .mpd. None of them names a
// file ODM could fetch — the page is handed to yt-dlp instead — so this only
// ever marks THAT this tab is playing Vimeo. Progressive .mp4 and .m3u8 on
// the same CDN deliberately do NOT match: our own engines download those
// directly, which beats a yt-dlp detour.
function isVimeoStreamUrl(url, parsedUrl) {
  let u = parsedUrl;
  if (!u) {
    try { u = new URL(url); } catch (e) { return false; }
  }
  if (!/(^|\.)vimeocdn\.com$/i.test(u.hostname)) return false;
  const p = u.pathname;
  // Adaptive segments live under /v2/remux/ or /v2/drm/.../remux/.
  return p.includes('/v2/playlist/') || p.includes('/remux/') ||
         p.endsWith('.mpd');
}

// Returns {kind, ext} for a media response, or null when not list-worthy.
function classifyMedia(url, mime) {
  mime = (mime || '').toLowerCase();
  // Fast reject common non-media subresources before allocating a URL object.
  if (mime) {
    const semi = mime.indexOf(';');
    const baseMime = semi >= 0 ? mime.slice(0, semi).trim() : mime.trim();
    if (baseMime.startsWith('text/') || baseMime.startsWith('image/') ||
        baseMime.startsWith('font/') ||
        baseMime === 'application/javascript' ||
        baseMime === 'application/x-javascript' ||
        baseMime === 'application/ecmascript' ||
        (baseMime === 'application/json' && !url.includes('vimeocdn.com'))) {
      return null;
    }
  }
  let u = null, host = '', path = '', ext = '';
  try {
    u = new URL(url);
    host = u.hostname;
    path = u.pathname;
    const dot = path.lastIndexOf('.');
    if (dot >= 0) ext = path.slice(dot + 1).toLowerCase().replace(/[^a-z0-9].*$/, '');
  } catch (e) { /* leave empty */ }

  if (ext === 'm3u8' || mime.includes('mpegurl'))
    return { kind: 'hls', ext: ext || 'm3u8' };
  // Checked before the generic .mpd rule: a Vimeo manifest is nothing the
  // app can fetch, and 'dash' used to park it on "coming soon" forever.
  if (isVimeoStreamUrl(url, u))
    return { kind: 'vimeo', ext: 'mp4' };
  if (ext === 'mpd' || mime.includes('dash+xml'))
    return { kind: 'dash', ext: ext || 'mpd' };
  if (host.endsWith('fbcdn.net') || host.endsWith('cdninstagram.com')) {
    if (fbDashInfo(url, u)) return { kind: 'dash', ext: 'mp4' };
  }
  if (host.includes('googlevideo.') && path.startsWith('/videoplayback'))
    return { kind: 'youtube', ext: 'mp4' };
  // YouTube's static /s/ tree holds UI sound effects (voice-search beeps),
  // never user media — skip them so watch pages don't show 4 stray MP3s.
  if ((host === 'youtube.com' || host.endsWith('.youtube.com')) &&
      path.startsWith('/s/')) {
    return null;
  }
  if (SKIP_EXT.has(ext) || mime === 'video/mp2t') return null;  // segment flood
  if (mime.startsWith('video/') || VIDEO_EXT.has(ext))
    return { kind: 'video', ext: ext || 'mp4' };
  if (mime.startsWith('audio/') || AUDIO_EXT.has(ext))
    return { kind: 'audio', ext: ext || 'mp3' };
  return null;
}

// Dedupe key: YouTube appends ?range= to every chunk — strip volatile params
// so one stream stays one entry (the cleaned URL is also the downloadable one).
function mediaKey(url, kind) {
  if (kind === 'dash') {
    // Collapse every quality rung (and the audio track) of one Meta video into
    // a single entry instead of listing ten of them.
    const info = fbDashInfo(url);
    if (info && info.assetId) return 'fbdash:' + info.assetId;
  }
  if (kind === 'youtube') {
    // One entry per VIDEO, not per track: googlevideo serves the video and
    // the audio rung from different itags of the same `id`, and listing both
    // would offer the user a silent file next to a soundless-looking one.
    // Nothing of the URL is kept — the app re-resolves the watch page — so
    // the id alone is the whole identity.
    try {
      const id = new URL(url).searchParams.get('id');
      if (id) return 'yt:' + id;
    } catch (e) { /* fall through */ }
  }
  if (kind === 'vimeo') {
    // One entry per CLIP: the clip GUID sits in the path of every manifest
    // and segment the player fetches, so the pre-roll burst folds into a
    // single entry. (The old skyfire CDN has no GUID in its paths — there the
    // entry collapses per tab, and vimeo.com pages play one clip at a time.)
    const m = url.match(/\/([0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12})\//i);
    return 'vimeo:' + (m ? m[1].toLowerCase() : 'stream');
  }
  return url;
}

function addMedia(tabId, item) {
  if ((item.kind === 'video' || item.kind === 'audio') && isMpdSegment(tabId, item.url)) {
    return;
  }
  let m = mediaCache.get(tabId);
  if (!m) {
    m = new Map();
    mediaCache.set(tabId, m);
  }
  const key = mediaKey(item.url, item.kind);
  if (item.kind === 'youtube' || item.kind === 'vimeo') {
    // What the sniffer saw for these is signed, throttled and short-lived (a
    // googlevideo rung, a vimeocdn playlist); the app never uses it. The
    // entry exists only to say "this tab is playing that site's video" — the
    // page URL is what gets handed over.
    item.size = 0;
    item.url = key;
  }
  const prev = m.get(key);
  // Every rung of a Meta video shares one key, so each sighting folds into the
  // same entry. The raw URL must be read BEFORE mergeMetaDashRung rewrites
  // item.url to the chosen video rung.
  const rungUrl = item.url;
  if (item.kind === 'dash') {
    item.size = 0;              // a rung response or manifest length lies
    if (fbDashInfo(rungUrl)) {
      const changed = mergeMetaDashRung(prev || item, rungUrl);
      if (prev && changed) enrichMetaDash(tabId, prev);
    } else {
      item.isMpd = true;
    }
  }
  if (prev) {
    prev.size = Math.max(prev.size || 0, item.size || 0);
    prev.timeStamp = item.timeStamp;
    if (prev.prevNav) {
      delete prev.prevNav;
      updateBadge(tabId);
      notifyTabMedia(tabId);
    }
  } else {
    // A CMAF track file of an already-enriched master? Stamp it right away.
    if (item.kind === 'video' || item.kind === 'audio') {
      const t = trackTypeOf(tabId, item.url);
      if (t) item.trackOf = t;
    }
    m.set(key, item);
    if (m.size > MAX_MEDIA_PER_TAB) {
      let oldestKey = null, oldest = Infinity;
      for (const [k, v] of m) {
        if (v.timeStamp < oldest) { oldest = v.timeStamp; oldestKey = k; }
      }
      if (oldestKey) m.delete(oldestKey);
    }
    if (item.kind === 'hls') enrichHls(tabId, item);
    if (item.kind === 'dash') {
      if (item.isMpd) {
        registerMpdPrefix(tabId, urlDir(item.url));
        enrichMpd(tabId, item);
      } else {
        enrichMetaDash(tabId, item);
      }
    }
    updateBadge(tabId);
    notifyTabMedia(tabId);
  }
  persistTabMedia(tabId);
}

// Fold one observed rung into a paired entry: keep the highest-bitrate video
// rung and the audio rung. `src` may be a freshly seen item or an existing
// entry being updated. Returns true when the pairing changed (worth a
// re-measure of the size).
function mergeMetaDashRung(dst, rungUrl) {
  const info = fbDashInfo(rungUrl);
  if (!info) return false;
  let changed = false;
  if (info.audio) {
    if (dst.audioUrl !== info.clean) { dst.audioUrl = info.clean; changed = true; }
  } else if (info.bitrate >= (dst.vbitrate || 0)) {
    if (dst.videoUrl !== info.clean) {
      dst.videoUrl = info.clean;
      dst.vbitrate = info.bitrate;
      changed = true;
    }
  }
  // Clip length, used by the panel to tell WHICH feed video an entry belongs
  // to: a reels page preloads its neighbours, so several unrelated videos are
  // in flight at once and the first one seen is rarely the one on screen.
  if (info.dur) dst.dur = info.dur;
  // Carried to the panel so an entry can be matched against the video element
  // the MSE probe bound to this asset.
  if (info.assetId) dst.asset = info.assetId;
  // The entry downloads as its video rung; the audio rung rides along in the
  // hand-off payload and the desktop app muxes the two.
  if (dst.videoUrl) dst.url = dst.videoUrl;
  dst.paired = !!(dst.videoUrl && dst.audioUrl);
  if (dst.paired && dst.videoOnly) delete dst.videoOnly;
  return changed;
}

// The wire never reveals a rung's real size: every response is a slice, so
// Content-Length is the slice's. Ask the CDN for the whole-file sizes once the
// pair is known, so the panel shows what the download will actually cost.
// url -> Promise<bytes>, so each rung is measured exactly once. Without this
// every ABR step to a better rung re-measured the pair, and a scroll through a
// feed turned into a hundred extra HEAD requests.
const rungSize = new Map();
const MAX_RUNG_SIZES = 200;

function sizeOfRung(u) {
  if (!u) return Promise.resolve(0);
  const hit = rungSize.get(u);
  if (hit) return hit;
  const pending = (async () => {
    try {
      const r = await fetchWithTimeout(u, { method: 'HEAD', cache: 'no-store' }, 8000);
      if (!r.ok) {
        rungSize.delete(u);       // transient error: allow retry later
        return 0;
      }
      return Number(r.headers.get('content-length')) || 0;
    } catch (e) {
      rungSize.delete(u);       // transient failure: allow a later retry
      return 0;
    }
  })();
  if (rungSize.size >= MAX_RUNG_SIZES) rungSize.delete(rungSize.keys().next().value);
  rungSize.set(u, pending);
  return pending;
}

// Silent Instagram carousel clips / Live Photos stream ONLY a video rung and
// never request an audio track. Wait briefly for a late audio rung before
// marking the clip videoOnly so normal Reels (whose audio arrives within
// ~100-300ms) still pair video + audio, while silent clips become downloadable.
const META_SILENT_DELAY_MS = 1200;

async function enrichMetaDash(tabId, item) {
  if (!item.paired && !item.videoOnly) {
    if (item.videoUrl && !item.silentTimer) {
      item.silentTimer = true;
      setTimeout(() => {
        item.silentTimer = false;
        const m = mediaCache.get(tabId);
        if (!m) return;
        let live = null;
        for (const it of m.values()) {
          if (it === item || (item.asset && it.asset === item.asset)) { live = it; break; }
        }
        if (!live || live.paired || !live.videoUrl || live.audioUrl) return;
        live.videoOnly = true;
        persistTabMedia(tabId);
        notifyTabMedia(tabId);
        enrichMetaDash(tabId, live);
      }, META_SILENT_DELAY_MS);
    }
    return;
  }
  if (item.sizing) return;
  item.sizing = true;
  const epoch = currentEpoch(tabId);
  try {
    for (;;) {
      const pairKey = item.videoUrl + '|' + (item.audioUrl || '');
      const [v, a] = await Promise.all([
        sizeOfRung(item.videoUrl),
        item.audioUrl ? sizeOfRung(item.audioUrl) : Promise.resolve(0)
      ]);
      if (currentEpoch(tabId) !== epoch) break;
      if (v) {
        item.size = v + a;
        persistTabMedia(tabId);
        notifyTabMedia(tabId);
      }
      // If a higher-bitrate rung or late audio arrived while HEAD was in flight, re-measure once.
      if (pairKey === item.videoUrl + '|' + (item.audioUrl || '')) break;
    }
  } finally {
    item.sizing = false;
  }
}

// ---------------------------------------------------------------------------
// HLS enrichment: a bare m3u8 entry is unusable UX ("HLS · 447 B" is the
// PLAYLIST's size, not the video's!). Fetch the manifest text (tiny; host
// permission <all_urls> bypasses CORS) and derive:
//   master : has #EXT-X-STREAM-INF — the only entry worth offering
//   res    : best variant's height ("720p") for a human label
//   stems  : variant/audio-rendition file stems, so the raw CMAF track
//            files (silent video / audio-only) can be labelled honestly.
// ---------------------------------------------------------------------------
async function enrichHls(tabId, item) {
  if (item.enriched) return;
  item.enriched = true;                 // single attempt per entry
  const epoch = currentEpoch(tabId);
  let body = '';
  try {
    const r = await fetchWithTimeout(item.url, { credentials: 'include' }, 10000);
    if (!r.ok) return;
    body = await r.text();
  } catch (e) { return; }
  if (currentEpoch(tabId) !== epoch) return;

  item.master = body.includes('#EXT-X-STREAM-INF');
  if (item.master) {
    let stems = trackStems.get(tabId);
    if (!stems) { stems = new Map(); trackStems.set(tabId, stems); }
    let dirs = trackDirs.get(tabId);
    if (!dirs) { dirs = new Set(); trackDirs.set(tabId, dirs); }
    const dir = urlDir(item.url);
    if (dir) dirs.add(dir);
    let bestBw = -1, bestH = 0;
    const refDirs = new Set();
    const refStems = new Set();
    const addRef = (rawUri) => {
      if (!rawUri) return;
      const st = urlStem(rawUri);
      if (st && refStems.size < 12) refStems.add(st);
      try {
        const abs = new URL(rawUri, item.url).href;
        const d = urlDir(abs);
        if (d && refDirs.size < 8) refDirs.add(d);
      } catch (e) {}
    };
    const lines = body.split(/\r?\n/);
    for (let i = 0; i < lines.length; i++) {
      const ln = lines[i].trim();
      if (ln.startsWith('#EXT-X-STREAM-INF:')) {
        const bw = +(ln.match(/BANDWIDTH=(\d+)/) || [])[1] || 0;
        // "p" naming uses the SMALLER dimension: a portrait 1080x1920 video
        // is 1080p, not 1920p (Reddit is full of vertical videos).
        const rm = ln.match(/RESOLUTION=(\d+)x(\d+)/);
        const h = rm ? Math.min(+rm[1], +rm[2]) : 0;
        if (bw > bestBw) { bestBw = bw; bestH = h; }
        for (let j = i + 1; j < lines.length; j++) {   // URI line follows
          const u = lines[j].trim();
          if (!u) continue;
          if (u[0] !== '#') {
            stems.set(urlStem(u), 'video');
            addRef(u);
          }
          break;
        }
      } else if (ln.startsWith('#EXT-X-MEDIA:') && ln.includes('TYPE=AUDIO')) {
        const mu = ln.match(/URI="([^"]+)"/);
        if (mu) {
          stems.set(urlStem(mu[1]), 'audio');
          addRef(mu[1]);
        }
      }
    }
    if (refDirs.size) item.refDirs = [...refDirs];
    if (refStems.size) item.refStems = [...refStems];
    if (bestH) item.res = bestH + 'p';
    markTracks(tabId);
  }
  persistTabMedia(tabId);
  notifyTabMedia(tabId);
}

// Inspect a generic MPEG-DASH .mpd manifest so the panel can display the best
// video resolution ("DASH · 1080p") and flag DRM-encrypted or live streams
// honestly instead of letting the user start a doomed download.
async function enrichMpd(tabId, item) {
  if (item.enriched) return;
  item.enriched = true;
  const epoch = currentEpoch(tabId);
  let body = '';
  try {
    const r = await fetchWithTimeout(item.url, { credentials: 'include' }, 10000);
    if (!r.ok) return;
    body = await r.text();
  } catch (e) { return; }
  if (currentEpoch(tabId) !== epoch) return;

  if (/\btype\s*=\s*["']dynamic["']/i.test(body)) item.live = true;

  // Check for DRM (<ContentProtection>) when no clear AdaptationSet is visible.
  const hasCp = /<\s*(?:[\w.-]+:)?ContentProtection\b/i.test(body);
  if (hasCp) {
    // If every AdaptationSet carries ContentProtection, flag the manifest as DRM.
    const asBlocks = body.match(/<\s*(?:[\w.-]+:)?AdaptationSet\b[\s\S]*?<\/\s*(?:[\w.-]+:)?AdaptationSet\s*>/gi) || [];
    const videoAudioBlocks = asBlocks.filter(b =>
      !/\bcontentType\s*=\s*["'](?:text|image)["']/i.test(b) &&
      !/\bmimeType\s*=\s*["'](?:text|image|application)\//i.test(b));
    if (!videoAudioBlocks.length ||
        videoAudioBlocks.every(b => /<\s*(?:[\w.-]+:)?ContentProtection\b/i.test(b))) {
      item.drm = true;
    }
  }

  let bestH = 0;
  const repRe = /<\s*(?:[\w.-]+:)?Representation\b([^>]*)>/gi;
  let m;
  while ((m = repRe.exec(body)) !== null) {
    const attrs = m[1];
    const hm = /\bheight\s*=\s*["'](\d+)["']/i.exec(attrs);
    const wm = /\bwidth\s*=\s*["'](\d+)["']/i.exec(attrs);
    if (hm) {
      const h = wm ? Math.min(+wm[1], +hm[1]) : +hm[1];
      if (h > bestH) bestH = h;
    }
  }
  const refDirs = new Set();
  const addMpdRef = (raw) => {
    if (!raw) return;
    // Strip SegmentTemplate placeholders ($Number$, $Time$, etc.) to the
    // static prefix before resolving the directory.
    const staticPart = String(raw).trim().split('$')[0];
    if (!staticPart) return;
    try {
      const abs = new URL(staticPart, item.url).href;
      const d = staticPart.endsWith('/') ? abs.split('?')[0].split('#')[0] : urlDir(abs);
      if (d && refDirs.size < 8) refDirs.add(d);
    } catch (e) {}
  };
  const baseRe = /<\s*(?:[\w.-]+:)?BaseURL\b[^>]*>([^<]+)<\/\s*(?:[\w.-]+:)?BaseURL\s*>/gi;
  let bm;
  while ((bm = baseRe.exec(body)) !== null) addMpdRef(bm[1]);
  const tplRe = /\b(?:media|initialization)\s*=\s*["']([^"']+)["']/gi;
  while ((bm = tplRe.exec(body)) !== null) addMpdRef(bm[1]);
  if (refDirs.size) item.refDirs = [...refDirs];

  if (bestH) item.res = bestH + 'p';
  persistTabMedia(tabId);
  notifyTabMedia(tabId);
}

// Stamp already-listed progressive entries that are really CMAF track files
// of a known master (they download fine but are silent / audio-only).
function markTracks(tabId) {
  const m = mediaCache.get(tabId);
  if (!m) return;
  for (const it of m.values()) {
    if (it.kind !== 'video' && it.kind !== 'audio') continue;
    const t = trackTypeOf(tabId, it.url);
    if (t) it.trackOf = t;
  }
}

// Per-tab epoch incremented on clear/close so in-flight async hydration or
// enrichment from a prior page can never write stale entries back.
const tabEpoch = new Map();
const hydratedTabs = new Set();
const hydratingTabs = new Map();

function currentEpoch(tabId) {
  return tabEpoch.get(tabId) || 0;
}

function storedItemKey(it) {
  if (it.kind === 'vimeo' && typeof it.url === 'string' && it.url.startsWith('vimeo:')) {
    return it.url;
  }
  if (it.kind === 'youtube' && typeof it.url === 'string' && it.url.startsWith('yt:')) {
    return it.url;
  }
  if (it.kind === 'dash' && it.asset) {
    return 'fbdash:' + it.asset;
  }
  return mediaKey(it.url, it.kind);
}

function hydrateTabMedia(tabId) {
  if (hydratedTabs.has(tabId)) return Promise.resolve();
  const inflight = hydratingTabs.get(tabId);
  if (inflight) return inflight;
  const epoch = currentEpoch(tabId);
  const p = (async () => {
    try {
      const data = await chrome.storage.session.get({ [MEDIA_PREFIX + tabId]: [] });
      if (currentEpoch(tabId) !== epoch) return; // tab navigated or closed while awaiting
      const stored = Array.isArray(data[MEDIA_PREFIX + tabId]) ? data[MEDIA_PREFIX + tabId] : [];
      if (stored.length) {
        let m = mediaCache.get(tabId);
        if (!m) { m = new Map(); mediaCache.set(tabId, m); }
        let dirs = trackDirs.get(tabId);
        for (const it of stored) {
          if (!it || !it.url) continue;
          const k = storedItemKey(it);
          if (!m.has(k)) m.set(k, it);
          if (it.kind === 'hls' && it.master) {
            const d = urlDir(it.url);
            if (d) {
              if (!dirs) { dirs = new Set(); trackDirs.set(tabId, dirs); }
              dirs.add(d);
            }
          }
          if (it.kind === 'dash' && it.isMpd) {
            const d = urlDir(it.url);
            if (d) {
              let mp = mpdPrefixes.get(tabId);
              if (!mp) { mp = new Set(); mpdPrefixes.set(tabId, mp); }
              mp.add(d);
            }
          }
        }
        if (dirs) markTracks(tabId);
      }
      hydratedTabs.add(tabId);
    } catch (e) {
      if (currentEpoch(tabId) === epoch) hydratedTabs.add(tabId);
    } finally {
      if (hydratingTabs.get(tabId) === p) hydratingTabs.delete(tabId);
    }
  })();
  hydratingTabs.set(tabId, p);
  return p;
}

// Debounced write-through to session storage (survives SW restarts).
function persistTabMedia(tabId) {
  if (!hydratedTabs.has(tabId)) hydrateTabMedia(tabId);
  clearTimeout(persistTimers.get(tabId));
  const epoch = currentEpoch(tabId);
  persistTimers.set(tabId, setTimeout(async () => {
    persistTimers.delete(tabId);
    await hydrateTabMedia(tabId);
    if (currentEpoch(tabId) !== epoch || !mediaCache.has(tabId)) return;
    const m = mediaCache.get(tabId);
    const items = m ? [...m.values()] : [];
    try {
      const p = chrome.storage.session.set({ [MEDIA_PREFIX + tabId]: items });
      if (p && p.catch) p.catch(() => {});
    } catch (e) { /* storage.session unavailable (old Chrome) */ }
  }, 300));
}

async function getTabMedia(tabId) {
  await hydrateTabMedia(tabId);
  const m = mediaCache.get(tabId);
  return m ? [...m.values()] : [];
}

function clearTabMedia(tabId, skipBadge) {
  tabEpoch.set(tabId, currentEpoch(tabId) + 1);
  clearTimeout(persistTimers.get(tabId));
  persistTimers.delete(tabId);
  clearTimeout(notifyTimers.get(tabId));
  notifyTimers.delete(tabId);
  hydratingTabs.delete(tabId);
  hydratedTabs.add(tabId);
  mediaCache.delete(tabId);
  trackStems.delete(tabId);
  trackDirs.delete(tabId);
  mpdPrefixes.delete(tabId);
  try {
    const p = chrome.storage.session.remove(MEDIA_PREFIX + tabId);
    if (p && p.catch) p.catch(() => {});
  } catch (e) {}
  if (!skipBadge) updateBadge(tabId);
}

// SPA navigations (history.pushState) move to a new route without a main_frame
// load. Many modern SPAs (X.com, Instagram, Reddit, TikTok) reuse an already
// buffered MSE player across feed <-> detail transitions without re-fetching
// the manifest. Rather than wiping everything (which strands reused players on
// "Searching for stream…"), retain downloadable masters/MPDs/paired DASH/videos
// under a prevNav flag; content.js only surfaces prevNav entries when an
// on-screen <video> proves ownership via MSE segment binding or URL/poster id.
function isRetainableOnSpaNav(it) {
  if (!it || !it.url) return false;
  if (it.kind === 'youtube' || it.kind === 'vimeo') return false;
  if (it.kind === 'hls') return it.master !== false;
  if (it.kind === 'dash') return !!(it.isMpd || it.asset);
  if (it.kind === 'video') return !it.trackOf;
  return false;
}

async function clearTabMediaOnSpaNav(tabId) {
  await hydrateTabMedia(tabId);
  const existing = mediaCache.get(tabId);
  const retained = [];
  if (existing) {
    for (const [k, it] of existing) {
      if (isRetainableOnSpaNav(it)) {
        retained.push([k, { ...it, prevNav: true, silentTimer: false, sizing: false }]);
      }
    }
  }
  clearTabMedia(tabId);
  if (retained.length) {
    const m = new Map(retained.slice(-MAX_MEDIA_PER_TAB));
    mediaCache.set(tabId, m);
    persistTabMedia(tabId);
    updateBadge(tabId);
  }
}

chrome.tabs.onRemoved.addListener(tabId => {
  clearTabMedia(tabId, true);
  hydratedTabs.delete(tabId);
});

function updateBadge(tabId) {
  const m = mediaCache.get(tabId);
  let n = 0;
  if (m) {
    for (const it of m.values()) {
      if (!it.prevNav) n++;
    }
  }
  try {
    const p1 = chrome.action.setBadgeBackgroundColor({ tabId, color: '#6a5cff' });
    if (p1 && p1.catch) p1.catch(() => {});
    const p2 = chrome.action.setBadgeText({ tabId, text: n ? String(n) : '' });
    if (p2 && p2.catch) p2.catch(() => {});
  } catch (e) { /* tab already gone */ }
}

// Tell content scripts a new stream was found (throttled; panels re-query).
function notifyTabMedia(tabId) {
  if (notifyTimers.has(tabId)) return;
  notifyTimers.set(tabId, setTimeout(() => {
    notifyTimers.delete(tabId);
    try {
      chrome.tabs.sendMessage(tabId, { t: 'ODM_MEDIA_REFRESH' },
        () => chrome.runtime.lastError);
    } catch (e) { /* no content script in this tab */ }
  }, 800));
}

// --- The observer ----------------------------------------------------------
// NOTE: non-blocking observer, but MUST register with 'extraHeaders'.
// Without it Chrome hides "restricted" response headers (including
// Access-Control-Allow-Origin) from webRequest listeners and drops them on
// cache-served subresources, which breaks crossorigin-loaded scripts (e.g.
// Kick's CDN chunks -> CORS policy errors). 'webRequestBlocking' is only
// granted to policy-installed extensions in MV3, so a blocking listener is
// not an option here.
chrome.webRequest.onHeadersReceived.addListener(
  details => {
    if (details.tabId < 0) return;          // not a real tab (worker/prerender)
    if (details.method === 'OPTIONS' || details.method === 'HEAD') return;
    const status = details.statusCode || 0;
    if (status < 200 || status >= 300) return;
    if (details.type === 'main_frame') {
      // Only clear on a real document navigation: a 204 or an attachment
      // download leaves the tab on its current page.
      const disp = headerValue(details.responseHeaders, 'content-disposition');
      if (status !== 204 && !/\battachment\b/i.test(disp)) {
        clearTabMedia(details.tabId);
      }
    }
    const mime = headerValue(details.responseHeaders, 'content-type');
    const cls = classifyMedia(details.url, mime);
    if (!cls) return;

    // Total size: Content-Range ("bytes 0-524287/10485760") beats Length.
    // Manifests get NO size: a playlist's own byte count ("447 B") reads
    // like a video size in the UI and only confuses.
    let size = 0;
    if (cls.kind !== 'hls' && cls.kind !== 'dash') {
      const cr = headerValue(details.responseHeaders, 'content-range');
      const rm = /\/(\d+)\s*$/.exec(cr);
      if (rm) size = parseInt(rm[1], 10) || 0;
      if (!size) {
        size = parseInt(headerValue(details.responseHeaders, 'content-length'), 10) || 0;
      }
    }
    // CMAF/fMP4 initialization segments (#EXT-X-MAP on X.com & co.) arrive as
    // video/mp4 with 600-2000 byte ftyp+moov headers and zero media frames.
    if (cls.kind === 'video' && size > 0 && size < 4096) return;

    addMedia(details.tabId, {
      url: details.url,
      kind: cls.kind,
      ext: cls.ext,
      mime: mime || '',
      size,
      frameId: details.frameId,
      timeStamp: Date.now()
    });
  },
  {
    urls: ['<all_urls>'],
    // media          : <video>/<audio> element fetches
    // xmlhttprequest : hls.js/dash.js players fetch manifests via XHR/fetch
    // other          : fetch()-based players, site service workers
    // main_frame/sub_frame: direct media documents (tab/iframe pointing at a file)
    types: ['media', 'xmlhttprequest', 'other', 'main_frame', 'sub_frame']
  },
  ['responseHeaders', 'extraHeaders']
);

// --- Content-script / popup messaging --------------------------------------
chrome.runtime.onMessage.addListener((msg, sender, sendResponse) => {
  if (!msg || typeof msg !== 'object') return undefined;

  // SPA navigation (no main_frame request): the top-frame content script
  // saw location.href change — clear stale entries while retaining ID-keyed
  // twimg streams reused across X.com SPA transitions.
  if (msg.t === 'ODM_MEDIA_SPA_NAV') {
    const tabId = sender.tab && sender.tab.id;
    if (tabId != null && sender.frameId === 0) {
      clearTabMediaOnSpaNav(tabId).then(() => sendResponse({ ok: true }));
      return true;
    }
    sendResponse({ ok: true });
    return undefined;
  }

  if (msg.t === 'ODM_MEDIA_QUERY') {
    const tabId = sender.tab && sender.tab.id;
    if (tabId == null) { sendResponse({ items: [] }); return undefined; }
    const frameId = sender.frameId;
    getTabMedia(tabId).then(items => {
      // Prefer streams from the panel's own frame (iframe players); fall back
      // to everything seen in the tab (embeds fetch from sibling frames).
      const local = items.filter(i => i.frameId === frameId);
      sendResponse({ items: local.length ? local : items });
    });
    return true;   // async sendResponse
  }

  if (msg.t === 'ODM_MEDIA_QUERY_TAB') {       // popup asks for the active tab
    const tabId = Number(msg.tabId);
    if (!Number.isFinite(tabId)) { sendResponse({ items: [] }); return undefined; }
    getTabMedia(tabId).then(items => sendResponse({ items }));
    return true;
  }

  if (msg.t === 'ODM_YT_FORMATS') {
    // The quality menu for the yt-dlp-routed sites (YouTube, Vimeo): the app
    // lists what the page really offers, so the menu never invents a rung.
    const page = [String(msg.pageUrl || ''), sender.url,
                  sender.tab && sender.tab.url]
      .find(u => isYouTubeVideoUrl(u) || isVimeoVideoUrl(u));
    if (!page) { sendResponse({ heights: [] }); return undefined; }
    ytHeights(page).then(heights => sendResponse({ heights }));
    return true;   // async sendResponse
  }

  if (msg.t === 'ODM_MEDIA_DOWNLOAD') {
    handleMediaDownload(msg, sender).then(ok => sendResponse({ ok }));
    return true;
  }

  return undefined;
});

// Does this URL name ONE video? "https://www.youtube.com/" does not — and
// handing that over means yt-dlp is pointed at the home feed, which is how an
// empty file ends up in the download list.
function isYouTubeVideoUrl(url) {
  if (!/^https?:\/\//i.test(url || '')) return false;
  let u;
  try { u = new URL(url); } catch (e) { return false; }
  const host = u.hostname.toLowerCase().replace(/^(www|m)\./, '');
  const id = /^[\w-]{6,}$/;
  if (host === 'youtu.be') return id.test(u.pathname.slice(1));
  if (host !== 'youtube.com' && host !== 'music.youtube.com' &&
      host !== 'youtube-nocookie.com') return false;
  if (u.pathname === '/watch') return id.test(u.searchParams.get('v') || '');
  const m = u.pathname.match(/^\/(shorts|embed|live|v)\/([^/?#]+)/);
  return !!m && id.test(m[2]);
}

// The Vimeo twin of the check above, with the same stakes: the panel hands
// over the page the video plays on and the app resolves it with yt-dlp, so
// this is the gate between "this tab really shows one Vimeo video" and a
// dead hand-off. Accepts the watch page (vimeo.com/<id>, also under
// /channels/... or with an unlisted hash) and the embed player
// (player.vimeo.com/video/<id>). The id is the only all-digits path segment
// those pages have; vimeo.com/ itself must not pass, because a hand-off of
// the home feed downloads nothing.
function isVimeoVideoUrl(url) {
  if (!/^https?:\/\//i.test(url || '')) return false;
  let u;
  try { u = new URL(url); } catch (e) { return false; }
  const host = u.hostname.toLowerCase().replace(/^www\./, '');
  if (host === 'player.vimeo.com') return /^\/video\/\d{6,}(?:\/|$)/.test(u.pathname);
  if (host !== 'vimeo.com') return false;
  return /(?:^|\/)\d{6,}(?:\/|$)/.test(u.pathname);
}

async function handleMediaDownload(msg, sender) {
  let url = String(msg.url || '');
  const pageUrl = sender.url || (sender.tab && sender.tab.url) || '';
  const kind = String(msg.kind || '');

  // YouTube and Vimeo hand over the PAGE, not the media URL. What the
  // sniffer saw for them is signed and expires (a googlevideo rung, a
  // vimeocdn playlist); the app re-resolves the watch page with yt-dlp
  // instead, which is also the only way to get the audio track that goes
  // with it.
  if (kind === 'youtube' || kind === 'vimeo') {
    const isPage = kind === 'youtube' ? isYouTubeVideoUrl : isVimeoVideoUrl;
    const site = kind === 'youtube' ? 'YouTube' : 'Vimeo';
    // Take the first candidate that actually names a video. The content
    // script's location.href is read at click time and is therefore the only
    // one that survives SPA navigation; the other two are fallbacks for a
    // panel that was driven from somewhere else.
    const page = [String(msg.pageUrl || ''), sender.url,
                  sender.tab && sender.tab.url].find(isPage);
    if (!page) {
      notify('ODM', 'Could not tell which ' + site + ' video this is. ' +
                    'Reload the page and try again.');
      return false;
    }
    // No `filename` key at all, not an empty one: the app names the file after
    // the video title, and an empty string is a value it would have to guess
    // the meaning of.
    const payload = { url: page, type: 'ytdlp', referrer: page };
    // The quality the user picked, as a video height. Absent = best available.
    const h = parseInt(msg.height, 10);
    if (h > 0) payload.height = String(h);
    const ok = await sendToOdm(payload);
    if (!ok) {
      notify('ODM is not running',
             'Could not hand off the video. Please start the ODM app first.');
    }
    return ok;
  }

  if (!/^https?:\/\//i.test(url)) return false;
  const payload = {
    url,
    filename: suggestMediaFilename(msg.title, url, msg.ext, kind),
    referrer: pageUrl
  };
  // Stream types route to a different engine in the desktop app.
  if (kind === 'hls') payload.type = 'hls';
  // Paired-track DASH: the app downloads both rungs and muxes them.
  if (/^https?:\/\//i.test(String(msg.audioUrl || ''))) {
    payload.type = 'dash';
    payload.audioUrl = String(msg.audioUrl);
  } else if (fbDashInfo(url)) {
    if (msg.videoOnly) {
      // Confirmed silent / video-only Meta DASH clip (e.g. Instagram carousel
      // video without audio): route through DashDownloader so libavformat
      // remuxes the fragmented CMAF track into a clean playable .mp4.
      payload.type = 'dash';
    } else {
      // A Meta DASH rung on its own is a silent, fragmented file — exactly the
      // thing the sniffer stopped offering. Reachable via the context menu
      // ("Download with ODM" on a video), which knows nothing about rung pairing,
      // so refuse instead of handing over a broken download.
      notify('ODM',
             'This Instagram/Facebook video streams audio and video separately. ' +
             'Use the "Download" button on the video.');
      return false;
    }
  } else if (kind === 'dash') {
    // Generic MPEG-DASH .mpd manifest: native .mpd engine with yt-dlp fallback.
    payload.type = 'mpd';
  }
  const ok = await sendToOdm(payload);
  if (!ok) {
    notify('ODM is not running',
           'Could not hand off the video. Please start the ODM app first.');
  }
  return ok;
}

// Page title is the friendliest file name ("Big Buck Bunny.mp4"); fall back
// to the URL's own basename when the tab has no usable title. For HLS the
// container is decided by the app after parsing the playlist (.ts/.mp4), so
// the name goes extension-less.
function suggestMediaFilename(title, url, ext, kind) {
  let base = String(title || '')
    .replace(/[<>:"/\\|?*\x00-\x1f]/g, ' ')
    .replace(/\s+/g, ' ')
    .trim();
  if (base.length > 120) base = base.slice(0, 120).trim();
  if (!base) return filenameFromUrl(url);
  if (kind === 'hls')
    return base.replace(/\.(m3u8|mp4|ts|mkv|webm|mov)$/i, '');
  if (kind === 'dash' && String(ext || '').toLowerCase() === 'mpd')
    return base.replace(/\.(mpd|mp4|mkv|webm|mov)$/i, '') + '.mp4';
  let e = String(ext || extOfUrl(url) || '').toLowerCase();
  if (!e) e = 'mp4';
  if (base.toLowerCase().endsWith('.' + e)) return base;
  return base + '.' + e;
}
