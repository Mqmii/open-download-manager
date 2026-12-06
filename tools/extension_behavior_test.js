// Regression tests for the ODM Chrome extension (background.js, mse_probe.js,
// content.js, popup.js). Runs under Node in isolated VM sandboxes; no network.
//
// Usage: node tools/extension_behavior_test.js   (ctest: `extension_behavior`)
'use strict';
const vm = require('vm');
const fs = require('fs');
const path = require('path');

const EXT = path.join(__dirname, '..', 'extension');
const BG_CODE = fs.readFileSync(path.join(EXT, 'background.js'), 'utf8');
const MSE_CODE = fs.readFileSync(path.join(EXT, 'mse_probe.js'), 'utf8');
const CONTENT_CODE = fs.readFileSync(path.join(EXT, 'content.js'), 'utf8');
const POPUP_CODE = fs.readFileSync(path.join(EXT, 'popup.js'), 'utf8');

let failures = 0;
function check(what, ok, detail) {
  console.log(`  [${ok ? 'PASS' : 'FAIL'}] ${what}${detail ? '  (' + detail + ')' : ''}`);
  if (!ok) failures++;
}

function sleep(ms) { return new Promise(r => setTimeout(r, ms)); }

function makeBackgroundEnv(opts = {}) {
  const localStore = Object.assign({
    odmToken: null,
    captureEnabled: true,
    disabledCaptureSites: [],
    disabledVideoSites: []
  }, opts.localStore || {});
  const sessionStore = Object.assign({}, opts.sessionStore || {});

  const listeners = {
    storageChanged: [],
    alarm: [],
    startup: [],
    installed: [],
    menuClicked: [],
    determiningFilename: [],
    headersReceived: [],
    message: [],
    tabRemoved: []
  };
  const calls = {
    menuRemoveAll: 0,
    menuCreate: 0,
    alarmGet: 0,
    alarmCreate: 0,
    dlCancel: [],
    dlRemoveFile: [],
    dlErase: [],
    sessionSet: [],
    sessionRemove: [],
    fetch: [],
    notify: []
  };

  let releaseLocalGet = null;
  const deferLocalGet = !!opts.deferLocalGet;

  const chrome = {
    runtime: {
      id: 'pmhdndfledfenepnlhddknpkihaiiaeh',
      lastError: null,
      onStartup: { addListener: fn => listeners.startup.push(fn) },
      onInstalled: { addListener: fn => listeners.installed.push(fn) },
      onMessage: { addListener: fn => listeners.message.push(fn) }
    },
    storage: {
      onChanged: { addListener: fn => listeners.storageChanged.push(fn) },
      local: {
        get: (defaults) => {
          const build = () => {
            const out = Object.assign({}, defaults);
            for (const k of Object.keys(out)) {
              if (k in localStore) out[k] = localStore[k];
            }
            return out;
          };
          if (deferLocalGet && !releaseLocalGet) {
            return new Promise(res => { releaseLocalGet = () => res(build()); });
          }
          return Promise.resolve(build());
        },
        set: (patch) => { Object.assign(localStore, patch); return Promise.resolve(); }
      },
      session: {
        get: (defaults) => {
          const out = Object.assign({}, defaults);
          for (const k of Object.keys(out)) {
            if (k in sessionStore) out[k] = JSON.parse(JSON.stringify(sessionStore[k]));
          }
          return opts.delaySessionGetMs
            ? sleep(opts.delaySessionGetMs).then(() => out)
            : Promise.resolve(out);
        },
        set: (patch) => {
          calls.sessionSet.push(JSON.parse(JSON.stringify(patch)));
          Object.assign(sessionStore, JSON.parse(JSON.stringify(patch)));
          return Promise.resolve();
        },
        remove: (key) => {
          calls.sessionRemove.push(key);
          delete sessionStore[key];
          return Promise.resolve();
        }
      }
    },
    alarms: {
      get: (name, cb) => {
        calls.alarmGet++;
        const existing = opts.existingAlarm ? { name } : undefined;
        if (cb) cb(existing);
        return Promise.resolve(existing);
      },
      create: (name, info) => { calls.alarmCreate++; },
      onAlarm: { addListener: fn => listeners.alarm.push(fn) }
    },
    contextMenus: {
      removeAll: (cb) => { calls.menuRemoveAll++; if (cb) cb(); },
      create: (spec, cb) => { calls.menuCreate++; if (cb) cb(); },
      onClicked: { addListener: fn => listeners.menuClicked.push(fn) }
    },
    downloads: {
      onDeterminingFilename: { addListener: fn => listeners.determiningFilename.push(fn) },
      cancel: async (id) => { calls.dlCancel.push(id); },
      removeFile: async (id) => { calls.dlRemoveFile.push(id); },
      erase: async (arg) => { calls.dlErase.push(arg); }
    },
    cookies: {
      getAll: async () => []
    },
    tabs: {
      query: async () => opts.activeTabs || [],
      sendMessage: (tabId, msg, cb) => { if (cb) cb(); },
      onRemoved: { addListener: fn => listeners.tabRemoved.push(fn) }
    },
    action: {
      setBadgeBackgroundColor: () => Promise.resolve(),
      setBadgeText: () => Promise.resolve()
    },
    notifications: {
      create: (n) => { calls.notify.push(n); }
    },
    webRequest: {
      onHeadersReceived: { addListener: fn => listeners.headersReceived.push(fn) }
    }
  };

  const fetchImpl = opts.fetch || (async (url, init) => {
    calls.fetch.push({ url, init });
    if (url.endsWith('/ping')) {
      return { ok: true, status: 200, json: async () => ({ token: 'tok-1', version: '0.3.0' }) };
    }
    if (url.endsWith('/add')) {
      return { ok: true, status: 200, json: async () => ({ ok: true }) };
    }
    return { ok: false, status: 404, headers: { get: () => '' }, text: async () => '', json: async () => ({}) };
  });

  const ctx = vm.createContext({
    chrome,
    fetch: (url, init) => {
      calls.fetch.push({ url, init });
      return fetchImpl(url, init);
    },
    AbortController,
    URL,
    setTimeout,
    clearTimeout,
    console,
    navigator: { userAgent: 'ODM-Test-UA' },
    atob: s => Buffer.from(s, 'base64').toString('binary'),
    Date, Math, JSON, Number, String, Boolean, parseInt, parseFloat, isFinite,
    RegExp, Set, Map, Array, Object, Promise, Error
  });
  vm.runInContext(BG_CODE, ctx);

  return {
    ctx,
    chrome,
    listeners,
    calls,
    sessionStore,
    releaseLocalGet: () => releaseLocalGet && releaseLocalGet()
  };
}

async function testColdStartDownloadAndErase() {
  console.log('background.js: MV3 cold-start download gating + downloads.erase signature');
  {
    const env = makeBackgroundEnv({
      deferLocalGet: true,
      localStore: { captureEnabled: false }
    });
    let suggested = 0;
    const ret = env.listeners.determiningFilename[0](
      { id: 101, url: 'https://example.com/file.zip', filename: 'file.zip', referrer: 'https://example.com/' },
      () => { suggested++; }
    );
    check('cold-start listener returns true to hold filename until state loads', ret === true);
    check('nothing sent to ODM before state loads',
          env.calls.fetch.filter(f => f.url.endsWith('/add')).length === 0);
    env.releaseLocalGet();
    await sleep(30);
    check('captureEnabled=false in storage releases download back to Chrome', suggested === 1);
    check('captureEnabled=false never POSTs to /add',
          env.calls.fetch.filter(f => f.url.endsWith('/add')).length === 0);
  }
  {
    const env = makeBackgroundEnv({
      deferLocalGet: true,
      localStore: { captureEnabled: true, disabledCaptureSites: ['example.com'] }
    });
    let suggested = 0;
    env.listeners.determiningFilename[0](
      { id: 102, url: 'https://cdn.example.com/app.exe', filename: 'app.exe', referrer: '' },
      () => { suggested++; }
    );
    env.releaseLocalGet();
    await sleep(30);
    check('cold-start disabledCaptureSites releases download back to Chrome', suggested === 1);
    check('cold-start disabledCaptureSites never POSTs to /add',
          env.calls.fetch.filter(f => f.url.endsWith('/add')).length === 0);
  }
  {
    const env = makeBackgroundEnv({
      localStore: { captureEnabled: true, odmToken: 'tok-ok' }
    });
    await sleep(20);
    let suggested = 0;
    env.listeners.determiningFilename[0](
      { id: 103, url: 'https://files.test/archive.tar.gz', filename: 'archive.tar.gz', referrer: 'https://files.test/' },
      () => { suggested++; }
    );
    await sleep(30);
    check('accepted hand-off cancels Chrome download instead of calling suggest()',
          suggested === 0 && env.calls.dlCancel[0] === 103);
    check('downloads.erase receives a DownloadQuery object { id }, not a bare number',
          env.calls.dlErase.length === 1 &&
          typeof env.calls.dlErase[0] === 'object' &&
          env.calls.dlErase[0].id === 103,
          JSON.stringify(env.calls.dlErase[0]));
  }
}

async function testWakeupMenusAndAlarm() {
  console.log('background.js: service-worker wakeups avoid menu churn and alarm resets');
  const envExisting = makeBackgroundEnv({ existingAlarm: true });
  check('top-level wakeup does not wipe/recreate context menus',
        envExisting.calls.menuRemoveAll === 0 && envExisting.calls.menuCreate === 0);
  check('top-level wakeup checks existing alarm before creating',
        envExisting.calls.alarmGet === 1 && envExisting.calls.alarmCreate === 0);

  envExisting.listeners.installed[0]();
  await sleep(10);
  check('onInstalled creates the context menu',
        envExisting.calls.menuRemoveAll === 1 && envExisting.calls.menuCreate === 1);

  const envFresh = makeBackgroundEnv({ existingAlarm: false });
  check('missing alarm is created once', envFresh.calls.alarmCreate === 1);
}

async function testContextMenuYouTube() {
  console.log('background.js: context menu on YouTube/Vimeo routes to ytdlp without filename');
  const posted = [];
  const env = makeBackgroundEnv({
    localStore: { odmToken: 'tok-1' },
    fetch: async (url, init) => {
      if (url.endsWith('/ping')) return { ok: true, status: 200, json: async () => ({ token: 'tok-1' }) };
      if (url.endsWith('/add')) {
        posted.push(JSON.parse(init.body));
        return { ok: true, status: 200, json: async () => ({ ok: true }) };
      }
      return { ok: false, status: 404 };
    }
  });
  await sleep(15);
  await env.listeners.menuClicked[0](
    { menuItemId: 'odm-download', linkUrl: 'https://www.youtube.com/watch?v=dQw4w9WgXcQ', pageUrl: 'https://www.youtube.com/' },
    { id: 1, url: 'https://www.youtube.com/' }
  );
  const p = posted[0];
  check('YouTube link routes with type=ytdlp', p && p.type === 'ytdlp');
  check('YouTube link omits filename so title is used instead of "watch"', p && !('filename' in p));
}

async function testHeadersFilteringAndVimeoDrm() {
  console.log('background.js: onHeadersReceived filters noise, init segments, YT beeps, Vimeo DRM remux');
  const env = makeBackgroundEnv();
  const fire = (d) => env.listeners.headersReceived[0](d);

  // Seed one valid video on tab 7
  fire({
    tabId: 7, frameId: 0, method: 'GET', statusCode: 200, type: 'media',
    url: 'https://cdn.example.com/movie.mp4',
    responseHeaders: [{ name: 'Content-Type', value: 'video/mp4' }, { name: 'Content-Length', value: '500000' }]
  });
  // Ignored methods / status codes
  fire({
    tabId: 7, frameId: 0, method: 'OPTIONS', statusCode: 200, type: 'xmlhttprequest',
    url: 'https://cdn.example.com/opt.mp4',
    responseHeaders: [{ name: 'Content-Type', value: 'video/mp4' }, { name: 'Content-Length', value: '500000' }]
  });
  fire({
    tabId: 7, frameId: 0, method: 'HEAD', statusCode: 200, type: 'xmlhttprequest',
    url: 'https://cdn.example.com/head.mp4',
    responseHeaders: [{ name: 'Content-Type', value: 'video/mp4' }, { name: 'Content-Length', value: '500000' }]
  });
  fire({
    tabId: 7, frameId: 0, method: 'GET', statusCode: 404, type: 'media',
    url: 'https://cdn.example.com/missing.mp4',
    responseHeaders: [{ name: 'Content-Type', value: 'video/mp4' }, { name: 'Content-Length', value: '500000' }]
  });
  // CMAF fMP4 init segment (X.com 903 bytes)
  fire({
    tabId: 7, frameId: 0, method: 'GET', statusCode: 200, type: 'xmlhttprequest',
    url: 'https://video.twimg.com/amplify_video/1/vid/avc1/0/0/720x960/init.mp4',
    responseHeaders: [{ name: 'Content-Type', value: 'video/mp4' }, { name: 'Content-Length', value: '903' }]
  });
  // YouTube UI chrome audio beep
  fire({
    tabId: 7, frameId: 0, method: 'GET', statusCode: 200, type: 'media',
    url: 'https://www.youtube.com/s/search/audio/success.mp3',
    responseHeaders: [{ name: 'Content-Type', value: 'audio/mpeg' }, { name: 'Content-Length', value: '6636' }]
  });
  // main_frame attachment download must NOT wipe tab 7 media
  fire({
    tabId: 7, frameId: 0, method: 'GET', statusCode: 200, type: 'main_frame',
    url: 'https://example.com/report.pdf',
    responseHeaders: [
      { name: 'Content-Type', value: 'application/pdf' },
      { name: 'Content-Disposition', value: 'attachment; filename="report.pdf"' }
    ]
  });
  const items = await env.ctx.getTabMedia(7);
  check('only the real video remains on tab 7 (OPTIONS/HEAD/404/init-seg/YT-beep ignored, attachment preserved)',
        items.length === 1 && items[0].url === 'https://cdn.example.com/movie.mp4',
        'count=' + items.length);

  // Vimeo /v2/drm/.../remux/.../segment.mp4 must classify as vimeo and fold into clip GUID
  const guid = 'ccfaa6de-0af0-44cb-a61a-8ecebadb6ad1';
  const vimeoDrmSeg = `https://vod-adaptive-ak.vimeocdn.com/exp=1/${guid}/psid=1/v2/drm/cenc,derivedv2,${guid}/remux/avf/3e8cd9c0/segment.mp4?sid=1&st=video`;
  const cls = env.ctx.classifyMedia(vimeoDrmSeg, 'video/mp4');
  check('Vimeo /v2/drm/.../remux/.../segment.mp4 classifies as vimeo, not plain video',
        cls && cls.kind === 'vimeo', cls && cls.kind);

  // URL-safe base64 efg (- and _)
  const raw = JSON.stringify({ vencode_tag: 'x.dash_q90', xpv_asset_id: '777', bitrate: 999999 });
  const b64url = Buffer.from(raw).toString('base64').replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
  const info = env.ctx.fbDashInfo('https://instagram.fna.fbcdn.net/v/a.mp4?efg=' + b64url + '&bytestart=0&byteend=99');
  check('fbDashInfo decodes URL-safe base64 efg cleanly',
        info && info.assetId === '777' && info.bitrate === 999999);

  env.ctx.clearTabMedia(7, true);
}

async function testSessionHydrationAndTabClose() {
  console.log('background.js: SW restart session hydration + tab close timer cancellation');
  const guid = '550e8400-e29b-41d4-a716-446655440000';
  const env = makeBackgroundEnv({
    sessionStore: {
      media_42: [
        { url: 'vimeo:' + guid, kind: 'vimeo', ext: 'mp4', size: 0, frameId: 0, timeStamp: 1000 },
        { url: 'https://cdn.test/dir/master.m3u8', kind: 'hls', ext: 'm3u8', master: true, size: 0, frameId: 0, timeStamp: 1001 }
      ]
    }
  });
  // Add a second item on a cold SW (mediaCache does not yet have tab 42)
  env.ctx.addMedia(42, {
    url: 'https://cdn.test/other.mp4', kind: 'video', ext: 'mp4', size: 123456, frameId: 0, timeStamp: 2000
  });
  await sleep(360);
  const stored = env.sessionStore.media_42 || [];
  check('cold SW addMedia hydrates prior session items instead of wiping them',
        stored.length === 3, 'stored=' + stored.length);
  // Adding the same Vimeo clip again after hydration must NOT create a duplicate
  env.ctx.addMedia(42, {
    url: `https://vod-adaptive-ak.vimeocdn.com/exp=1/${guid}/v2/playlist/av/playlist.json`,
    kind: 'vimeo', ext: 'mp4', size: 0, frameId: 0, timeStamp: 3000
  });
  await sleep(360);
  const afterDup = env.sessionStore.media_42 || [];
  check('hydrated vimeo:<guid> deduplicates against new sightings of the same clip',
        afterDup.filter(i => i.kind === 'vimeo').length === 1,
        'vimeoCount=' + afterDup.filter(i => i.kind === 'vimeo').length);

  // Tab close cancels pending persist timer AND invalidates in-flight hydration
  const envClose = makeBackgroundEnv({
    delaySessionGetMs: 60,
    sessionStore: {
      media_99: [{ url: 'https://cdn.test/old.mp4', kind: 'video', ext: 'mp4', size: 99999, frameId: 0, timeStamp: 100 }]
    }
  });
  envClose.ctx.addMedia(99, {
    url: 'https://cdn.test/new.mp4', kind: 'video', ext: 'mp4', size: 55555, frameId: 0, timeStamp: 200
  });
  envClose.listeners.tabRemoved[0](99);
  await sleep(400);
  check('closing tab cancels pending persist and prevents stale hydration write-back',
        !('media_99' in envClose.sessionStore) && envClose.calls.sessionSet.length === 0,
        'sessionSet=' + envClose.calls.sessionSet.length);
  env.ctx.clearTabMedia(42, true);
}

async function testYtHeights401AndDedup() {
  console.log('background.js: ytHeights 401 refresh, in-flight dedup, and transient failure retry');
  let ytCalls = 0;
  let mode = '401-then-ok';
  const env = makeBackgroundEnv({
    localStore: { odmToken: 'stale-tok' },
    fetch: async (url, init) => {
      if (url.endsWith('/ping')) {
        return { ok: true, status: 200, json: async () => ({ token: 'fresh-tok' }) };
      }
      if (url.endsWith('/ytformats')) {
        ytCalls++;
        if (mode === '401-then-ok' && init.headers['X-ODM-Token'] === 'stale-tok') {
          return { ok: false, status: 401 };
        }
        if (mode === '503') return { ok: false, status: 503 };
        await sleep(30);
        return { ok: true, status: 200, json: async () => ({ heights: [1080, 720] }) };
      }
      return { ok: false, status: 404 };
    }
  });
  await sleep(20);
  // Force stale token + connected=true so ytHeights hits 401 first
  vm.runInContext('token = "stale-tok"; connected = true;', env.ctx);
  const url = 'https://www.youtube.com/watch?v=test123456';
  const [h1, h2] = await Promise.all([env.ctx.ytHeights(url), env.ctx.ytHeights(url)]);
  check('concurrent ytHeights deduplicate and recover from 401 via token refresh',
        JSON.stringify(h1) === '[1080,720]' && JSON.stringify(h2) === '[1080,720]' && ytCalls === 2,
        `h1=${JSON.stringify(h1)} calls=${ytCalls}`);

  // Transient 503 must NOT permanently cache []
  mode = '503';
  const url2 = 'https://www.youtube.com/watch?v=retry99999';
  const failRes = await env.ctx.ytHeights(url2);
  mode = 'ok';
  const retryRes = await env.ctx.ytHeights(url2);
  check('transient failure does not permanently cache empty heights',
        failRes.length === 0 && JSON.stringify(retryRes) === '[1080,720]');
}

async function testMseProbe() {
  console.log('mse_probe.js: non-locking lazy Response, narrowed isMedia, small chunks, late createObjectURL');
  const posted = [];
  const msgListeners = [];

  class FakeResponse {
    constructor(chunks) {
      this._chunks = chunks;
      this._locked = false;
      this._body = {
        getReader: () => {
          if (this._locked) throw new TypeError('ReadableStream is locked');
          this._locked = true;
          let i = 0;
          return {
            read: async () => i < this._chunks.length
              ? { done: false, value: this._chunks[i++] }
              : { done: true, value: undefined },
            cancel: async () => {}
          };
        }
      };
    }
    get body() { return this._body; }
    async arrayBuffer() {
      if (this._locked) throw new TypeError('Body stream already locked');
      this._locked = true;
      const total = this._chunks.reduce((s, c) => s + c.byteLength, 0);
      const out = new Uint8Array(total);
      let off = 0;
      for (const c of this._chunks) { out.set(c, off); off += c.byteLength; }
      return out.buffer;
    }
  }

  class FakeSourceBuffer {
    appendBuffer() {}
  }
  class FakeMediaSource {
    addSourceBuffer() { return new FakeSourceBuffer(); }
  }

  let blobSeq = 0;
  let nextChunks = [];
  const win = {
    location: { origin: 'https://www.instagram.com' },
    fetch: async () => new FakeResponse(nextChunks),
    addEventListener: (ev, fn) => { if (ev === 'message') msgListeners.push(fn); },
    postMessage: (data) => posted.push(data)
  };
  const FakeURL = function (s) { this.href = String(s); };
  FakeURL.createObjectURL = () => 'blob:https://www.instagram.com/id-' + (++blobSeq);

  const ctx = vm.createContext({
    window: win,
    location: win.location,
    Response: FakeResponse,
    ReadableStream,
    MediaSource: FakeMediaSource,
    SourceBuffer: FakeSourceBuffer,
    URL: FakeURL,
    Uint8Array, ArrayBuffer, Map, WeakMap, Set, Math, String, Object, Promise, RegExp
  });
  vm.runInContext(MSE_CODE, ctx);

  // 1. Non-media image on fbcdn is NOT hooked
  nextChunks = [new Uint8Array([1, 2, 3, 4])];
  const imgRes = await win.fetch('https://scontent.cdninstagram.com/v/t51/photo.jpg');
  check('non-media fbcdn image URL is not intercepted',
        !Object.prototype.hasOwnProperty.call(imgRes, 'body'));

  // 2. Meta DASH URL: calling res.arrayBuffer() must NOT fail with locked stream,
  //    AND addSourceBuffer called BEFORE createObjectURL still resolves blob lazily!
  const bytes1 = new Uint8Array(80);
  for (let i = 0; i < 80; i++) bytes1[i] = i + 1;
  nextChunks = [bytes1];
  const dashUrl1 = 'https://instagram.fna.fbcdn.net/o1/v/clip1.mp4?efg=abc&bytestart=0&byteend=79';
  const res1 = await win.fetch(dashUrl1);
  let ab1 = null, abErr = null;
  try { ab1 = await res1.arrayBuffer(); } catch (e) { abErr = e; }
  check('res.arrayBuffer() works without locking the body stream eagerly',
        !abErr && ab1 && ab1.byteLength === 80, abErr ? String(abErr) : '');

  const ms1 = new FakeMediaSource();
  const sb1 = ms1.addSourceBuffer('video/mp4');            // BEFORE createObjectURL!
  const blob1 = FakeURL.createObjectURL(ms1);
  posted.length = 0;
  sb1.appendBuffer(ab1);
  check('late createObjectURL still resolves blob and reports binding',
        posted.length === 1 && posted[0].blob === blob1 && posted[0].url === dashUrl1,
        JSON.stringify(posted[0]));

  // 3. Stream read with small (<64B) chunks accumulates full 64-byte prefix and
  //    matches when player copies bytes into a new concatenated buffer.
  const c1 = new Uint8Array(30).fill(0xaa);
  const c2 = new Uint8Array(30).fill(0xbb);
  const c3 = new Uint8Array(30).fill(0xcc);
  nextChunks = [c1, c2, c3];
  const dashUrl2 = 'https://instagram.fna.fbcdn.net/o1/v/clip2.mp4?efg=def&bytestart=0&byteend=89';
  const res2 = await win.fetch(new FakeURL(dashUrl2));
  const reader = res2.body.getReader();
  const collected = [];
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    collected.push(value);
  }
  const merged = new Uint8Array(90);
  merged.set(collected[0], 0);
  merged.set(collected[1], 30);
  merged.set(collected[2], 60);

  const ms2 = new FakeMediaSource();
  const blob2 = FakeURL.createObjectURL(ms2);
  const sb2 = ms2.addSourceBuffer('video/mp4');
  posted.length = 0;
  sb2.appendBuffer(merged.buffer);
  check('small (<64B) stream chunks accumulate full 64-byte prefix for copied buffers',
        posted.length === 1 && posted[0].blob === blob2 && posted[0].url === dashUrl2,
        JSON.stringify(posted[0]));
}

async function testContentIdleAndPopupPrune() {
  console.log('content.js + popup.js: background tab idle cost & subdomain pruning');
  let qsaCalls = 0;
  let intervalsStarted = 0;
  const doc = {
    hidden: true,
    referrer: '',
    title: 'Test',
    fullscreenElement: null,
    webkitFullscreenElement: null,
    documentElement: null,
    body: null,
    getElementsByTagName: () => [],
    querySelectorAll: (sel) => { if (sel === '*') qsaCalls++; return []; },
    addEventListener: () => {}
  };
  const win = {
    location: { href: 'https://example.com/', hostname: 'example.com', origin: 'https://example.com', ancestorOrigins: [] },
    addEventListener: () => {},
    postMessage: () => {},
    innerWidth: 1280,
    innerHeight: 720
  };
  win.top = win;
  const ctx = vm.createContext({
    window: win,
    document: doc,
    location: win.location,
    MutationObserver: class { observe() {} disconnect() {} },
    ShadowRoot: class {},
    chrome: {
      storage: {
        local: { get: (d, cb) => cb(d) },
        onChanged: { addListener: () => {} }
      },
      runtime: {
        onMessage: { addListener: () => {} },
        sendMessage: async () => ({ items: [] }),
        lastError: null
      }
    },
    setInterval: () => { intervalsStarted++; return 1; },
    clearInterval: () => {},
    setTimeout, clearTimeout,
    requestAnimationFrame: () => 1,
    cancelAnimationFrame: () => {},
    URL, Set, Map, WeakSet, Date, Math, JSON, String, Number, Array, Object, Promise, RegExp, parseInt, isFinite,
    atob: s => Buffer.from(s, 'base64').toString('binary')
  });
  vm.runInContext(CONTENT_CODE, ctx);
  check('hidden tab does not start polling interval', intervalsStarted === 0, 'intervals=' + intervalsStarted);
  check('hidden tab runs zero querySelectorAll("*") scans on load', qsaCalls === 0, 'qsa=' + qsaCalls);

  // popup.js setSiteDisabled subdomain pruning
  const fnStart = POPUP_CODE.indexOf('function siteHost(');
  const fnEnd = POPUP_CODE.indexOf('async function refreshStatus(');
  const pCtx = vm.createContext({ URL, Array, String, RegExp });
  vm.runInContext(POPUP_CODE.slice(fnStart, fnEnd), pCtx);
  const pruned = pCtx.setSiteDisabled('example.com', ['sub.example.com', 'a.b.example.com', 'other.org'], true);
  check('popup setSiteDisabled prunes redundant subdomains when disabling parent',
        JSON.stringify(pruned) === '["other.org","example.com"]',
        JSON.stringify(pruned));
}

async function testContentModalVideoHitTest() {
  console.log('content.js: modal/lightbox video beats hidden background feed video');
  const makeEl = (tag, rect, style) => {
    const el = {
      tagName: tag,
      style: {},
      isConnected: true,
      attributes: [],
      shadowRoot: null,
      parentElement: null,
      _cs: Object.assign({
        display: 'block', visibility: 'visible', opacity: '1',
        backgroundColor: 'rgba(0, 0, 0, 0)', position: 'static'
      }, style || {}),
      getBoundingClientRect: () => rect,
      getRootNode: () => doc,
      contains: (other) => other === el,
      addEventListener: () => {}
    };
    return el;
  };

  // Exact Instagram layout from live capture:
  // bgVideo sits behind an open modal dialog (backdrop + comments pane + modalVideo).
  const bgVideo = makeEl('VIDEO', { left: 527, top: 240, right: 995, bottom: 825, width: 468, height: 585 });
  const modalVideo = makeEl('VIDEO', { left: 466, top: 24, right: 939, bottom: 865, width: 473, height: 841 });
  const modalOverlay = makeEl('DIV', { left: 466, top: 24, right: 939, bottom: 865, width: 473, height: 841 }, {
    position: 'absolute', backgroundColor: 'rgba(0, 0, 0, 0)'
  });
  const commentsPane = makeEl('DIV', { left: 939, top: 85, right: 1439, bottom: 865, width: 500, height: 780 }, {
    position: 'relative', backgroundColor: 'rgb(33, 35, 40)'
  });
  const backdrop = makeEl('DIV', { left: 0, top: 0, right: 1905, bottom: 889, width: 1905, height: 889 }, {
    position: 'fixed', backgroundColor: 'rgba(12, 16, 20, 0.7)'
  });

  // Extract videoAtPoint + occlusion helpers directly from content.js.
  const start = CONTENT_CODE.indexOf('  function bgAlpha(');
  const end = CONTENT_CODE.indexOf('  // ---- panel construction');
  check('hit-test helpers exist in content.js', start > 0 && end > start);

  const doc = {
    documentElement: makeEl('HTML', { left: 0, top: 0, right: 1920, bottom: 889, width: 1920, height: 889 }),
    body: makeEl('BODY', { left: 0, top: 0, right: 1920, bottom: 889, width: 1920, height: 889 }),
    elementsFromPoint: (x, y) => {
      if (x >= 466 && x <= 939 && y >= 24 && y <= 865) {
        // Point on modal video (also overlaps bgVideo)
        return [modalOverlay, modalVideo, backdrop, bgVideo];
      }
      if (x > 939 && x <= 995 && y >= 240 && y <= 825) {
        // Point on modal comments pane (overlaps bgVideo's right edge)
        return [commentsPane, backdrop, bgVideo];
      }
      return [backdrop];
    }
  };
  const ctx = vm.createContext({
    MIN_W: 200,
    MIN_H: 120,
    host: null,
    document: doc,
    innerWidth: 1920,
    innerHeight: 889,
    lightVideos: [bgVideo, modalVideo],
    scanShadowVideos: () => [],
    hookPlay: () => {},
    getComputedStyle: el => el._cs,
    ShadowRoot: class {},
    Set, Math, parseFloat, isFinite, RegExp
  });
  vm.runInContext(CONTENT_CODE.slice(start, end), ctx);

  check('hovering overlapping modal video picks modalVideo, not background feed video',
        ctx.videoAtPoint(700, 400) === modalVideo);
  check('hovering opaque modal comments pane over bgVideo returns null',
        ctx.videoAtPoint(965, 400) === null);
  check('background video behind modal is reported as occluded',
        ctx.isVideoOccluded(bgVideo) === true);
  check('foreground modal video is NOT reported as occluded',
        ctx.isVideoOccluded(modalVideo) === false);

  // pointer-events: none on modalVideo (omitted from elementsFromPoint, container contains it)
  const playerShell = makeEl('DIV', { left: 466, top: 24, right: 939, bottom: 865, width: 473, height: 841 }, {
    position: 'relative', backgroundColor: 'rgb(0, 0, 0)'
  });
  playerShell.contains = (n) => n === playerShell || n === modalVideo;
  doc.elementsFromPoint = (x, y) => [modalOverlay, playerShell, backdrop, bgVideo];
  check('pointer-events:none modal video still resolves via container ancestor check',
        ctx.videoAtPoint(700, 400) === modalVideo);
}

async function testExtensionAutoReloadOnNewerVersion() {
  console.log('background.js: auto-reloads unpacked extension once when ODM ships a newer version');
  let reloadCount = 0;
  let extVersionOnDisk = '0.4.2';
  const env = makeBackgroundEnv({
    localStore: { odmToken: 'tok-1' },
    fetch: async (url) => {
      if (url.endsWith('/ping')) {
        return {
          ok: true,
          status: 200,
          json: async () => ({
            app: 'odm',
            version: '0.4.2',
            extensionVersion: extVersionOnDisk,
            token: 'tok-1'
          })
        };
      }
      return { ok: false, status: 404 };
    }
  });
  env.chrome.runtime.getManifest = () => ({ version: '0.4.1' });
  env.chrome.runtime.reload = () => { reloadCount++; };

  await sleep(25); // let initial stateReady.then(ping) settle
  check('newer extensionVersion from /ping triggers chrome.runtime.reload() once',
        reloadCount === 1, 'reloadCount=' + reloadCount);

  // Subsequent ping with the same newer version must NOT loop if the user
  // loaded the extension from a different directory.
  await env.ctx.ping();
  check('second ping for the same extensionVersion does not reload-loop',
        reloadCount === 1, 'reloadCount=' + reloadCount);

  // Equal or older version never reloads.
  extVersionOnDisk = '0.4.1';
  await env.ctx.ping();
  check('equal extensionVersion does not trigger reload', reloadCount === 1);

  // A subsequent newer version (0.4.3) reloads once again.
  extVersionOnDisk = '0.4.3';
  await env.ctx.ping();
  check('next newer extensionVersion triggers one reload again',
        reloadCount === 2, 'reloadCount=' + reloadCount);
}

async function testMpdEnrichmentAndHandoff() {
  console.log('background.js: generic .mpd enrichment (resolution, DRM/live flags) and mpd hand-off');
  const posted = [];
  const clearMpd = '<MPD type="static"><Period><AdaptationSet mimeType="video/mp4"><Representation id="1" width="1920" height="1080" bandwidth="5000000"/></AdaptationSet></Period></MPD>';
  const drmMpd = '<MPD type="static"><Period><AdaptationSet mimeType="video/mp4"><ContentProtection value="cenc"/><Representation id="1" width="1280" height="720" bandwidth="2000000"/></AdaptationSet></Period></MPD>';
  const env = makeBackgroundEnv({
    localStore: { odmToken: 'tok-1' },
    fetch: async (url, init) => {
      if (url.endsWith('/ping')) return { ok: true, status: 200, json: async () => ({ token: 'tok-1' }) };
      if (url.endsWith('/add')) {
        posted.push(JSON.parse(init.body));
        return { ok: true, status: 200, json: async () => ({ ok: true }) };
      }
      if (url.endsWith('/clear.mpd')) return { ok: true, status: 200, text: async () => clearMpd };
      if (url.endsWith('/drm.mpd')) return { ok: true, status: 200, text: async () => drmMpd };
      return { ok: false, status: 404 };
    }
  });
  await sleep(20);

  env.listeners.headersReceived[0]({
    tabId: 55, frameId: 0, method: 'GET', statusCode: 200, type: 'xmlhttprequest',
    url: 'https://cdn.example.com/vod/clear.mpd',
    responseHeaders: [{ name: 'Content-Type', value: 'application/dash+xml' }]
  });
  // DASH .m4v/.m4a chunks under the manifest directory must be suppressed.
  env.listeners.headersReceived[0]({
    tabId: 55, frameId: 0, method: 'GET', statusCode: 200, type: 'xmlhttprequest',
    url: 'https://cdn.example.com/vod/v1080/chunk_1.m4v',
    responseHeaders: [{ name: 'Content-Type', value: 'video/mp4' }, { name: 'Content-Length', value: '500000' }]
  });
  env.listeners.headersReceived[0]({
    tabId: 55, frameId: 0, method: 'GET', statusCode: 200, type: 'xmlhttprequest',
    url: 'https://cdn.example.com/vod/a128/chunk_1.m4a',
    responseHeaders: [{ name: 'Content-Type', value: 'audio/mp4' }, { name: 'Content-Length', value: '32000' }]
  });
  env.listeners.headersReceived[0]({
    tabId: 55, frameId: 0, method: 'GET', statusCode: 200, type: 'xmlhttprequest',
    url: 'https://cdn.example.com/drm/drm.mpd',
    responseHeaders: [{ name: 'Content-Type', value: 'application/dash+xml' }]
  });
  await sleep(40);

  const items = await env.ctx.getTabMedia(55);
  const clearIt = items.find(i => i.url.endsWith('/clear.mpd'));
  const drmIt = items.find(i => i.url.endsWith('/drm.mpd'));
  check('clear .mpd is flagged isMpd=true with best resolution 1080p and drm!=true',
        clearIt && clearIt.isMpd === true && clearIt.res === '1080p' && !clearIt.drm && !clearIt.live,
        JSON.stringify(clearIt));
  check('DASH .m4v/.m4a chunks under manifest directory do not flood the tab list',
        items.length === 2, 'count=' + items.length);
  check('DRM .mpd is flagged drm=true',
        drmIt && drmIt.isMpd === true && drmIt.drm === true,
        JSON.stringify(drmIt));

  const ok = await env.ctx.handleMediaDownload(
    { url: 'https://cdn.example.com/clear.mpd', kind: 'dash', ext: 'mpd', title: 'Dash Demo' },
    { url: 'https://example.com/watch', tab: { url: 'https://example.com/watch' } }
  );
  const p = posted[0];
  check('generic .mpd hands off with type="mpd" and .mp4 filename',
        ok === true && p && p.type === 'mpd' && p.filename === 'Dash Demo.mp4',
        JSON.stringify(p));

  env.ctx.clearTabMedia(55, true);
}

async function testContentXComVideoPinning() {
  console.log('content.js: X.com/Twitter videos pin to their own twimg stream by poster id');
  const start = CONTENT_CODE.indexOf('  function mediaDir(');
  const end = CONTENT_CODE.indexOf('  // An empty list is NOT a reason to vanish:');
  check('queryMedia helpers exist in content.js', start > 0 && end > start);

  const mainUrl = 'https://video.twimg.com/amplify_video/2129221870389989376/pl/main.m3u8?tag=29';
  const replyUrl = 'https://video.twimg.com/amplify_video/2129341266882125824/pl/reply.m3u8?tag=29';
  const replyVariant = 'https://video.twimg.com/amplify_video/2129341266882125824/pl/avc1/720x1280/var.m3u8';
  const tabItems = [
    { url: mainUrl, kind: 'hls', ext: 'm3u8', master: true, res: '720p', size: 0, timeStamp: 1000 },
    // Reply video preloaded AFTER main video (newer timeStamp — previously won the sort).
    { url: replyUrl, kind: 'hls', ext: 'm3u8', master: true, res: '720p', size: 0, timeStamp: 2000 },
    { url: replyVariant, kind: 'hls', ext: 'm3u8', master: false, size: 0, timeStamp: 2050 }
  ];

  const ctx = vm.createContext({
    URL, Set, Map, Math, Date, String, Array, RegExp, isFinite,
    ShadowRoot: class {},
    activeVideo: null,
    blobAssets: new Map(),
    canDownload: it => !!it && it.kind === 'hls',
    extOf: () => 'mp4',
    document: { title: 'Home / X' },
    chrome: {
      runtime: {
        sendMessage: async () => ({ items: tabItems })
      }
    }
  });
  vm.runInContext(CONTENT_CODE.slice(start, end), ctx);

  const makeTweetVideo = (poster, handle, text) => ({
    poster,
    currentSrc: 'blob:https://x.com/fake-blob',
    src: 'blob:https://x.com/fake-blob',
    readyState: 4,
    duration: 38.3,
    attributes: [],
    parentElement: null,
    getRootNode: () => ({}),
    closest: (sel) => {
      if (sel === 'article') {
        return {
          querySelector: (q) => {
            if (q === '[data-testid="tweetText"]') return { innerText: text };
            if (q === '[data-testid="User-Name"]') return { innerText: 'User\n' + handle };
            return null;
          }
        };
      }
      return null;
    }
  });

  const mainVideo = makeTweetVideo(
    'https://pbs.twimg.com/amplify_video_thumb/2129221870389989376/img/Ml_HITXh_Y8v10No.jpg',
    '@viggib0i',
    '"What happened to your pirate token grind?"'
  );
  const replyVideo = makeTweetVideo(
    'https://pbs.twimg.com/amplify_video_thumb/2129341266882125824/img/UMvB-xRWwXxqoR1J.jpg',
    '@TonyWaynestark',
    ''
  );
  const unloadedVideo = makeTweetVideo(
    'https://pbs.twimg.com/amplify_video_thumb/9999999999999999999/img/NotLoaded.jpg',
    '@someone',
    'Not loaded yet'
  );

  const mainPicked = await ctx.queryMedia(mainVideo);
  check('hovering main tweet video returns ONLY main video HLS (not newer reply video)',
        mainPicked.length === 1 && mainPicked[0].url === mainUrl,
        JSON.stringify(mainPicked));

  const replyPicked = await ctx.queryMedia(replyVideo);
  check('hovering reply video returns ONLY reply video HLS master',
        replyPicked.length === 1 && replyPicked[0].url === replyUrl,
        JSON.stringify(replyPicked));

  const unloadedPicked = await ctx.queryMedia(unloadedVideo);
  check('unloaded X.com video returns empty list instead of another tweet video',
        unloadedPicked.length === 0,
        JSON.stringify(unloadedPicked));

  check('ext_tw_video thumb and playlist share the same twimg key',
        ctx.twimgVideoKey('https://pbs.twimg.com/ext_tw_video_thumb/123456789/pu/img/abc.jpg') ===
        ctx.twimgVideoKey('https://video.twimg.com/ext_tw_video/123456789/pu/pl/xyz.m3u8'));
  check('tweet_video GIF thumb and mp4 share the same twimg key',
        ctx.twimgVideoKey('https://pbs.twimg.com/tweet_video_thumb/GR8abc123.jpg') ===
        ctx.twimgVideoKey('https://video.twimg.com/tweet_video/GR8abc123.mp4'));
  check('titleForVideo extracts tweet handle + text instead of "Home / X"',
        ctx.titleForVideo(mainVideo) === '@viggib0i - "What happened to your pirate token grind?"',
        ctx.titleForVideo(mainVideo));
}

async function testSpaNavUniversalRetention() {
  console.log('background.js: ODM_MEDIA_SPA_NAV retains masters/MPDs/videos site-agnostically with prevNav=true');
  const twMaster = 'https://video.twimg.com/amplify_video/2125693140023857153/pl/master.m3u8?tag=29';
  const twVariant = 'https://video.twimg.com/amplify_video/2125693140023857153/pl/avc1/720x808/var.m3u8';
  const twGif = 'https://video.twimg.com/tweet_video/HYzXAWwWoAAC4mK.mp4';
  const genericHls = 'https://manifest.example.com/v1/master.m3u8';
  const genericMpd = 'https://cdn.example.com/vod/clip9/stream.mpd';

  const env = makeBackgroundEnv({
    fetch: async (url) => {
      if (url === twMaster) {
        return {
          ok: true, status: 200,
          text: async () => '#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1000000,RESOLUTION=720x808\navc1/720x808/var.m3u8\n'
        };
      }
      if (url === genericHls) {
        return {
          ok: true, status: 200,
          text: async () => '#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=2000000,RESOLUTION=1920x1080\nhttps://media.edge.net/clip77/1080p/index.m3u8\n'
        };
      }
      if (url === genericMpd) {
        return {
          ok: true, status: 200,
          text: async () => '<MPD type="static"><BaseURL>https://seg.example.net/clip9/</BaseURL><Period><AdaptationSet mimeType="video/mp4"><Representation width="1280" height="720"/></AdaptationSet></Period></MPD>'
        };
      }
      if (url === twVariant) {
        return { ok: true, status: 200, text: async () => '#EXTM3U\n#EXTINF:3.0,\nseg0.m4s\n' };
      }
      return { ok: false, status: 404 };
    }
  });
  await sleep(20);

  const emit = (url, mime) => env.listeners.headersReceived[0]({
    tabId: 77, frameId: 0, method: 'GET', statusCode: 200, type: 'xmlhttprequest',
    url, responseHeaders: [{ name: 'Content-Type', value: mime }]
  });

  emit(twMaster, 'application/vnd.apple.mpegurl');
  emit(twVariant, 'application/vnd.apple.mpegurl');
  emit(twGif, 'video/mp4');
  emit(genericHls, 'application/vnd.apple.mpegurl');
  emit(genericMpd, 'application/dash+xml');
  emit('https://rr1---sn-abc.googlevideo.com/videoplayback?id=yt1', 'video/mp4');
  await sleep(60);

  await new Promise(resolve => {
    env.listeners.message[0](
      { t: 'ODM_MEDIA_SPA_NAV' },
      { tab: { id: 77 }, frameId: 0 },
      resolve
    );
  });

  const after = await env.ctx.getTabMedia(77);
  const byUrl = new Map(after.map(i => [i.url, i]));
  check('twMaster survives SPA navigation flagged prevNav=true',
        byUrl.has(twMaster) && byUrl.get(twMaster).prevNav === true, JSON.stringify([...byUrl.keys()]));
  check('generic cross-origin HLS master survives SPA nav with refDirs populated',
        byUrl.has(genericHls) && byUrl.get(genericHls).prevNav === true &&
        Array.isArray(byUrl.get(genericHls).refDirs) &&
        byUrl.get(genericHls).refDirs.includes('https://media.edge.net/clip77/1080p/'),
        JSON.stringify(byUrl.get(genericHls)));
  check('generic MPD survives SPA nav with BaseURL refDirs populated',
        byUrl.has(genericMpd) && byUrl.get(genericMpd).prevNav === true &&
        Array.isArray(byUrl.get(genericMpd).refDirs) &&
        byUrl.get(genericMpd).refDirs.includes('https://seg.example.net/clip9/'),
        JSON.stringify(byUrl.get(genericMpd)));
  check('twGif survives SPA navigation',
        byUrl.has(twGif) && byUrl.get(twGif).prevNav === true);
  check('non-master HLS variant is dropped on SPA navigation',
        !byUrl.has(twVariant));
  check('YouTube synthetic entry is cleared on SPA navigation',
        !after.some(i => i.kind === 'youtube'));

  // Re-observing genericHls after SPA nav clears its prevNav flag.
  emit(genericHls, 'application/vnd.apple.mpegurl');
  await sleep(20);
  const refreshed = (await env.ctx.getTabMedia(77)).find(i => i.url === genericHls);
  check('re-fetched stream clears prevNav flag', refreshed && !refreshed.prevNav);

  env.ctx.clearTabMedia(77, true);
}

async function testUniversalMseProbeAndCorrelation() {
  console.log('mse_probe.js + content.js: site-agnostic XHR/fetch MSE binding and CDN correlation');

  // --- Part A: mse_probe.js XHR + fetch on an arbitrary non-Meta site ---
  const posted = [];
  class FakeSourceBuffer { appendBuffer() {} }
  class FakeMediaSource { addSourceBuffer() { return new FakeSourceBuffer(); } }
  class FakeXHR {
    constructor() {
      this._listeners = {};
      this.responseType = '';
      this.response = null;
      this.responseURL = '';
      this._ct = '';
    }
    open(method, url) { this._url = url; this.responseURL = url; }
    addEventListener(ev, fn) { (this._listeners[ev] = this._listeners[ev] || []).push(fn); }
    getResponseHeader(name) { return name.toLowerCase() === 'content-type' ? this._ct : ''; }
    _fireLoad(ab, ct) {
      this.responseType = 'arraybuffer';
      this.response = ab;
      this._ct = ct || '';
      for (const fn of (this._listeners.load || [])) fn.call(this);
    }
  }
  class FakeResp {
    constructor(ab, ct) {
      this._ab = ab;
      this.headers = { get: (k) => k.toLowerCase() === 'content-type' ? ct : '' };
    }
    async arrayBuffer() { return this._ab; }
  }

  let seq = 0;
  let nextFetchResp = null;
  const win = {
    location: { origin: 'https://news.example.org', href: 'https://news.example.org/watch' },
    fetch: async () => nextFetchResp,
    addEventListener: () => {},
    postMessage: (d) => posted.push(d)
  };
  const FakeURL = function (s, base) {
    const u = new URL(s, base);
    this.href = u.href;
  };
  FakeURL.createObjectURL = () => 'blob:https://news.example.org/ms-' + (++seq);

  const probeCtx = vm.createContext({
    window: win,
    location: win.location,
    Response: FakeResp,
    ReadableStream,
    XMLHttpRequest: FakeXHR,
    MediaSource: FakeMediaSource,
    SourceBuffer: FakeSourceBuffer,
    URL: FakeURL,
    Uint8Array, ArrayBuffer, Map, WeakMap, Set, Math, String, Object, Promise, RegExp
  });
  vm.runInContext(MSE_CODE, probeCtx);

  // 1. Non-media TypeScript .ts and manifest .m3u8 are ignored
  nextFetchResp = new FakeResp(new Uint8Array(128).buffer, 'text/typescript');
  const tsRes = await win.fetch('https://cdn.example.org/src/app.ts');
  check('TypeScript .ts with text/typescript is NOT intercepted by mse_probe',
        !Object.prototype.hasOwnProperty.call(tsRes, 'arrayBuffer'));
  nextFetchResp = new FakeResp(new Uint8Array(128).buffer, 'application/vnd.apple.mpegurl');
  const m3u8Res = await win.fetch('https://cdn.example.org/vod/master.m3u8');
  check('HLS .m3u8 manifest is NOT intercepted by mse_probe',
        !Object.prototype.hasOwnProperty.call(m3u8Res, 'arrayBuffer'));

  // 2. XHR arraybuffer .m4s segment on arbitrary site binds to MediaSource blob
  const ms = new FakeMediaSource();
  const blobUrl = FakeURL.createObjectURL(ms);
  const sb = ms.addSourceBuffer('video/mp4');
  const segBuf = new Uint8Array(128);
  for (let i = 0; i < 128; i++) segBuf[i] = (i * 7) & 255;
  const xhr = new FakeXHR();
  xhr.open('GET', 'https://cdn.news.org/vod/video42/720p/seg0.m4s');
  xhr._fireLoad(segBuf.buffer, 'video/iso.segment');
  sb.appendBuffer(new Uint8Array(segBuf.buffer, 0, 128));
  check('universal XHR .m4s segment binds to MediaSource blob on arbitrary site',
        posted.some(p => p.source === 'odm-mse' && p.blob === blobUrl &&
                         p.url === 'https://cdn.news.org/vod/video42/720p/seg0.m4s'),
        JSON.stringify(posted));

  // --- Part B: content.js site-agnostic correlation + prevNav safety ---
  const start = CONTENT_CODE.indexOf('  function mediaDir(');
  const end = CONTENT_CODE.indexOf('  // An empty list is NOT a reason to vanish:');
  const blobUrls = new Map();
  let currentTabItems = [];
  const cCtx = vm.createContext({
    URL, Set, Map, Math, Date, String, Array, RegExp, isFinite, Infinity,
    ShadowRoot: class {},
    activeVideo: null,
    blobAssets: new Map(),
    blobUrls,
    assetOfUrl: () => '',
    canDownload: it => !!it && (it.kind === 'hls' || it.kind === 'dash' || it.kind === 'video'),
    extOf: () => 'mp4',
    document: { title: 'News Feed' },
    chrome: { runtime: { sendMessage: async () => ({ items: currentTabItems }) } }
  });
  vm.runInContext(CONTENT_CODE.slice(start, end), cCtx);

  const makeBlobVid = (blob) => ({
    poster: '', currentSrc: blob, src: blob, readyState: 4, duration: 30,
    attributes: [], parentElement: null, getRootNode: () => ({}), closest: () => null
  });

  // Scenario 1: Generic multi-video CDN (descendant match)
  const v42 = 'https://cdn.news.org/vod/video42/master.m3u8';
  const v99 = 'https://cdn.news.org/vod/video99/master.m3u8';
  currentTabItems = [
    { url: v42, kind: 'hls', ext: 'm3u8', master: true, size: 0, timeStamp: 100 },
    { url: v99, kind: 'hls', ext: 'm3u8', master: true, size: 0, timeStamp: 200 }
  ];
  blobUrls.set('blob:https://news.example.org/v42', new Set(['https://cdn.news.org/vod/video42/720p/seg0.m4s']));
  const r1 = await cCtx.queryMedia(makeBlobVid('blob:https://news.example.org/v42'));
  check('universal MSE pins generic CDN video42 even when video99 arrived later',
        r1.length === 1 && r1[0].url === v42, JSON.stringify(r1));

  // Scenario 2: Sibling subdir CDN (/manifest/ vs /media/ under unique video id)
  const cfA = 'https://cdn.stream.net/a8f92c1b0e3d/manifest/video.m3u8';
  const cfB = 'https://cdn.stream.net/b1c2d3e4f5a6/manifest/video.m3u8';
  currentTabItems = [
    { url: cfA, kind: 'hls', ext: 'm3u8', master: true, size: 0, timeStamp: 100 },
    { url: cfB, kind: 'hls', ext: 'm3u8', master: true, size: 0, timeStamp: 200 }
  ];
  blobUrls.set('blob:https://stream.example.org/cfA', new Set(['https://cdn.stream.net/a8f92c1b0e3d/media/seg0.m4s']));
  const r2 = await cCtx.queryMedia(makeBlobVid('blob:https://stream.example.org/cfA'));
  check('universal MSE pins sibling /manifest/ vs /media/ stream without site-specific rules',
        r2.length === 1 && r2[0].url === cfA, JSON.stringify(r2));

  // Scenario 3: Cross-origin CDN via enrichHls/enrichMpd refDirs + prevNav reuse
  const xoA = 'https://manifest.site.com/v1/a.m3u8';
  const xoB = 'https://manifest.site.com/v1/b.m3u8';
  currentTabItems = [
    { url: xoA, kind: 'hls', ext: 'm3u8', master: true, prevNav: true,
      refDirs: ['https://media.edge.net/clip77/1080p/'], size: 0, timeStamp: 100 },
    { url: xoB, kind: 'hls', ext: 'm3u8', master: true, prevNav: true,
      refDirs: ['https://media.edge.net/clip88/1080p/'], size: 0, timeStamp: 200 }
  ];
  blobUrls.set('blob:https://site.com/xoA', new Set(['https://media.edge.net/clip77/1080p/seg1.m4s']));
  const r3 = await cCtx.queryMedia(makeBlobVid('blob:https://site.com/xoA'));
  check('reused MSE player matches retained prevNav cross-origin manifest via refDirs',
        r3.length === 1 && r3[0].url === xoA, JSON.stringify(r3));

  // Scenario 4: Unbound video after SPA nav MUST NOT receive prevNav streams
  const r4 = await cCtx.queryMedia(makeBlobVid('blob:https://site.com/unbound-new-page'));
  check('unbound video after SPA nav ignores prevNav streams (no stale video leak)',
        r4.length === 0, JSON.stringify(r4));

  // Scenario 5: Flat shared directory disambiguated via refStems
  const flatA = 'https://cdn.site.com/videos/clipA.m3u8';
  const flatB = 'https://cdn.site.com/videos/clipB.m3u8';
  currentTabItems = [
    { url: flatA, kind: 'hls', ext: 'm3u8', master: true, refStems: ['clipA_720'], size: 0, timeStamp: 100 },
    { url: flatB, kind: 'hls', ext: 'm3u8', master: true, refStems: ['clipB_720'], size: 0, timeStamp: 200 }
  ];
  blobUrls.set('blob:https://site.com/flatA', new Set(['https://cdn.site.com/videos/clipA_720.mp4']));
  const r5 = await cCtx.queryMedia(makeBlobVid('blob:https://site.com/flatA'));
  check('flat shared directory pins via refStems without cross-matching sibling',
        r5.length === 1 && r5[0].url === flatA, JSON.stringify(r5));
}

async function testSilentMetaDashCarousel() {
  console.log('background.js: silent/video-only Meta DASH clip (Instagram carousel) unlocks after settle delay');
  const posted = [];
  const efg = Buffer.from(JSON.stringify({
    vencode_tag: 'ig-xpvds.carousel_item.igwww-C3.dash_r2evevp9-r1gen2vp9_q90',
    xpv_asset_id: 18137676160682864,
    duration_s: 1,
    bitrate: 3136266
  })).toString('base64');
  const videoRung = `https://instagram.fayt2-3.fna.fbcdn.net/o1/v/t2/f2/m367/clip.mp4?efg=${encodeURIComponent(efg)}&bytestart=0&byteend=65535`;
  const cleanVideo = `https://instagram.fayt2-3.fna.fbcdn.net/o1/v/t2/f2/m367/clip.mp4?efg=${encodeURIComponent(efg)}`;

  const env = makeBackgroundEnv({
    localStore: { odmToken: 'tok-silent' },
    fetch: async (url, init) => {
      if (url.endsWith('/ping')) return { ok: true, status: 200, json: async () => ({ token: 'tok-silent' }) };
      if (url.endsWith('/add')) {
        posted.push(JSON.parse(init.body));
        return { ok: true, status: 200, json: async () => ({ ok: true }) };
      }
      if (init && init.method === 'HEAD' && url === cleanVideo) {
        return { ok: true, status: 200, headers: { get: k => k.toLowerCase() === 'content-length' ? '705536' : null } };
      }
      return { ok: false, status: 404 };
    }
  });
  await sleep(20);

  env.listeners.headersReceived[0]({
    tabId: 88, frameId: 0, method: 'GET', statusCode: 200, type: 'xmlhttprequest',
    url: videoRung,
    responseHeaders: [{ name: 'Content-Type', value: 'video/mp4' }, { name: 'Content-Length', value: '65536' }]
  });
  await sleep(30);

  const before = (await env.ctx.getTabMedia(88)).find(i => i.asset === '18137676160682864');
  check('video-only Meta DASH does not immediately mark videoOnly before audio settle window',
        before && !before.paired && !before.videoOnly, JSON.stringify(before));

  // Wait past META_SILENT_DELAY_MS (1200ms)
  await sleep(1350);
  const after = (await env.ctx.getTabMedia(88)).find(i => i.asset === '18137676160682864');
  check('silent Meta DASH unlocks as videoOnly=true and measures size via HEAD',
        after && after.videoOnly === true && after.size === 705536, JSON.stringify(after));

  // Context menu path (no videoOnly flag) still refuses bare Meta DASH rung
  const ctxOk = await env.ctx.handleMediaDownload(
    { url: cleanVideo, kind: 'dash', ext: 'mp4', title: 'Carousel Clip' },
    { url: 'https://www.instagram.com/p/DglSgGCiKhL/', tab: { url: 'https://www.instagram.com/p/DglSgGCiKhL/' } }
  );
  check('context menu without videoOnly still refuses bare Meta DASH rung', ctxOk === false);

  // Panel path with videoOnly: true hands off as type="dash" for remuxing
  const panelOk = await env.ctx.handleMediaDownload(
    { url: cleanVideo, kind: 'dash', ext: 'mp4', videoOnly: true, title: 'Carousel Clip' },
    { url: 'https://www.instagram.com/p/DglSgGCiKhL/', tab: { url: 'https://www.instagram.com/p/DglSgGCiKhL/' } }
  );
  check('confirmed videoOnly Meta DASH hands off with type="dash" and empty audioUrl',
        panelOk === true && posted.length === 1 && posted[0].type === 'dash' && !posted[0].audioUrl,
        JSON.stringify(posted));

  env.ctx.clearTabMedia(88, true);
}

(async () => {
  await testColdStartDownloadAndErase();
  await testWakeupMenusAndAlarm();
  await testContextMenuYouTube();
  await testHeadersFilteringAndVimeoDrm();
  await testSessionHydrationAndTabClose();
  await testYtHeights401AndDedup();
  await testMseProbe();
  await testContentIdleAndPopupPrune();
  await testContentModalVideoHitTest();
  await testExtensionAutoReloadOnNewerVersion();
  await testMpdEnrichmentAndHandoff();
  await testContentXComVideoPinning();
  await testSpaNavUniversalRetention();
  await testUniversalMseProbeAndCorrelation();
  await testSilentMetaDashCarousel();

  console.log(`\n${failures ? 'FAILED' : 'ALL CHECKS PASSED'} (${failures} failing checks)`);
  process.exit(failures ? 1 : 0);
})().catch(e => {
  console.error(e);
  process.exit(1);
});
