'use strict';
// Plays one protected track at a time: hls.js feeds Media Source Extensions, Widevine (EME) decrypts inside the
// CDM. Reports state and position to Noctara; stores nothing.
const audio = document.getElementById('audio');
let hls = null;
let current = '';  // id of the loaded track
let lastPosition = -1;
let wantPlay = false;  // what Noctara asked for last: play once the stream is ready, or stay paused
let pendingSeekSec = null;
let positionTimer = null;

function stopPositionTimer() {
  if (positionTimer !== null) {
    clearInterval(positionTimer);
    positionTimer = null;
  }
}
function startPositionTimer() {
  if (positionTimer === null) {
    positionTimer = setInterval(() => { if (!audio.paused) position(); }, 250);
  }
}

const FATAL_EME_DETAILS = new Set([
  'keySystemNoAccess',
  'keySystemNoSession',
  'keySystemSessionUpdateFailed',
  'keySystemStatusOutputRestricted',
  'keySystemStatusInternalError',
]);

function sanitize(text) {
  return String(text || '').replace(/\?[^\s"'<>)]*/g, '?<redacted>');
}
function emit(message) {
  window.noctara.emit(message);
}
function log(level, message) {
  emit({ type: 'log', level, message: sanitize(message) });
}
function state(value) {
  if (current) emit({ type: 'state', id: current, state: value });
}
function position() {
  if (!current) return;
  const ms = Math.round(audio.currentTime * 1000);
  const durationMs = Number.isFinite(audio.duration) ? Math.round(audio.duration * 1000) : 0;
  if (pendingSeekSec !== null && ms === 0) return;
  if (ms !== lastPosition) {
    lastPosition = ms;
    emit({ type: 'position', id: current, ms, durationMs });
  }
}
function fail(code, detail) {
  if (current) emit({ type: 'error', id: current, code, detail: sanitize(detail) });
}

// A pause or a new load interrupts a pending play() with an AbortError: that is no failure, and a late
// rejection must never be reported against the track loaded since.
function playNow() {
  const id = current;
  audio.play().catch((e) => {
    if (e && e.name === 'AbortError') return;
    if (id === current) fail('media', e);
  });
}

function unload() {
  current = '';
  lastPosition = -1;
  pendingSeekSec = null;
  stopPositionTimer();
  if (hls) {
    hls.destroy();
    hls = null;
  }
  audio.removeAttribute('src');
  audio.load();
}

function applyPendingSeek() {
  if (pendingSeekSec === null || audio.readyState < 1) return;
  const target = pendingSeekSec;
  pendingSeekSec = null;
  audio.currentTime = target;
}

function load(command) {
  unload();
  current = command.id;
  wantPlay = command.autoplay;
  pendingSeekSec = command.startMs > 0 ? command.startMs / 1000 : null;
  audio.volume = Math.max(0, Math.min(1, command.volume));
  if (typeof Hls === 'undefined' || !Hls.isSupported()) {
    fail('unsupported', 'Media Source Extensions are not available');
    return;
  }
  state('loading');
  hls = new Hls({
    enableWorker: false,
    emeEnabled: true,
    // Only what playback needs: no persistent licenses, no stored media.
    drmSystems: { 'com.widevine.alpha': { licenseUrl: command.licenseUrl } },
    drmSystemOptions: { persistentState: 'not-allowed', distinctiveIdentifier: 'not-allowed' },
    licenseXhrSetup: (xhr, url) => {
      const target = new URL(url);
      target.searchParams.set('license_token', command.licenseToken);
      xhr.open('POST', target.toString(), true);
      xhr.setRequestHeader('Content-Type', 'application/octet-stream');
    },
    maxBufferLength: 30,
    maxMaxBufferLength: 60,
    backBufferLength: 30,
    startPosition: command.startMs > 0 ? command.startMs / 1000 : -1,
  });
  hls.on(Hls.Events.ERROR, (_event, data) => {
    const status = data && data.response && data.response.code ? ` (HTTP ${data.response.code})` : '';
    const errMsg = data && data.error && data.error.message ? `: ${data.error.message}` : '';
    const detail = `${data && data.details ? data.details : 'unknown'}${status}${errMsg}`;
    const terminalEme = data && data.type === Hls.ErrorTypes.KEY_SYSTEM_ERROR && FATAL_EME_DETAILS.has(data.details);
    if (!data.fatal && !terminalEme) {
      log('warning', `hls non-fatal ${data.type}: ${detail}`);
      return;
    }
    const code = data.type === Hls.ErrorTypes.KEY_SYSTEM_ERROR ? 'drm'
      : data.type === Hls.ErrorTypes.NETWORK_ERROR ? 'network' : 'media';
    log('error', `hls fatal ${data.type}: ${detail}`);
    fail(code, detail);
    unload();
  });
  hls.loadSource(command.url);
  hls.attachMedia(audio);
  hls.once(Hls.Events.MANIFEST_PARSED, () => {
    log('info', 'hls manifest parsed');
    applyPendingSeek();
    if (wantPlay) playNow();
    else state('paused');
  });
}

audio.addEventListener('loadedmetadata', () => {
  log('info', `audio loadedmetadata (duration=${Number.isFinite(audio.duration) ? Math.round(audio.duration * 1000) : 0} ms)`);
  applyPendingSeek();
});
audio.addEventListener('canplay', () => {
  if (current && wantPlay && audio.paused) playNow();
});
audio.addEventListener('playing', () => {
  log('info', `audio playing at ${Math.round(audio.currentTime * 1000)} ms`);
  startPositionTimer();
  state('playing');
});
audio.addEventListener('pause', () => {
  stopPositionTimer();
  if (hls && !wantPlay) hls.stopLoad();
  if (!audio.ended) state('paused');
});
audio.addEventListener('waiting', () => {
  stopPositionTimer();
  state('buffering');
});
audio.addEventListener('waitingforkey', () => {
  if (current) log('warning', 'audio waitingforkey: waiting for Widevine decryption key');
});
audio.addEventListener('stalled', () => {
  stopPositionTimer();
  if (current) log('warning', `audio stalled at ${Math.round(audio.currentTime * 1000)} ms (readyState=${audio.readyState})`);
});
audio.addEventListener('ended', () => {
  stopPositionTimer();
  position();
  state('ended');
  unload();
});
audio.addEventListener('durationchange', position);
audio.addEventListener('seeked', () => {
  pendingSeekSec = null;
  position();
  if (hls && !wantPlay) hls.stopLoad();
});
audio.addEventListener('error', () => {
  if (!current) return;
  fail('media', audio.error ? audio.error.message || audio.error.code : 'error');
});
window.addEventListener('error', (event) => {
  log('error', `page error: ${event.message || 'unknown'}`);
});
window.addEventListener('unhandledrejection', (event) => {
  log('error', `page unhandledrejection: ${event.reason || 'unknown'}`);
});

window.noctara.onCommand((command) => {
  switch (command.type) {
    case 'load': load(command); break;
    case 'play':
      wantPlay = true;
      // Also before any media data (a paused load whose manifest is parsed): play() then waits for it.
      if (current && hls) {
        hls.startLoad();
        playNow();
      }
      break;
    case 'pause':
      wantPlay = false;
      audio.pause();
      if (hls) hls.stopLoad();
      break;
    case 'seek':
      if (hls) hls.startLoad();
      if (audio.readyState >= 1) {
        pendingSeekSec = null;
        audio.currentTime = command.ms / 1000;
        position();
      } else {
        pendingSeekSec = command.ms / 1000;
      }
      break;
    case 'volume': audio.volume = Math.max(0, Math.min(1, command.value)); break;
    case 'stop': unload(); break;
    default: break;
  }
});
window.noctara.ready();
