'use strict';
// Noctara's interactive SoundCloud sign-in window: a short-lived, isolated Electron process using an ephemeral
// in-memory session (zero cookies, cache or passwords written to disk). Receives network configuration (proxy +
// optional credentials + DoH) over stdin, opens soundcloud.com/signin, waits until SoundCloud sets the
// `oauth_token` cookie, writes one JSON line to stdout, wipes its in-memory storage and exits immediately.
const { app, BrowserWindow, session } = require('electron');
const readline = require('node:readline');

const DEFAULT_SIGNIN_URL = 'https://soundcloud.com/signin';
const DEFAULT_TARGET_HOST = 'soundcloud.com';

function argument(name) {
  const prefix = `--${name}=`;
  const found = process.argv.find((a) => a.startsWith(prefix));
  return found ? found.slice(prefix.length) : undefined;
}

function send(message) {
  process.stdout.write(`${JSON.stringify(message)}\n`);
}

function isAllowedSigninUrl(rawUrl) {
  try {
    const parsed = new URL(rawUrl);
    if (parsed.protocol === 'https:' && (parsed.hostname === 'soundcloud.com' || parsed.hostname.endsWith('.soundcloud.com'))) {
      return true;
    }
    if ((parsed.protocol === 'http:' || parsed.protocol === 'https:') && parsed.hostname === '127.0.0.1') {
      return true;
    }
  } catch {}
  return false;
}

function isPlausibleToken(value) {
  if (typeof value !== 'string' || value.length === 0 || value.length > 4096) return false;
  for (let i = 0; i < value.length; ++i) {
    const code = value.charCodeAt(i);
    if (code < 0x21 || code > 0x7e) return false;
  }
  return true;
}

function matchesHost(domain, targetHost) {
  if (!domain) return false;
  const clean = domain.replace(/^\./, '').toLowerCase();
  const target = targetHost.toLowerCase();
  return clean === target || clean.endsWith(`.${target}`);
}

const userData = argument('noctara-user-data');
if (userData) {
  app.setPath('userData', userData);
  app.setPath('sessionData', userData);
}
app.commandLine.appendSwitch('disk-cache-size', '1');
app.commandLine.appendSwitch('disable-features', 'AutofillServerCommunication,Translate');

const requestedUrl = argument('noctara-signin-url') || DEFAULT_SIGNIN_URL;
const signinUrl = isAllowedSigninUrl(requestedUrl) ? requestedUrl : DEFAULT_SIGNIN_URL;
const targetHost = argument('noctara-signin-host') || DEFAULT_TARGET_HOST;
const windowTitle = argument('noctara-signin-title') || 'Sign in to SoundCloud — Noctara';
const headlessTest = process.argv.includes('--noctara-signin-headless');

let signinWindow = null;
let signinSession = null;
let proxyCredentials = null;
const triedProxyAuth = new Set();
let finished = false;
let resolveConfigured;
const configured = new Promise((resolve) => { resolveConfigured = resolve; });

async function finishWith(message) {
  if (finished) return;
  finished = true;
  send(message);
  try {
    if (signinSession) {
      await signinSession.clearStorageData();
    }
  } catch {}
  try {
    for (const w of BrowserWindow.getAllWindows()) {
      if (!w.isDestroyed()) w.destroy();
    }
  } catch {}
  app.quit();
}

function classifyLoadError(errorCode) {
  // Chromium net error codes: https://source.chromium.org/chromium/chromium/src/+/main:net/base/net_error_list.h
  switch (errorCode) {
    case -111: // ERR_TUNNEL_CONNECTION_FAILED
    case -130: // ERR_PROXY_CONNECTION_FAILED
      return 'proxy_connect';
    case -115: // ERR_PROXY_AUTH_UNSUPPORTED
    case -127: // ERR_PROXY_AUTH_REQUESTED
    case -338: // ERR_INVALID_AUTH_CREDENTIALS
      return 'proxy_auth';
    case -105: // ERR_NAME_NOT_RESOLVED
    case -137: // ERR_NAME_RESOLUTION_FAILED
      return 'dns';
    case -106: // ERR_INTERNET_DISCONNECTED
      return 'offline';
    case -102: // ERR_CONNECTION_REFUSED
      return 'refused';
    case -7:   // ERR_TIMED_OUT
    case -118: // ERR_CONNECTION_TIMED_OUT
      return 'timeout';
    default:
      return 'connection';
  }
}

async function applyNetwork(config) {
  const proxy = (config && config.proxy) || {};
  let proxyConfig = { mode: 'direct' };
  if (proxy.mode === 'system') {
    proxyConfig = { mode: 'system' };
  } else if (proxy.mode === 'manual' && proxy.rules) {
    proxyConfig = { mode: 'fixed_servers', proxyRules: proxy.rules, proxyBypassRules: proxy.bypass || '' };
  }
  await Promise.all([signinSession.setProxy(proxyConfig), session.defaultSession.setProxy(proxyConfig)]);
  proxyCredentials = proxy.username || proxy.password
    ? { username: proxy.username || '', password: proxy.password || '' }
    : null;
  triedProxyAuth.clear();

  const dns = (config && config.dns) || {};
  if (dns.mode === 'doh' && dns.template) {
    app.configureHostResolver({ secureDnsMode: dns.strict ? 'secure' : 'automatic', secureDnsServers: [dns.template] });
  } else {
    app.configureHostResolver({ secureDnsMode: 'off', secureDnsServers: [] });
  }
}

async function checkExistingCookies() {
  if (finished || !signinSession) return;
  try {
    const cookies = await signinSession.cookies.get({ name: 'oauth_token' });
    for (const cookie of cookies) {
      if (matchesHost(cookie.domain, targetHost) && isPlausibleToken(cookie.value)) {
        await finishWith({ type: 'token', value: cookie.value });
        return;
      }
    }
  } catch {}
}

app.on('session-created', (created) => {
  created.setSpellCheckerEnabled(false);
  created.setSpellCheckerDictionaryDownloadURL('http://127.0.0.1:9/');
});

app.on('login', (event, _webContents, _details, authInfo, callback) => {
  if (!authInfo || !authInfo.isProxy) return;
  event.preventDefault();
  configured.then(() => {
    if (!proxyCredentials) {
      callback();
      return;
    }
    const key = `${authInfo.host || ''}:${authInfo.port || 0}|${authInfo.realm || ''}|${proxyCredentials.username}`;
    if (triedProxyAuth.has(key)) {
      callback();
      return;
    }
    triedProxyAuth.add(key);
    callback(proxyCredentials.username, proxyCredentials.password);
  });
});

// Shut down cleanly when Noctara closes stdin (user cancelled or app quit).
const rl = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });
rl.on('line', (line) => {
  if (!line.trim()) return;
  let message;
  try {
    message = JSON.parse(line);
  } catch {
    return;
  }
  if (message.type === 'configure') {
    app.whenReady().then(async () => {
      try {
        await applyNetwork(message);
      } catch (err) {
        await finishWith({ type: 'error', code: 'network', detail: String(err) });
        return;
      }
      resolveConfigured();
    });
  } else if (message.type === 'shutdown') {
    void finishWith({ type: 'cancelled' });
  }
});
rl.on('close', () => {
  void finishWith({ type: 'cancelled' });
});

app.whenReady().then(async () => {
  // Ephemeral in-memory partition (no "persist:" prefix): never writes cookies or passwords to disk.
  signinSession = session.fromPartition('noctara-signin', { cache: false });
  // Strip Electron branding from User-Agent so SoundCloud renders the modern sign-in page cleanly.
  const baseUa = signinSession.getUserAgent().replace(/\s*Electron\/\S+/g, '').replace(/\s*noctara\S*/gi, '');
  signinSession.setUserAgent(baseUa);

  signinSession.cookies.on('changed', (_event, cookie, _cause, removed) => {
    if (finished || removed || !cookie) return;
    if (cookie.name === 'oauth_token' && matchesHost(cookie.domain, targetHost) && isPlausibleToken(cookie.value)) {
      void finishWith({ type: 'token', value: cookie.value });
    }
  });

  // Wait up to 3 s for Noctara's initial "configure" message so proxy settings apply before the first navigation.
  let configTimeout = null;
  await Promise.race([
    configured,
    new Promise((resolve) => { configTimeout = setTimeout(resolve, 3000); }),
  ]);
  if (configTimeout !== null) clearTimeout(configTimeout);
  if (finished) return;

  signinWindow = new BrowserWindow({
    width: 520,
    height: 700,
    minWidth: 420,
    minHeight: 540,
    show: !headlessTest,
    autoHideMenuBar: true,
    title: windowTitle,
    webPreferences: {
      session: signinSession,
      sandbox: true,
      contextIsolation: true,
      nodeIntegration: false,
      spellcheck: false,
    },
  });
  signinWindow.setMenu(null);

  // Allow OAuth popups (e.g. Apple/Facebook) inside the exact same ephemeral in-memory session.
  signinWindow.webContents.setWindowOpenHandler(() => ({
    action: 'allow',
    overrideBrowserWindowOptions: {
      width: 520,
      height: 680,
      autoHideMenuBar: true,
      webPreferences: {
        session: signinSession,
        sandbox: true,
        contextIsolation: true,
        nodeIntegration: false,
      },
    },
  }));

  signinWindow.webContents.on('did-finish-load', () => { void checkExistingCookies(); });
  signinWindow.webContents.on('did-navigate', () => { void checkExistingCookies(); });
  signinWindow.webContents.on('did-fail-load', (_event, errorCode, errorDescription, _url, isMainFrame) => {
    if (!isMainFrame || errorCode === -3 || finished) return;  // -3 is ERR_ABORTED (normal redirect)
    void finishWith({ type: 'error', code: classifyLoadError(errorCode), detail: `${errorDescription} (${errorCode})` });
  });
  signinWindow.on('closed', () => {
    signinWindow = null;
    void finishWith({ type: 'cancelled' });
  });

  send({ type: 'ready' });
  try {
    await signinWindow.loadURL(signinUrl);
  } catch (err) {
    if (!finished && (!err || err.code !== 'ERR_ABORTED')) {
      await finishWith({ type: 'error', code: 'connection', detail: String(err) });
    }
  }
});

app.on('window-all-closed', () => {
  void finishWith({ type: 'cancelled' });
});
