/* wMBusScope web UI – vanilla JS, no external dependencies. */
'use strict';

const API = '/api/v1';
const S = {
  token: null, access: 'open', tokenAuth: true, ws: null, wsState: 'offline', wsRetry: 0, route: '', timers: [],
  status: null, telegrams: [], paused: false, uiDropped: 0, lastSeq: 0, bootId: null,
  meters: [], devices: [], devSort: { key: 'last_seen_ms_ago', dir: 1 }, devFilter: { q: '', medium: '', own: '', man: '', enc: '', lvl: '' }, compat: { q: '', cls: '', lvl: '', off: 0 },
  sort: { key: 'name', dir: 1 }, filter: { meter: '', mode: '', crc: '' },
};
const MAX_TELEGRAMS = 200;

/* ---------- helpers ---------- */
const $ = (sel, root = document) => root.querySelector(sel);
const esc = (v) => String(v ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
const fmtMs = (ms) => {
  if (ms == null) return '–';
  const s = Math.floor(ms / 1000);
  if (s < 60) return s + ' s';
  if (s < 3600) return Math.floor(s / 60) + ' min ' + (s % 60) + ' s';
  if (s < 86400) return Math.floor(s / 3600) + ' h ' + Math.floor((s % 3600) / 60) + ' min';
  return Math.floor(s / 86400) + ' d ' + Math.floor((s % 86400) / 3600) + ' h';
};
const fmtNum = (n) => (n == null ? '–' : Number(n).toLocaleString('de-DE'));
// German decimal comma for measured values (0.9.14: "-55.5 dBm" / "868.950 MHz" were English).
const fmtDbm = (v) => (v == null ? '–' : Number(v).toLocaleString('de-DE', { maximumFractionDigits: 1 }) + ' dBm');
const fmtMHz = (hz) => (hz == null ? '–' : (hz / 1e6).toLocaleString('de-DE', { minimumFractionDigits: 3, maximumFractionDigits: 3 }) + ' MHz');
const fmtHz = (hz) => (hz == null || hz === 0 ? '–' : hz >= 1000 ? (hz / 1000).toLocaleString('de-DE', { maximumFractionDigits: 1 }) + ' kHz' : fmtNum(hz) + ' Hz');
const modesDe = (m) => String(m || '').split(',').filter(Boolean).join(' + ') || '–';
const pill = (text, cls) => `<span class="pill ${cls || ''}">${esc(text)}</span>`;
const ico = (n) => `<svg class="i" aria-hidden="true"><use href="#i-${n}"/></svg>`;
function toast(msg, ms = 3500) {
  const t = document.createElement('div');
  t.className = 'toast';
  t.setAttribute('role', 'status');
  t.textContent = msg;
  document.body.appendChild(t);
  setTimeout(() => t.remove(), ms);
}
/* Periodic page refresh. Paused while the tab is hidden (no load on the
   device from background tabs); runs once at once when the tab is shown again. */
function every(ms, fn) {
  fn();
  const run = () => { if (!document.hidden) fn(); };
  S.timers.push({ id: setInterval(run, ms), fn });
}
function clearTimers() {
  S.timers.forEach((t) => clearInterval(t.id));
  S.timers = [];
}

/* ---------- API ---------- */
class ApiError extends Error {
  constructor(status, body) {
    super((body && body.error && body.error.message) || ('HTTP ' + status));
    this.status = status;
    this.code = body && body.error && body.error.code;
  }
}
/* At most 2 requests at the same time: every request costs the device a TCP
   connection plus response buffers, 8 parallel ones at page load exceeded
   the free RAM of boards without PSRAM (503 wave, PLAN_HARDWARE 0.4). */
const NET = { active: 0, max: 2, wait: [] };
function netAcquire() {
  if (NET.active < NET.max) { NET.active++; return Promise.resolve(); }
  return new Promise((res) => NET.wait.push(res));
}
function netRelease() {
  const next = NET.wait.shift();
  if (next) next(); else NET.active--;
}
async function api(method, path, body, retried, busy) {
  const opt = { method, headers: {} };
  if (S.token) opt.headers.Authorization = 'Bearer ' + S.token;
  if (body !== undefined) {
    opt.headers['Content-Type'] = 'application/json';
    opt.body = JSON.stringify(body);
  }
  await netAcquire();
  const ctl = new AbortController();
  const to = setTimeout(() => ctl.abort(), 8000);
  opt.signal = ctl.signal;
  let r;
  let j = null;
  try {
    try {
      r = await fetch(API + path, opt);
    } catch (e) {
      throw new ApiError(0, { error: { message: 'Gerät nicht erreichbar' } });
    }
    try { j = await r.json(); } catch (e) {
      // A truncated or stalled response (device ran out of send buffers)
      // must not pass as an empty success.
      if (r.ok) throw new ApiError(0, { error: { message: ctl.signal.aborted ? 'Antwort unvollständig (Zeitüberschreitung)' : 'Antwort unvollständig' } });
    }
  } finally {
    clearTimeout(to);
    netRelease();
  }
  if (r.status === 401) {
    if (S.access === 'open' && !retried) {
      // Critical action: ask for the token once, then retry.
      const t = await askToken();
      if (t) return api(method, path, body, true);
      throw new ApiError(401, { error: { message: 'Abgebrochen – für diese Aktion ist das API-Token nötig.' } });
    }
    if (S.access === 'open') { forgetToken(); throw new ApiError(401, j); }
    logout('Token ungültig oder abgelaufen.');
    throw new ApiError(401, j);
  }
  // 503 = the device refused the request for lack of free RAM (e.g. while
  // the browser loads the web files in parallel): retry a few times.
  if (r.status === 503 && method === 'GET' && (busy || 0) < 4) {
    await new Promise((res) => setTimeout(res, 600 + 600 * (busy || 0)));
    return api(method, path, body, retried, (busy || 0) + 1);
  }
  if (!r.ok) throw new ApiError(r.status, j);
  return j;
}

/* ---------- auth ---------- */
function loadToken() {
  try { S.token = sessionStorage.getItem('ms_token') || localStorage.getItem('ms_token'); } catch (e) { S.token = null; }
}
/* In-page dialog. opts: {title, text, html, input: {label, value, maxlength, placeholder},
   ok, cancel, danger, extra: {label, value, danger}}. Resolves to the input
   value (string), true (no input), the extra button's value, or null. */
function dialog(opts) {
  return new Promise((resolve) => {
    const d = document.createElement('div');
    d.className = 'modal-back';
    const inp = opts.input;
    d.innerHTML = `<form class="panel modal" role="dialog" aria-modal="true" aria-labelledby="dlg-h">
      <h2 id="dlg-h">${esc(opts.title || '')}</h2>
      ${opts.text ? `<p class="small">${esc(opts.text)}</p>` : ''}${opts.html || ''}
      ${inp ? `<label for="dlg-in">${esc(inp.label || '')}</label><input id="dlg-in" type="${inp.type || 'text'}" autocomplete="off" spellcheck="false" maxlength="${inp.maxlength || 64}" value="${esc(inp.value || '')}" placeholder="${esc(inp.placeholder || '')}">` : ''}
      <div class="row" style="margin-top:12px"><button class="${opts.danger ? 'danger' : 'primary'}">${esc(opts.ok || 'OK')}</button>
        <button type="button" id="dlg-cancel">${esc(opts.cancel || 'Abbrechen')}</button>
        ${opts.extra ? `<span style="flex:1"></span><button type="button" id="dlg-extra" class="${opts.extra.danger ? 'danger' : ''}">${esc(opts.extra.label)}</button>` : ''}</div></form>`;
    document.body.appendChild(d);
    const close = (v) => { d.remove(); resolve(v); };
    const first = d.querySelector('#dlg-in') || d.querySelector('button');
    first.focus();
    if (inp) d.querySelector('#dlg-in').select();
    d.querySelector('#dlg-cancel').onclick = () => close(null);
    const ex = d.querySelector('#dlg-extra');
    if (ex) ex.onclick = () => close(opts.extra.value);
    d.onclick = (e) => { if (e.target === d) close(null); };
    d.onkeydown = (e) => { if (e.key === 'Escape') close(null); };
    d.querySelector('form').onsubmit = (e) => { e.preventDefault(); close(inp ? d.querySelector('#dlg-in').value : true); };
  });
}
const confirmDlg = (title, text, ok, danger) => dialog({ title, text, ok: ok || 'OK', danger });

function forgetToken() {
  try { sessionStorage.removeItem('ms_token'); localStorage.removeItem('ms_token'); } catch (e) { /* ignore */ }
  S.token = null;
}
function askToken() {
  return new Promise((resolve) => {
    const d = document.createElement('div');
    d.className = 'modal-back';
    d.innerHTML = `<form class="panel modal" role="dialog" aria-modal="true" aria-labelledby="tk-h">
      <h2 id="tk-h">API-Token erforderlich</h2>
      <p class="small">Diese Aktion (WLAN ändern, Netzwerk zurücksetzen, Neustart, Zugriffsmodus) ist zusätzlich geschützt.
      Token anzeigen per USB: <code>python tools/wmbusscope.py auth show</code></p>
      <input type="password" id="tk-in" required minlength="32" maxlength="32" autocomplete="current-password" aria-label="API-Token">
      <label><input type="checkbox" id="tk-rem"> auf diesem Gerät merken</label>
      <div class="row" style="margin-top:10px"><button class="primary">Weiter</button><button type="button" id="tk-cancel">Abbrechen</button></div></form>`;
    document.body.appendChild(d);
    const close = (v) => { d.remove(); resolve(v); };
    d.querySelector('#tk-in').focus();
    d.querySelector('#tk-cancel').onclick = () => close(null);
    d.onkeydown = (e) => { if (e.key === 'Escape') close(null); };
    d.querySelector('form').onsubmit = (e) => {
      e.preventDefault();
      S.token = d.querySelector('#tk-in').value.trim();
      try { (d.querySelector('#tk-rem').checked ? localStorage : sessionStorage).setItem('ms_token', S.token); } catch (err) { /* ignore */ }
      close(S.token);
    };
  });
}
function logout(msg) {
  try { sessionStorage.removeItem('ms_token'); localStorage.removeItem('ms_token'); } catch (e) { /* ignore */ }
  S.token = null;
  if (S.ws) S.ws.close();
  renderLogin(msg);
}
function renderLogin(msg) {
  clearTimers();
  $('#title').textContent = 'Anmelden';
  $('#view').innerHTML = `
    <div class="panel" style="max-width:460px">
      <h2>API-Token</h2>
      ${msg ? `<div class="notice warn">${esc(msg)}</div>` : ''}
      <div class="notice">Das Gerät ist auf „Token erforderlich“ eingestellt. Gerade eine WLAN-Änderung gemacht? Nach der Anmeldung erscheint die Bestätigung automatisch – das Gerät wartet darauf und fällt sonst nach Ablauf der Frist zurück.</div>
      <p class="small muted">Das Token wird nur per USB ausgegeben:
      <code>python tools/wmbusscope.py auth fetch</code> speichert es lokal,
      <code>auth show</code> zeigt es an. Es wird nie über das Netzwerk übertragen, außer bei der Anmeldung hier.</p>
      <form id="login">
        <label for="tok">Token (32 Zeichen)</label>
        <input id="tok" autocomplete="current-password" type="password" required minlength="32" maxlength="32">
        <label><input type="checkbox" id="remember"> auf diesem Gerät merken</label>
        <div class="row" style="margin-top:10px"><button class="primary">Anmelden</button></div>
      </form>
    </div>`;
  $('#login').onsubmit = async (e) => {
    e.preventDefault();
    S.token = $('#tok').value.trim();
    try {
      await api('GET', '/status');
      try { ($('#remember').checked ? localStorage : sessionStorage).setItem('ms_token', S.token); } catch (err) { /* ignore */ }
      start();
    } catch (err) {
      if (err.status !== 401) renderLogin('Anmeldung fehlgeschlagen: ' + err.message);
    }
  };
}

/* ---------- live WebSocket ----------
   The device holds at most 2 live views (RAM). Lifecycle (PLAN_HARDWARE 0.3):
   - hidden tab: connection closed after 10 s, reopened when shown again;
   - displaced by a newer view (close code 4001): no automatic reconnect,
     the pill offers "fortsetzen" (otherwise views displace each other in a loop);
   - other failures: reconnect with backoff, reset only after 30 s stable. */
const WS_OTHER_VIEW = 4001;
const WS = { timer: null, stable: null, hidden: null, connecting: false };
function wsSchedule() {
  clearTimeout(WS.timer);
  WS.timer = setTimeout(connectWs, Math.min(30000, 1000 * 2 ** S.wsRetry++));
}
async function connectWs() {
  clearTimeout(WS.timer);
  if (S.access === 'token' && !S.token) return;
  if (S.ws || WS.connecting) return;
  if (document.hidden) { S.wsState = 'hidden'; setLive('pausiert', '', 'Live-Ansicht ruht, solange der Tab im Hintergrund ist.'); return; }
  WS.connecting = true;
  setLive('verbinde…', '');
  try {
    const t = await api('POST', '/ws/ticket');
    const proto = location.protocol === 'https:' ? 'wss' : 'ws';
    const ws = new WebSocket(`${proto}://${location.host}/ws/live?ticket=${encodeURIComponent(t.ticket)}`);
    S.ws = ws;
    S.wsState = 'connecting';
    ws.onopen = () => {
      S.wsState = 'live';
      setLive('live', 'ok');
      clearTimeout(WS.stable);
      WS.stable = setTimeout(() => { S.wsRetry = 0; }, 30000);
    };
    ws.onclose = (ev) => {
      clearTimeout(WS.stable);
      if (S.ws === ws) S.ws = null;
      if (ev.code === WS_OTHER_VIEW) {
        S.wsState = 'displaced';
        setLive('pausiert – fortsetzen', 'warn', 'Eine andere Ansicht (Tab oder Gerät) nutzt die Live-Verbindung. Klicken zum Fortsetzen.');
        return;
      }
      if (S.wsState === 'hidden') return;  // closed on purpose (tab in background)
      S.wsState = 'offline';
      setLive('offline', 'err');
      wsSchedule();
    };
    ws.onmessage = (m) => { try { onEvent(JSON.parse(m.data)); } catch (e) { /* ignore */ } };
  } catch (e) {
    S.wsState = 'offline';
    setLive('offline', 'err');
    wsSchedule();
  } finally {
    WS.connecting = false;
  }
}
function resumeWs() {
  S.wsRetry = 0;
  connectWs();
}
document.addEventListener('visibilitychange', () => {
  clearTimeout(WS.hidden);
  if (document.hidden) {
    WS.hidden = setTimeout(() => {
      if (!document.hidden && S.ws) return;
      clearTimeout(WS.timer);
      S.wsState = 'hidden';
      if (S.ws) S.ws.close(1000);
      setLive('pausiert', '', 'Live-Ansicht ruht, solange der Tab im Hintergrund ist.');
    }, 10000);
  } else {
    if (!S.ws) resumeWs();
    S.timers.forEach((t) => t.fn());  // catch up the periodic page refresh
  }
});
function setLive(text, cls, title) {
  const p = $('#live-pill');
  p.textContent = text;
  p.className = 'pill ' + cls;
  p.title = title || 'Live-Verbindung zum Gerät';
  const click = S.wsState === 'displaced' || S.wsState === 'offline';
  p.style.cursor = click ? 'pointer' : '';
  if (click) { p.setAttribute('role', 'button'); p.tabIndex = 0; } else { p.removeAttribute('role'); p.removeAttribute('tabindex'); }
}
async function onEvent(ev) {
  if (ev.boot_id && S.bootId && ev.boot_id !== S.bootId) {
    toast('Gerät wurde neu gestartet – Daten neu geladen.');
    S.telegrams = [];
    S.lastSeq = 0;
  }
  if (ev.boot_id) S.bootId = ev.boot_id;
  if (ev.type === 'hello') {
    // Only fetch what this view has not seen yet (PLAN_HARDWARE 0.2).
    if ((ev.data && ev.data.newest_telegram_seq) > S.lastSeq) await backfill();
  } else if (ev.type === 'telegram') {
    addTelegram(ev.data);
    if (S.route === 'dashboard') dashboardSoon();  // own meter heard: counts and values changed
  } else if (ev.type === 'gap') {
    toast(`Lücke im Live-Stream: Telegramme ${ev.data.missed_from_seq}–${ev.data.missed_to_seq} nicht mehr im Puffer.`);
  } else if (ev.type === 'status') {
    S.status = ev.data;
    updateRadioPill(ev.data);
    updateMqttPill(ev.data.mqtt_state);
    if (S.route === 'dashboard') renderDashboardLive();
  }
}
/* Load telegrams newer than S.lastSeq. brief=1: header fields and raw HEX
   only, as in the live event (~1.0 KB instead of ~2.6 KB per telegram); the
   detail view loads the full telegram (PLAN_HARDWARE 0.1). Small pages keep
   the device's peak RAM low. One run at a time. */
let backfillRun = null;
function backfill() {
  if (!backfillRun) backfillRun = backfillPages().finally(() => { backfillRun = null; });
  return backfillRun;
}
async function backfillPages() {
  const PAGE = 4;
  try {
    let after = S.lastSeq;
    for (let got = 0; got < MAX_TELEGRAMS;) {
      const r = await api('GET', `/telegrams?after_seq=${after}&limit=${PAGE}&brief=1`);
      if (r.gap && after) toast('Seit der letzten Verbindung wurden Telegramme aus dem Puffer verdrängt.');
      r.items.forEach(addTelegram);
      got += r.items.length;
      if (r.items.length < PAGE) break;
      after = r.items[r.items.length - 1].seq;
      if (after >= r.newest_seq) break;
    }
  } catch (e) { /* shown elsewhere */ }
}
function addTelegram(t) {
  if (t.seq <= S.lastSeq && S.telegrams.some((x) => x.seq === t.seq)) return;
  S.lastSeq = Math.max(S.lastSeq, t.seq);
  S.telegrams.push(t);
  S.telegrams.sort((a, b) => a.seq - b.seq);
  if (S.telegrams.length > MAX_TELEGRAMS) S.telegrams.splice(0, S.telegrams.length - MAX_TELEGRAMS);
  if (S.route === 'telegrams' && !S.paused) renderTelegramTable();
  if (S.route === 'telegrams' && S.paused) { S.uiDropped++; const c = $('#paused-count'); if (c) c.textContent = S.uiDropped; }
}
function updateMqttPill(state) {
  const p = $('#mqtt-pill');
  if (!p) return;
  if (!state || state === 'disabled') { p.hidden = true; return; }
  const map = { connected: ['MQTT', 'ok'], connecting: ['MQTT verbindet', 'warn'], waiting_network: ['MQTT wartet', 'warn'], error: ['MQTT getrennt', 'err'] };
  const [t, c] = map[state] || ['MQTT ' + state, ''];
  p.hidden = false;
  p.textContent = t;
  p.className = 'pill ' + c;
  p.title = 'MQTT-Broker: ' + ({ connected: 'verbunden', connecting: 'Verbindungsaufbau', waiting_network: 'wartet auf WLAN', error: 'nicht verbunden' }[state] || state);
}
function updateRadioPill(st) {
  const p = $('#radio-pill');
  if (!st) return;
  const map = { scanning: ['Funk: Empfang', 'ok'], stopped: ['Funk: gestoppt', 'warn'], error: ['Funk: Fehler', 'err'], reconfiguring: ['Funk: Umschalten', 'warn'] };
  const [t, c] = map[st.state] || ['Funk: ' + st.state, ''];
  p.textContent = t;
  p.className = 'pill ' + c;
}

/* ---------- router ---------- */
const ROUTES = {
  dashboard: ['Dashboard', renderDashboard], meters: ['Eigene Zähler', renderMeters], devices: ['Geräte in Reichweite', renderDevices],
  telegrams: ['Live-Telegramme', renderTelegrams], radio: ['Funkkonfiguration', renderRadio],
  stats: ['Analyse und Statistik', renderStats], network: ['Netzwerk', renderNetwork],
  captures: ['Aufzeichnung', renderStorage], history: ['Verbrauchsverlauf', renderHistory], mail: ['E-Mail-Berichte', renderMail],
  fbh: ['Fußbodenheizung', renderFbh], mqtt: ['MQTT / Home Assistant', renderMqtt], display: ['Display und LED', renderDisplay],
  system: ['System und Diagnose', renderSystem], compat: ['Kompatibilität', renderCompat], help: ['Hilfe', renderHelp], info: ['Info', renderInfo],
};
function route() {
  if (S.access === 'token' && !S.token) return renderLogin();
  clearTimers();
  const name = (location.hash.replace(/^#\//, '') || 'dashboard').split('?')[0];
  const r = ROUTES[name] || ROUTES.dashboard;
  S.route = ROUTES[name] ? name : 'dashboard';
  $('#title').textContent = r[0];
  document.querySelectorAll('#nav a, #tabbar a').forEach((a) => {
    const on = a.getAttribute('href') === '#/' + S.route;
    a.classList.toggle('active', on);
    if (on) a.setAttribute('aria-current', 'page'); else a.removeAttribute('aria-current');
  });
  document.title = r[0] + ' · wMBusScope';
  closeMenu();
  $('#view').innerHTML = '<p class="muted">Lade…</p>';
  r[1]().catch((e) => { $('#view').innerHTML = `<div class="notice err">Fehler: ${esc(e.message)}</div>`; });
}


/* ---------- Fußbodenheizung (FHZ-Monitor, Fork-Erweiterung) ---------- */
const FBH_STATE = { ok: ['ok', 'ok'], missing: ['nicht gefunden', 'err'], error: ['Lesefehler', 'err'], waiting: ['wartet', ''] };
const fbhT = (v, u = '°C') => (v == null ? '–' : Number(v).toLocaleString('de-DE', { minimumFractionDigits: 1, maximumFractionDigits: 2 }) + ' ' + u);
async function renderFbh() {
  const f = await api('GET', '/fbh');
  if (!f.available) {
    $('#view').innerHTML = `<div class="notice">Diese Firmware enthält die Fußbodenheizungs-Erweiterung nicht (${esc(f.reason || '')}). Sie ist Teil des Builds <span class="mono">heltec_v4_fbh</span>.</div>`;
    return;
  }
  const cfg = f.config;
  const romOpts = (sel) => '<option value="">– keiner –</option>' + cfg.sensors.map((x) => `<option value="${esc(x.rom)}" ${x.rom === sel ? 'selected' : ''}>${esc(x.name)}</option>`).join('');
  $('#view').innerHTML = `<div id="fb-root">
    <div class="grid">
      <div class="panel"><div class="panel-head"><h2>Heizkreise</h2><span class="small muted" id="fb-age"></span></div><div class="tablewrap" id="fb-circ"></div></div>
      <div class="panel"><h2>Ventile</h2><div class="tablewrap" id="fb-valves"></div></div>
    </div>
    <div class="panel"><div class="panel-head"><h2>Temperaturfühler</h2><button type="button" id="fb-scan">Busse neu durchsuchen</button></div>
      <div id="fb-buses" class="small muted"></div><div class="tablewrap" id="fb-sens"></div>
      <div id="fb-unassigned"></div></div>
    <form class="panel" id="fb-form" novalidate><h2>Einstellungen</h2>
      <label class="check"><input type="checkbox" id="fb-en" ${cfg.enabled ? 'checked' : ''}> Fühler und Ventile auslesen</label>
      <div class="formgrid"><div><label for="fb-int">Messintervall (s)</label><input id="fb-int" class="short" type="number" min="10" max="600" value="${esc(cfg.interval_s)}"></div></div>
      <fieldset class="group"><legend>Fühler (Name je Adresse)</legend><div class="tablewrap"><table><thead><tr><th>Adresse</th><th>Name</th><th></th></tr></thead><tbody id="fb-cfg-s">
        ${cfg.sensors.map((x, i) => `<tr><td class="mono">${esc(x.rom)}</td><td><input data-s="${i}" maxlength="31" value="${esc(x.name)}"></td><td><button type="button" data-del="${i}">Entfernen</button></td></tr>`).join('')}
      </tbody></table></div></fieldset>
      <fieldset class="group"><legend>Heizkreise (Spreizung = Vorlauf − Rücklauf)</legend><div class="tablewrap"><table><thead><tr><th>Name</th><th>Vorlauf</th><th>Rücklauf</th></tr></thead><tbody>
        ${Array.from({ length: 8 }, (_, i) => { const c = cfg.circuits[i] || { name: '', vl: null, rl: null };
          return `<tr><td><input data-cn="${i}" maxlength="31" value="${esc(c.name)}" placeholder="leer = unbenutzt"></td><td><select data-cv="${i}">${romOpts(c.vl)}</select></td><td><select data-cr="${i}">${romOpts(c.rl)}</select></td></tr>`; }).join('')}
      </tbody></table></div></fieldset>
      <fieldset class="group"><legend>Ventileingänge</legend><div class="tablewrap"><table><thead><tr><th>Kanal</th><th>GPIO</th><th>Name</th><th>Aktiv</th><th>Invertiert</th></tr></thead><tbody>
        ${cfg.valves.map((v, i) => `<tr><td>K${i + 1}</td><td class="mono">${esc(v.gpio)}</td><td><input data-vn="${i}" maxlength="31" value="${esc(v.name)}"></td><td><input type="checkbox" data-vu="${i}" ${v.used ? 'checked' : ''}></td><td><input type="checkbox" data-vi="${i}" ${v.invert ? 'checked' : ''}></td></tr>`).join('')}
      </tbody></table></div></fieldset>
      <div class="actions"><button class="primary">Speichern</button><span class="small muted">Home Assistant übernimmt Namensänderungen automatisch (MQTT-Discovery).</span></div>
    </form></div>`;
  let sensors = cfg.sensors.map((x) => ({ ...x }));
  const draw = (x) => {
    $('#fb-age').textContent = `${fmtNum(x.cycles)} Messzyklen`;
    $('#fb-buses').innerHTML = x.buses.map((b) => `${esc(b.name)}-Bus (GPIO ${esc(b.gpio)}): ${b.presence ? fmtNum(b.found) + ' Fühler gefunden' : '<b>keine Antwort</b>'}`).join(' · ');
    $('#fb-circ').innerHTML = !x.circuits.length ? '<p class="muted">Keine Heizkreise eingerichtet.</p>'
      : `<table><thead><tr><th>Kreis</th><th class="num">Vorlauf</th><th class="num">Rücklauf</th><th class="num">Spreizung</th></tr></thead><tbody>${x.circuits.map((c) =>
        `<tr><td>${esc(c.name)}</td><td class="num">${fbhT(c.vl_c)}</td><td class="num">${fbhT(c.rl_c)}</td><td class="num"><b>${fbhT(c.spread_k, 'K')}</b></td></tr>`).join('')}</tbody></table>`;
    $('#fb-valves').innerHTML = `<table><thead><tr><th>Kanal</th><th>Name</th><th>Zustand</th></tr></thead><tbody>${x.valves.filter((v) => v.used).map((v) =>
      `<tr><td>K${v.channel}</td><td>${esc(v.name)}</td><td>${v.on ? pill('offen', 'ok') : pill('zu')}</td></tr>`).join('')}</tbody></table>`;
    $('#fb-sens').innerHTML = `<table><thead><tr><th>Name</th><th>Bus</th><th class="num">Temperatur</th><th>Status</th><th class="num">CRC-Fehler</th></tr></thead><tbody>${x.sensors.map((s) => {
      const [t, c] = FBH_STATE[s.state] || [s.state, ''];
      return `<tr><td>${esc(s.name)}<div class="small muted mono">${esc(s.rom)}</div></td><td>${esc(s.bus || '–')}</td><td class="num">${fbhT(s.temp_c)}</td><td>${pill(t, c)}</td><td class="num">${fmtNum(s.crc_errors)}</td></tr>`; }).join('')}</tbody></table>`;
    $('#fb-unassigned').innerHTML = !x.unassigned.length ? '' : `<h3>Neue Fühler ohne Namen</h3><p class="small muted">Diese Fühler antworten auf dem Bus, sind aber noch nicht eingetragen.</p>
      <table><tbody>${x.unassigned.map((u) => `<tr><td class="mono">${esc(u.rom)}</td><td>${esc(u.bus)}-Bus</td><td><button type="button" data-add="${esc(u.rom)}" data-bus="${esc(u.bus)}">Übernehmen</button></td></tr>`).join('')}</tbody></table>`;
  };
  draw(f);
  every(5000, async () => { if (S.route === 'fbh') draw(await api('GET', '/fbh')); });
  $('#fb-scan').onclick = async () => { await api('POST', '/fbh/scan'); toast('Suche gestartet – Ergebnis in wenigen Sekunden'); };
  const collect = () => {
    document.querySelectorAll('#fb-cfg-s input[data-s]').forEach((el) => { sensors[+el.dataset.s].name = el.value.trim(); });
    const circuits = [];
    for (let i = 0; i < 8; i++) {
      const n = $(`[data-cn="${i}"]`).value.trim();
      if (n) circuits.push({ name: n, vl: $(`[data-cv="${i}"]`).value || null, rl: $(`[data-cr="${i}"]`).value || null });
    }
    const valves = cfg.valves.map((_, i) => ({ name: $(`[data-vn="${i}"]`).value.trim(), used: $(`[data-vu="${i}"]`).checked, invert: $(`[data-vi="${i}"]`).checked }));
    return { enabled: $('#fb-en').checked, interval_s: +$('#fb-int').value, sensors, circuits, valves };
  };
  const save = async (body) => { await api('PUT', '/fbh', body); toast('Gespeichert'); renderFbh(); };
  $('#fb-root').addEventListener('click', async (e) => {
    const add = e.target.closest('[data-add]'), del = e.target.closest('[data-del]');
    if (add) {
      const body = collect();
      body.sensors.push({ rom: add.dataset.add, name: `${add.dataset.bus} ${add.dataset.add.slice(-6)}` });
      await save(body).catch((er) => toast('Fehler: ' + er.message));
    } else if (del) {
      const body = collect();
      const rom = body.sensors[+del.dataset.del].rom;
      body.sensors.splice(+del.dataset.del, 1);
      body.circuits.forEach((c) => { if (c.vl === rom) c.vl = null; if (c.rl === rom) c.rl = null; });
      await save(body).catch((er) => toast('Fehler: ' + er.message));
    }
  });
  $('#fb-form').onsubmit = async (e) => { e.preventDefault(); await save(collect()).catch((er) => toast('Fehler: ' + er.message)); };
}

/* ---------- Dashboard ---------- */
const SCAN_DE = { scanning: ['Empfang aktiv', 'ok'], stopped: ['gestoppt', 'warn'], error: ['Fehler', 'err'], reconfiguring: ['Umschalten', 'warn'], idle: ['bereit', ''] };
const MQTT_DE = { connected: ['verbunden', 'ok'], connecting: ['verbindet…', 'warn'], waiting_network: ['wartet auf WLAN', 'warn'], error: ['getrennt', 'err'], disabled: ['aus', ''] };
async function renderDashboard() {
  $('#view').innerHTML = `
    <div id="warnings"></div>
    <div class="tiles">
      <div class="tile alt"><div class="lbl">${ico('list')}Eigene Telegramme</div><div class="val" id="k-own">–</div><div class="sub" id="k-own-sub">&nbsp;</div></div>
      <div class="tile"><div class="lbl">${ico('radio')}Telegramme gesamt</div><div class="val" id="k-frames">–</div><div class="sub" id="k-frames-sub">&nbsp;</div></div>
      <a class="tile" href="#/devices"><div class="lbl">${ico('devices')}Geräte in Reichweite</div><div class="val" id="k-dev">–</div><div class="sub">Liste anzeigen →</div></a>
      <div class="tile alt"><div class="lbl">${ico('cpu')}Laufzeit</div><div class="val" id="k-up">–</div><div class="sub" id="k-up-sub">&nbsp;</div></div>
    </div>
    <div class="cols">
      <div>
        <div class="panel"><div class="panel-head"><h2>Verlauf</h2>
          <div class="seg seg-s" role="group" aria-label="Anzeige"><button type="button" data-dm="cons">Verbrauch heute</button><button type="button" data-dm="rssi">Signal</button></div></div>
          <div class="carousel" id="d-car" tabindex="0" aria-roledescription="Karussell" aria-label="Eigene Zähler, zum Wechseln wischen"></div>
          <div class="car-nav" id="d-car-nav" hidden><button type="button" class="car-btn" id="d-car-prev" aria-label="Vorheriger Zähler">‹</button><span id="d-car-dots"></span><button type="button" class="car-btn" id="d-car-next" aria-label="Nächster Zähler">›</button></div></div>
        <div class="panel"><div class="panel-head"><h2>Eigene Zähler</h2><a class="small" href="#/meters">Verwalten</a></div><div id="d-meters" class="tablewrap"></div></div>
      </div>
      <div>
        <div class="panel"><div class="panel-head"><h2>Funk</h2><span id="d-radio-pill"></span></div><div id="d-radio"></div>
          <div class="row" style="margin-top:12px"><button class="primary" id="b-start">Empfang starten</button><button id="b-stop">Empfang stoppen…</button></div></div>
        <div class="panel"><h2>Telegramme je Zähler</h2><div id="d-bars"></div></div>
        <div class="panel"><h2>System</h2><div id="d-sys"></div></div>
      </div>
    </div>`;
  dashCarouselInit();
  $('#b-start').onclick = () => scanCmd('start');
  $('#b-stop').onclick = async () => { if (await confirmDlg('Empfang stoppen', 'Funkempfang wirklich stoppen? Bis zum Start werden keine Telegramme empfangen.', 'Stoppen', true)) scanCmd('stop'); };
  DASH.full = 0;
  every(5000, dashboardTick);
}
/* Dashboard refresh (PLAN_HARDWARE 0.5): with a live connection the status
   arrives every 2 s via WebSocket and a telegram event triggers a refresh;
   the full poll (status, health, meters, devices) then runs every 30 s only.
   Without live connection: full poll every 5 s as before. */
const DASH = { full: 0, soon: null };
/* Chart carousel on the dashboard (0.9.15): one slide per own meter, swipe or
   arrows; "Verbrauch heute" (hourly, from /history?resolution=hour) or the
   signal of the last telegrams. */
const DCAR = { mode: (() => { try { return localStorage.getItem('ms_dash_chart') || 'cons'; } catch (e) { return 'cons'; } })(), idx: 0, hours: {}, meters: [] };
function dashCarouselInit() {
  const car = $('#d-car');
  document.querySelectorAll('[data-dm]').forEach((b) => {
    b.classList.toggle('on', b.dataset.dm === DCAR.mode);
    b.onclick = async () => {
      DCAR.mode = b.dataset.dm;
      try { localStorage.setItem('ms_dash_chart', DCAR.mode); } catch (e) { /* ignore */ }
      document.querySelectorAll('[data-dm]').forEach((x) => x.classList.toggle('on', x === b));
      if (DCAR.mode === 'cons') await loadDashHours(DCAR.meters, !Object.keys(DCAR.hours).length);
      drawDashCarousel(DCAR.meters);
    };
  });
  let t = null;
  car.addEventListener('scroll', () => {
    clearTimeout(t);
    t = setTimeout(() => { DCAR.idx = Math.round(car.scrollLeft / Math.max(1, car.clientWidth)); dashDots(); }, 80);
  }, { passive: true });
  const go = (d) => { const n = car.children.length; if (!n) return; DCAR.idx = (DCAR.idx + d + n) % n; car.scrollTo({ left: DCAR.idx * car.clientWidth, behavior: 'smooth' }); dashDots(); };
  $('#d-car-prev').onclick = () => go(-1);
  $('#d-car-next').onclick = () => go(1);
  car.onkeydown = (e) => { if (e.key === 'ArrowLeft') { e.preventDefault(); go(-1); } else if (e.key === 'ArrowRight') { e.preventDefault(); go(1); } };
}
function dashDots() {
  const n = $('#d-car') ? $('#d-car').children.length : 0;
  $('#d-car-nav').hidden = n < 2;
  $('#d-car-dots').innerHTML = Array.from({ length: n }, (_, i) => `<button type="button" class="dot${i === DCAR.idx ? ' on' : ''}" data-i="${i}" aria-label="Zähler ${i + 1}"${i === DCAR.idx ? ' aria-current="true"' : ''}><i></i></button>`).join('');
  $('#d-car-dots').querySelectorAll('.dot').forEach((d) => { d.onclick = () => { DCAR.idx = +d.dataset.i; $('#d-car').scrollTo({ left: DCAR.idx * $('#d-car').clientWidth, behavior: 'smooth' }); dashDots(); }; });
}
async function loadDashHours(meters, force) {
  // at most once a minute, sooner when a meter sent something new
  const sig = meters.map((x) => x.id + ':' + x.count).join(',');
  if (!force && sig === DCAR.sig && Date.now() - (DCAR.at || 0) < 60000) return;
  DCAR.sig = sig;
  DCAR.at = Date.now();
  for (const x of meters) {
    try { DCAR.hours[x.id] = await api('GET', `/history?meter_id=${encodeURIComponent(x.id)}&resolution=hour`); } catch (e) { DCAR.hours[x.id] = { error: e.message }; }
  }
}
// Water in litres (hourly values are small), other units as they come.
function fmtUse(v, unit, dec) {
  if (v == null) return '–';
  if (unit === 'm3' || unit === 'm³') return fmtNum(Math.round(v * 1000)) + ' L';
  return fmtDec(v, dec) + ' ' + unitDe(unit);
}
function hourChart(h) {
  const rows = h.rows || [];
  const vals = Array.from({ length: 24 }, (_, i) => { const r = rows.find((q) => q.hour === i); return r && r.consumption != null ? Math.max(0, r.consumption) : null; });
  const max = Math.max(0, ...vals.filter((v) => v != null));
  const top = max || 1;
  const now = rows.length ? rows[rows.length - 1].hour : -1;
  return `<div class="vchart vchart-s"><div class="vchart-y"><span>${max ? esc(fmtUse(max, h.unit, h.decimals)) : ''}</span><span>0</span></div>
    <div class="vchart-bars">${vals.map((v, i) => `<div class="vbar${i === now ? ' today' : ''}${i > now ? ' future' : ''}" title="${i}–${i + 1} Uhr: ${i > now ? 'noch nicht erreicht' : v == null ? 'kein Telegramm' : esc(fmtUse(v, h.unit, h.decimals))}${i === now ? ' (bisher)' : ''}"><i style="height:${v == null ? 0 : (100 * v / top).toFixed(1)}%"></i></div>`).join('')}</div>
    <span></span><div class="chart-x small muted"><span>0 Uhr</span><span>6</span><span>12</span><span>18</span><span>24 Uhr</span></div></div>`;
}
function drawDashCarousel(meters) {
  DCAR.meters = meters;
  const car = $('#d-car');
  if (!car) return;
  if (!meters.length) { car.innerHTML = '<p class="muted small">Keine eigenen Zähler eingetragen.</p>'; dashDots(); return; }
  car.innerHTML = meters.map((x) => {
    const name = esc(x.name || x.id);
    if (DCAR.mode === 'rssi') {
      const hist = x.rssi_history_dbm || [];
      const body = hist.length >= 2 ? sparkline(hist, 'dBm')
        : `<p class="muted small">${x.count ? `Erstes Telegramm mit ${esc(fmtDbm(x.last_rssi_dbm))} – der Verlauf erscheint ab dem zweiten.` : 'Seit dem Start noch kein Telegramm von diesem Zähler.'}</p>`;
      return `<div class="slide"><div class="slide-head"><b>${name}</b><span class="muted small">${hist.length >= 2 ? `letzte ${hist.length} Telegramme · zuletzt ${esc(fmtDbm(x.last_rssi_dbm))}` : ''}</span></div>${body}</div>`;
    }
    const h = DCAR.hours[x.id];
    let body, sub = '';
    if (!h) body = '<p class="muted small">Lade…</p>';
    else if (h.error) body = `<p class="muted small">Kein Tagesverlauf: ${esc(h.error)}. Er braucht die Aufzeichnung auf SD-Karte oder im Flash (<a href="#/captures">Aufzeichnung</a>).</p>`;
    else if (!h.rows || !h.rows.length || !h.rows.some((r) => r.consumption != null)) body = '<p class="muted small">Heute noch keine aufgezeichneten Werte. Der Tagesverlauf braucht die eingeschaltete Aufzeichnung (<a href="#/captures">Aufzeichnung</a>).</p>';
    else {
      body = hourChart(h);
      sub = `heute ${esc(fmtUse(h.total, h.unit, h.decimals))}${h.partial ? ' (ab dem ersten Telegramm)' : ''}`;
    }
    return `<div class="slide"><div class="slide-head"><b>${name}</b><span class="muted small">${sub}</span></div>${body}</div>`;
  }).join('');
  if (DCAR.idx >= meters.length) DCAR.idx = 0;
  car.scrollLeft = DCAR.idx * car.clientWidth;
  dashDots();
}
function dashboardTick() {
  if (S.wsState !== 'live' || Date.now() - DASH.full >= 30000) return refreshDashboard();
  return undefined;
}
function dashboardSoon() {
  clearTimeout(DASH.soon);
  DASH.soon = setTimeout(() => { if (S.route === 'dashboard') refreshDashboard().catch(() => {}); }, 1500);
}
async function scanCmd(a) {
  try {
    const r = await api('POST', '/scan/' + a);
    updateRadioPill(r);
    toast(a === 'start' ? 'Empfang läuft.' : 'Empfang gestoppt.');
    refreshDashboard();
  } catch (e) { toast('Fehler: ' + e.message); }
}
async function refreshDashboard() {
  DASH.full = Date.now();
  const [st, h, m] = await Promise.all([api('GET', '/status'), api('GET', '/health'), api('GET', '/meters')]);
  applyStartStatus(st);
  if (S.route !== 'dashboard' || !$('#k-own')) return;  // navigated away meanwhile
  S.status = st.scan;
  S.meters = m.meters;
  updateRadioPill(st.scan);
  updateMqttPill(st.mqtt && st.mqtt.state);
  const sc = st.scan;
  dashboardScan(sc, st.uptime_ms, st.network.sta_connected, st.mqtt && st.mqtt.state);
  const warnText = {
    scan_stopped: 'Funkempfang ist gestoppt.', radio_queue_drops: 'Frames gingen in der internen Queue verloren.',
    fifo_overruns: 'FIFO-Überläufe im Funkchip aufgetreten.', mqtt_disconnected: 'MQTT ist aktiv, aber seit über 5 Minuten nicht mit dem Broker verbunden – Home Assistant erhält keine Werte.',
    time_not_synced: 'Uhrzeit nicht synchronisiert (kein NTP) – Zeitangaben relativ zur Laufzeit.', low_heap: 'Wenig freier Arbeitsspeicher.',
    radio_not_detected: 'Funkchip nicht erkannt.', radio_error: 'Funkchip im Fehlerzustand.',
  };
  $('#warnings').innerHTML = [...h.errors.map((w) => `<div class="notice err">${esc(warnText[w] || w)}</div>`),
    ...h.warnings.map((w) => `<div class="notice warn">${esc(warnText[w] || w)}</div>`)].join('');
  let last = null;
  m.meters.forEach((x) => { if (x.count && (last == null || x.last_seen_ms_ago < last.last_seen_ms_ago)) last = x; });
  const now = Date.now();
  $('#k-own-sub').innerHTML = last ? `zuletzt vor <span data-seen="${now - last.last_seen_ms_ago}">${fmtMs(last.last_seen_ms_ago)}</span>` : 'noch keins seit Start';
  // Course of the day / signal per own meter, one slide each (swipe)
  if (DCAR.mode === 'cons') await loadDashHours(m.meters);
  if (S.route !== 'dashboard' || !$('#d-car')) return;
  drawDashCarousel(m.meters);
  const heard = m.meters.filter((x) => x.count);
  const maxc = Math.max(1, ...heard.map((x) => x.count));
  $('#d-bars').innerHTML = heard.length ? `<div class="bars">${heard.map((x) => `<div class="bar-row"><div class="bar-lbl"><span>${esc(x.name || x.id)}</span><span class="muted">${fmtNum(x.count)}</span></div>
      <div class="bar"><i style="width:${(100 * x.count / maxc).toFixed(1)}%"></i></div></div>`).join('')}</div>` : '<p class="muted small">Noch keine eigenen Telegramme seit dem Start.</p>';
  const [mt, mc] = MQTT_DE[st.mqtt && st.mqtt.state] || ['?', ''];
  $('#d-sys').innerHTML = `<dl class="kv">
    <dt>WLAN</dt><dd>${st.network.sta_connected ? pill('verbunden', 'ok') : pill('nicht verbunden', 'warn')} ${st.network.ap_active ? pill('AP aktiv') : ''}</dd>
    <dt>MQTT</dt><dd>${pill(mt, mc)}</dd>
    <dt>Zeit</dt><dd>${st.network.time_synced ? pill('NTP', 'ok') : pill('nicht synchron', 'warn')}</dd>
    <dt>RAM min.</dt><dd>${fmtBytes(st.heap_8bit_min_free != null ? st.heap_8bit_min_free : st.heap_min_free)} <span class="muted small">(seit Start)</span></dd></dl>`;
  $('#d-meters').innerHTML = !m.meters.length ? '<p class="muted">Keine eigenen Zähler eingetragen. <a href="#/meters">Zähler hinzufügen</a></p>'
    : `<table><thead><tr><th>Zähler</th><th>Stand</th><th>Letzter Empfang</th><th class="hide-sm">Anzahl</th><th class="hide-sm">RSSI</th></tr></thead><tbody>${m.meters.map((x) => `<tr>
      <td>${esc(x.name || '–')}<span class="sub-line mono">${esc(x.id)}</span></td><td>${x.count || x.value != null || x.seeded_from_device_list ? valueCell(x) : '–'}</td>
      <td>${x.last_seen_ms_ago != null ? `vor <span data-seen="${now - x.last_seen_ms_ago}">${fmtMs(x.last_seen_ms_ago)}</span>` : '–'}</td><td class="hide-sm">${fmtNum(x.count)}</td>
      <td class="hide-sm">${fmtDbm(x.last_rssi_dbm)}</td></tr>`).join('')}</tbody></table>`;
  try { const d = await api('GET', '/devices?limit=1'); const k = $('#k-dev'); if (k) k.textContent = d.enabled ? fmtNum(d.total) : 'aus'; } catch (e) { /* ignore */ }
}
/* Scan part of the dashboard: from the full poll or from the WebSocket
   status event (every 2 s). */
function dashboardScan(sc, uptimeMs, staConnected, mqttState) {
  if (!sc || !$('#k-own')) return;
  const tot = sc.crc_ok + sc.crc_fail;
  $('#k-own').textContent = fmtNum(sc.own_frames);
  $('#k-frames').textContent = fmtNum(sc.frames_complete);
  $('#k-frames-sub').textContent = tot ? `CRC gültig ${(100 * sc.crc_ok / tot).toLocaleString('de-DE', { maximumFractionDigits: 1 })} %` : 'alle Sender';
  // Tile: without seconds below 1 h ("28 min 3…" was cut off on tablets); full value as tooltip.
  $('#k-up').textContent = uptimeMs != null && uptimeMs >= 60000 && uptimeMs < 3600000 ? Math.floor(uptimeMs / 60000) + ' min' : fmtMs(uptimeMs);
  $('#k-up').title = fmtMs(uptimeMs);
  $('#k-up-sub').textContent = `WLAN ${staConnected ? 'verbunden' : 'getrennt'} · MQTT ${(MQTT_DE[mqttState] || ['?'])[0]}`;
  const [rt, rc] = SCAN_DE[sc.state] || [sc.state, ''];
  $('#d-radio-pill').innerHTML = pill(rt, rc);
  $('#d-radio').innerHTML = `<dl class="kv">
    <dt>Modi</dt><dd>${esc(modesDe(sc.modes))} <span class="muted small">(Profil ${esc(sc.profile)})</span></dd>
    <dt>Frequenz</dt><dd>${fmtMHz(sc.frequency_hz)}</dd>
    <dt>Empfang seit</dt><dd>${fmtMs(sc.scan_running_ms)}</dd>
    <dt>Lücken</dt><dd>${sc.gaps} (${fmtMs(sc.gap_total_ms)})</dd>
    <dt>CRC ungültig</dt><dd>${fmtNum(sc.crc_fail)} <span class="muted small">(alle Sender)</span></dd></dl>`;
  $('#b-start').disabled = sc.state === 'scanning';
  $('#b-stop').disabled = sc.state !== 'scanning';
  // "vor x s" ages between the full polls
  const now = Date.now();
  document.querySelectorAll('#view [data-seen]').forEach((el) => { el.textContent = fmtMs(now - Number(el.dataset.seen)); });
}
function renderDashboardLive() {
  const s = S.status;
  if (s) dashboardScan(s, s.uptime_ms, s.sta_connected, s.mqtt_state);
}

/* ---------- Meters ---------- */
const EXTRA_DE = {
  volume: 'Volumen', flow: 'Durchfluss', flow_temperature: 'Vorlauftemperatur', return_temperature: 'Rücklauftemperatur',
  temperature_difference: 'Temperaturdifferenz', external_temperature: 'Externe Temperatur', power: 'Leistung',
};
const fmtDateDe = (d) => (d ? d.split('-').reverse().join('.') : null);
const decPlaces = (s) => ((String(s).split('.')[1] || '').length);
const fmtDecStr = (s) => fmtValue(s);  // exact decimal text, German separators
// Additional values of a meter (GET /meters) or of one telegram (detail view).
function meterDetails(x, telegramOnly) {
  const e = x.extras || {};
  const rows = [];
  const num = (v) => v ? `<b>${esc(fmtDecStr(v.value))}</b> ${esc(v.unit || '')}` : '–';
  if (!telegramOnly && x.value != null) {
    rows.push(['Zählerstand', `${num({ value: x.value, unit: x.unit })}${x.value_restored ? ' ' + pill('gespeichert') : ''}`]);
    if (x.value_source) rows.push(['Quelle', x.value_source === 'qds_walk_by' ? 'QUNDIS-Kurztelegramm' : 'Standard-Datensatz']);
  }
  if (e.month_value || e.month_date) {
    const d = e.month_date && fmtDateDe(e.month_date.date);
    rows.push([`Monatswert${d ? ' (' + d + ')' : ''}`, num(e.month_value)]);
    if (!telegramOnly && e.month_value && x.value != null && !x.value_restored && e.month_value.unit === x.unit) {
      const n = Math.max(decPlaces(x.value), decPlaces(e.month_value.value));
      const diff = (Number(x.value) - Number(e.month_value.value)).toFixed(n);
      rows.push([`Verbrauch seit ${d || 'Monatsstichtag'}`, `<b>${esc(fmtDecStr(diff))}</b> ${esc(x.unit)}`]);
    }
  }
  if (e.due_value || e.due_date) {
    const d = e.due_date && fmtDateDe(e.due_date.date);
    rows.push([d ? `Stichtagswert (${d})` : 'Stichtagswert', e.due_date && !e.due_date.date ? `${num(e.due_value)} <span class="small muted">Stichtag im Zähler nicht gesetzt</span>` : num(e.due_value)]);
  }
  Object.keys(EXTRA_DE).forEach((k) => { if (e[k]) rows.push([EXTRA_DE[k], num(e[k])]); });
  if (e.error_date) rows.push(['Fehlerdatum', e.error_date.date ? pill(fmtDateDe(e.error_date.date), 'err') : 'keins gespeichert']);
  const st = x.meter_status;
  if (st) {
    const err = st.permanent_error || st.temporary_error || st.application === 'error' || st.application === 'abnormal';
    rows.push(['Zählerstatus', `${err ? pill(st.permanent_error ? 'dauerhafte Störung' : st.temporary_error ? 'vorübergehende Störung' : 'Fehlermeldung', 'err') : pill('keine Störung', 'ok')} <span class="small muted mono">${esc(st.byte)}</span>`]);
  }
  const b = x.battery;
  if (b) {  // only what the device itself sends, no estimate
    const parts = [];
    if (b.days != null) parts.push(b.days >= 730 ? `noch ca. ${Math.round(b.days / 365)} Jahre` : b.days >= 60 ? `noch ca. ${Math.round(b.days / 30.4)} Monate` : `noch ${b.days} Tage`);
    if (b.percent != null) parts.push(`${b.percent} %`);
    if (b.voltage != null) parts.push(`${fmtDecStr(b.voltage)} V`);
    const alarm = b.warning ? pill('Batterie schwach', 'err') : (b.sources || []).length ? pill('kein Batteriealarm', 'ok') : '';
    rows.push(['Batterie', `${alarm} ${esc(parts.join(' · '))}`.trim()]);
  }
  const mf = x.meter_flags;
  if (mf && mf.text) rows.push(['Herstellerstatus', `${mf.text === 'OK' ? pill('OK', 'ok') : pill(mf.text, 'warn')} <span class="small muted mono">${esc(mf.value)}</span>`]);
  if (!telegramOnly && x.meter_time) { const [dd, tt] = x.meter_time.split('T'); rows.push(['Zähleruhr', esc(fmtDateDe(dd) + (tt ? ' ' + tt : ''))]); }
  if (!rows.length) return '<p class="small muted">Noch keine Zusatzwerte – sie erscheinen mit dem nächsten Telegramm.</p>';
  return `<dl class="kv">${rows.map(([k, v]) => `<dt>${esc(k)}</dt><dd>${v}</dd>`).join('')}</dl>`;
}

function meterTable(list, actions) {
  if (!list.length) return '<p class="muted">Keine eigenen Zähler eingetragen. Unter „Eigene Zähler“ hinzufügen.</p>';
  const rows = list.map((x) => `<tr>
    ${actions ? `<td><button data-edit="${esc(x.id)}" aria-label="Zähler ${esc(x.id)} bearbeiten">Bearbeiten</button></td>` : ''}
    <td>${esc(x.name || '–')}</td><td class="mono">${esc(x.id)}</td><td>${x.count || x.value != null || x.seeded_from_device_list ? valueCell(x) : '–'}</td><td>${esc(x.manufacturer || x.manufacturer_filter || '–')}</td>
    <td>${x.device_class ? classCell(x) : esc(MEDIUM_DE[x.device_type_name] || x.device_type_name || '–')}</td><td>${x.last_seen_ms_ago != null ? 'vor ' + fmtMs(x.last_seen_ms_ago) : '–'}</td><td>${fmtNum(x.count)}</td>
    <td>${x.encryption ? encPill(x) : x.security_mode == null ? '–' : x.security_mode === 0 ? pill('unverschlüsselt', 'ok') : pill('Mode ' + x.security_mode + ' · Schlüssel nötig', 'warn')}${actions ? ` <button class="small" data-key="${esc(x.id)}" title="AES-Schlüssel hinterlegen oder entfernen" aria-label="Schlüssel für Zähler ${esc(x.id)}"><svg class="i"><use href="#i-key"/></svg></button>` : ''}</td>
    <td>${fmtDbm(x.last_rssi_dbm)}</td>
    </tr>`).join('');
  const h = (k, t) => `<th class="sort" data-sort="${k}" tabindex="0">${t}</th>`;
  return `<table><thead><tr>${actions ? '<th></th>' : ''}${h('name', 'Name')}${h('id', 'ID')}<th>Stand</th><th>Hersteller</th><th>Gerät</th>${h('last_seen_ms_ago', 'Letzter Empfang')}${h('count', 'Anzahl')}<th>Verschlüsselung</th><th>RSSI</th></tr></thead><tbody>${rows}</tbody></table>`;
}
async function renderMeters() {
  $('#view').innerHTML = `
    <div class="panel"><h2>Zähler hinzufügen</h2>
      <p class="small muted">Für eingetragene Zähler werden Telegramme gespeichert, Statistiken geführt und Rohdaten angezeigt. Alle übrigen Geräte stehen nur mit ihren Kopfdaten unter <a href="#/devices">Geräte in Reichweite</a> – dort lassen sie sich auch direkt übernehmen.</p>
      <form id="addm" class="formgrid">
        <div><label for="m-id">Zählernummer / ID (8 Stellen)</label><input id="m-id" required pattern="[0-9A-Fa-f]{8}" maxlength="8" placeholder="z. B. 12345678"><div class="field-error" id="e-id"></div></div>
        <div><label for="m-man">Hersteller (optional, 3 Buchstaben)</label><input id="m-man" pattern="[A-Za-z]{3}" maxlength="3" placeholder="z. B. QDS"></div>
        <div><label for="m-name">Name (optional)</label><input id="m-name" maxlength="24" placeholder="z. B. Kaltwasser Küche"></div>
        <div style="align-self:start;padding-top:30px"><button class="primary">Zähler hinzufügen</button></div>
      </form></div>
    <div class="panel"><div class="row"><h2 style="flex:1">Eingetragene Zähler</h2><input id="m-search" type="search" placeholder="Name oder ID suchen…" style="max-width:220px" aria-label="Zähler suchen"></div>
      <div id="m-table" class="tablewrap"></div><p class="small muted" id="m-foreign"></p></div>
    <div id="m-details" class="grid"></div>`;
  $('#addm').onsubmit = async (e) => {
    e.preventDefault();
    const id = $('#m-id').value.trim();
    if (!/^[0-9A-Fa-f]{8}$/.test(id)) { $('#e-id').textContent = 'Genau 8 Ziffern (0–9, A–F).'; return; }
    $('#e-id').textContent = '';
    const body = { id };
    if ($('#m-man').value) body.manufacturer = $('#m-man').value;
    if ($('#m-name').value) body.name = $('#m-name').value;
    try { await api('POST', '/meters', body); toast('Zähler hinzugefügt.'); $('#addm').reset(); loadMeters(); } catch (err) { toast('Fehler: ' + err.message); }
  };
  $('#m-search').oninput = drawMeters;
  every(10000, loadMeters);
}
async function editMeter(id, after) {
  const m = (S.meters.find((x) => x.id === id)) || { id, name: '' };
  const r = await dialog({ title: `Zähler ${id} bearbeiten`, input: { label: 'Name (max. 24 Zeichen)', value: m.name || '', maxlength: 24 },
    ok: 'Speichern', extra: { label: 'Aus eigenen Zählern entfernen', value: '__remove__', danger: true } });
  if (r === null) return;
  try {
    if (r === '__remove__') {
      if (!await confirmDlg('Zähler entfernen', `Zähler ${id} aus den eigenen Zählern entfernen? Er bleibt in der Geräteliste sichtbar; gespeicherter Stand und Statistik werden verworfen.`, 'Entfernen', true)) return;
      await api('DELETE', '/meters/' + id);
      toast('Entfernt.');
    } else {
      await api('PUT', '/meters/' + id, { name: r.slice(0, 24) });
      toast('Gespeichert.');
    }
    if (after) after();
  } catch (e) { toast('Fehler: ' + e.message); }
}
async function addMeter(id, man, after) {
  const r = await dialog({ title: `Gerät ${id} hinzufügen`, text: 'Für eigene Zähler werden Telegramme gespeichert, Statistiken geführt und der letzte Stand dauerhaft gesichert.',
    input: { label: 'Name (optional, max. 24 Zeichen)', value: '', maxlength: 24, placeholder: 'z. B. Kaltwasser Küche' }, ok: 'Hinzufügen' });
  if (r === null) return;
  const body = { id };
  if (man) body.manufacturer = man;
  if (r.trim()) body.name = r.trim().slice(0, 24);
  try { await api('POST', '/meters', body); toast('Hinzugefügt.'); if (after) after(); } catch (e) { toast('Fehler: ' + e.message); }
}
async function keyDialog(id, after) {
  const m = S.meters.find((x) => x.id === id) || {};
  const r = await dialog({ title: `AES-Schlüssel für Zähler ${id}`,
    html: `<p class="small">Nur für eigene Zähler mit einem rechtmäßig erhaltenen, gerätespezifischen Schlüssel (z. B. vom Messdienstleister oder Vermieter). Der Schlüssel wird gespeichert, aber nie wieder angezeigt oder über die API ausgegeben. Entschlüsselt werden OMS Security Mode 5, die ELL-Verschlüsselung (AES-CTR, z. B. Kamstrup) und QUNDIS-Kurztelegramme.</p>
      <p class="small">Status: ${m.key_set ? pill('Schlüssel hinterlegt', 'ok') : pill('kein Schlüssel', '')}</p>`,
    input: { label: 'Neuer Schlüssel (32 Hex-Zeichen)', type: 'password', maxlength: 47, placeholder: '00112233445566778899AABBCCDDEEFF' },
    ok: 'Speichern', extra: m.key_set ? { label: 'Schlüssel entfernen', value: '__clear__', danger: true } : null });
  if (r === null) return;
  try {
    if (r === '__clear__') {
      await api('DELETE', `/meters/${id}/key`);
      toast('Schlüssel entfernt.');
    } else {
      const key = r.replace(/[\s:-]/g, '');
      if (!/^[0-9a-fA-F]{32}$/.test(key)) { toast('Der Schlüssel muss aus 32 Hex-Zeichen bestehen.'); return; }
      await api('PUT', `/meters/${id}/key`, { key });
      toast('Schlüssel gespeichert – gilt ab dem nächsten Telegramm.');
    }
    if (after) after();
  } catch (e) { toast('Fehler: ' + e.message); }
}
async function loadMeters() {
  const m = await api('GET', '/meters');
  S.meters = m.meters;
  $('#m-foreign').textContent = `Fremde Frames seit Start (nur Anzahl, keine Kennungen): ${fmtNum(m.foreign_frames_aggregate)}`;
  drawMeters();
}
function drawMeters() {
  const q = ($('#m-search') || { value: '' }).value.toLowerCase();
  const k = S.sort.key, d = S.sort.dir;
  const list = S.meters.filter((x) => !q || (x.name + ' ' + x.id).toLowerCase().includes(q))
    .sort((a, b) => ((a[k] ?? Infinity) > (b[k] ?? Infinity) ? d : -d));
  const el = $('#m-table');
  el.innerHTML = meterTable(list, true);
  el.querySelectorAll('[data-sort]').forEach((th) => {
    const go = () => { S.sort = { key: th.dataset.sort, dir: S.sort.key === th.dataset.sort ? -S.sort.dir : 1 }; drawMeters(); };
    th.onclick = go;
    th.onkeydown = (e) => { if (e.key === 'Enter') go(); };
  });
  el.querySelectorAll('[data-edit]').forEach((b) => { b.onclick = () => editMeter(b.dataset.edit, loadMeters); });
  el.querySelectorAll('[data-key]').forEach((b) => { b.onclick = () => keyDialog(b.dataset.key, loadMeters); });
  const det = $('#m-details');
  if (det) det.innerHTML = list.filter((x) => x.count || x.value != null).map((x) => `<div class="panel meter-card"><h2>${esc(x.name || x.id)}<small class="mono">${esc(x.id)}</small></h2>${meterDetails(x)}</div>`).join('');
}

/* ---------- Devices in range ---------- */
async function renderDevices() {
  $('#view').innerHTML = `
    <div class="panel"><div class="row">
      <input id="dv-q" type="search" placeholder="ID, Hersteller oder Modell…" style="max-width:240px" aria-label="Geräte suchen" value="${esc(S.devFilter.q)}">
      <select id="dv-medium" aria-label="Geräteklasse filtern" style="width:auto"><option value="">alle Gerätearten</option></select>
      <select id="dv-man" aria-label="Hersteller filtern" style="width:auto"><option value="">alle Hersteller</option></select>
      <select id="dv-enc" aria-label="Verschlüsselung filtern" style="width:auto"><option value="">Verschlüsselung: alle</option><option value="plain">unverschlüsselt</option><option value="enc">verschlüsselt</option><option value="unknown">unbekannt</option></select>
      <select id="dv-lvl" aria-label="Unterstützung filtern" style="width:auto"><option value="">Unterstützung: alle</option><option value="4">Decoder vorhanden (ab Stufe 4)</option><option value="3">Modell erkannt (ab Stufe 3)</option><option value="0">nicht identifiziert (Stufe 0–2)</option></select>
      <select id="dv-own" aria-label="Eigene filtern" style="width:auto"><option value="">alle Geräte</option><option value="own">nur eigene</option><option value="foreign">nur nicht eigene</option></select>
      <span style="flex:1"></span>
      <label class="check" style="margin:0"><input type="checkbox" id="dv-en"> Geräte in Reichweite erfassen</label>
      <button id="dv-clear">Liste leeren…</button></div>
      <p class="small muted" id="dv-info"></p>
      <div id="dv-table" class="tablewrap"></div><div class="pager" id="dv-pager"></div></div>`;
  S.devShow = DEV_PAGE;
  const refilter = () => { S.devShow = DEV_PAGE; drawDevices(); };
  $('#dv-q').oninput = () => { S.devFilter.q = $('#dv-q').value; refilter(); };
  $('#dv-own').value = S.devFilter.own;
  $('#dv-own').onchange = () => { S.devFilter.own = $('#dv-own').value; refilter(); };
  $('#dv-medium').onchange = () => { S.devFilter.medium = $('#dv-medium').value; refilter(); };
  ['man', 'enc', 'lvl'].forEach((k) => { const el = $('#dv-' + k); el.value = S.devFilter[k]; el.onchange = () => { S.devFilter[k] = el.value; refilter(); }; });
  $('#dv-en').onchange = async () => {
    try { await api('PUT', '/discovery', { enabled: $('#dv-en').checked }); loadDevices(); } catch (e) { toast('Fehler: ' + e.message); }
  };
  $('#dv-clear').onclick = async () => {
    if (!await confirmDlg('Liste leeren', 'Alle Geräte aus der Liste entfernen? Eigene Zähler bleiben erhalten; die Liste füllt sich mit dem Empfang wieder.', 'Leeren')) return;
    try { await api('DELETE', '/devices'); loadDevices(); } catch (e) { toast('Fehler: ' + e.message); }
  };
  // Up to 24 requests per refresh: every 30 s and not in background tabs
  // (the device has ~30 KB free RAM for all web clients together).
  every(30000, () => { if (!document.hidden || !S.devices.length) return loadDevices(); });
}
// Long lists (hundreds of devices in apartment buildings) in pages of 50 rows.
const DEV_PAGE = 50;
async function loadDevices() {
  let all = [], off = 0, meta = null;
  for (let i = 0; i < 25; i++) {
    const r = await api('GET', `/devices?offset=${off}&limit=8`);
    meta = r;
    all = all.concat(r.devices);
    off += r.devices.length;
    if (!r.devices.length || off >= r.total) break;
  }
  S.devices = all;
  if (!$('#dv-table')) return;
  $('#dv-en').checked = meta.enabled;
  $('#dv-info').textContent = meta.enabled
    ? `${all.length} Geräte seit dem letzten Start (max. ${meta.capacity}${meta.evicted ? ', ' + meta.evicted + ' älteste verdrängt' : ''}). Nur im RAM, nach Neustart leer. Werte nur aus unverschlüsselten Telegrammen (letzter empfangener Stand).`
    : 'Geräteliste ist ausgeschaltet – es werden nur eigene Zähler verarbeitet.';
  const sel = $('#dv-medium');
  const media = [...new Set(all.map((d) => d.device_class || d.device_type_name))].sort((a, b) => classDe(a).localeCompare(classDe(b)));
  const cur = S.devFilter.medium;
  sel.innerHTML = '<option value="">alle Gerätearten</option>' + media.map((m) => `<option value="${esc(m)}">${esc(classDe(m))}</option>`).join('');
  sel.value = media.includes(cur) ? cur : '';
  const ms = $('#dv-man');
  const mans = [...new Set(all.map((d) => d.manufacturer || d.manufacturer_code || '?'))].sort();
  const name = (c) => { const d = all.find((x) => (x.manufacturer || x.manufacturer_code) === c); return d && d.manufacturer_name ? `${c} – ${d.manufacturer_name}` : c; };
  ms.innerHTML = '<option value="">alle Hersteller</option>' + mans.map((m) => `<option value="${esc(m)}">${esc(name(m))}</option>`).join('');
  ms.value = mans.includes(S.devFilter.man) ? S.devFilter.man : '';
  drawDevices();
}
const MEDIUM_DE = { water: 'Wasser', cold_water: 'Kaltwasser', warm_water: 'Warmwasser', hot_water: 'Heißwasser', heat: 'Wärme', gas: 'Gas',
  electricity: 'Strom', heat_cost_allocator: 'Heizkostenverteiler', smoke_detector: 'Rauchmelder', room_sensor: 'Raumsensor', heat_inlet: 'Wärme (Vorlauf)',
  cooling_outlet: 'Kälte (Rücklauf)', cooling_inlet: 'Kälte (Vorlauf)', heat_cooling: 'Wärme/Kälte', oil: 'Öl', other: 'sonstiges', unknown: 'unbekannt',
  radio_converter_meter_side: 'Funkkonverter (Zähler)', radio_converter_system_side: 'Funkkonverter (System)', gas_detector: 'Gasmelder',
  communication_controller: 'Kommunikationsgerät', unidirectional_repeater: 'Repeater (unidirektional)', bidirectional_repeater: 'Repeater (bidirektional)',
  dual_water: 'Warm-/Kaltwasser', pressure: 'Druck', ad_converter: 'A/D-Wandler', breaker: 'Schalter', valve: 'Ventil', display: 'Anzeige',
  waste_water: 'Abwasser', garbage: 'Abfall', bus_system_component: 'Systemkomponente', steam: 'Dampf', compressed_air: 'Druckluft' };
const mediumDe = (m) => MEDIUM_DE[m] || m;
const VALUE_STATUS = { decoded: 'dekodiert', key_required: 'verschlüsselt – Schlüssel nötig', unsupported_format: 'Format nicht unterstützt',
  no_value: 'kein Zählwert im Telegramm', no_data: 'keine Nutzdaten', truncated: 'Telegramm unvollständig', not_decoded: 'noch nicht dekodiert' };
function valueCell(x) {
  if (x.value != null) {
    const tip = [x.quantity, x.meter_time ? 'Zähleruhr ' + x.meter_time : '', x.value_age_ms != null ? 'empfangen vor ' + fmtMs(x.value_age_ms) : '',
      x.value_restored ? 'gespeicherter Stand von vor dem Neustart' : ''].filter(Boolean).join(' · ');
    return `<span title="${esc(tip)}"><b>${esc(fmtValue(x.value))}</b> ${esc(x.unit)}${x.value_restored ? ' ' + pill('gespeichert') : ''}</span>`;
  }
  if (x.value_status === 'key_required') return '<span class="muted" title="verschlüsselt – Schlüssel nötig">–</span>';
  return `<span class="muted small">${esc(VALUE_STATUS[x.value_status] || x.value_status || '–')}</span>`;
}
const fmtValue = (v) => { const [i, f] = String(v).split('.'); return Number(i).toLocaleString('de-DE') + (f != null ? ',' + f : ''); };
const ENC_DE = { none: ['unverschlüsselt', 'ok', 'Inhalt ohne Schlüssel lesbar'],
  key_missing: ['verschlüsselt · Schlüssel fehlt', 'warn', 'Inhalt nur mit dem gerätespezifischen AES-Schlüssel lesbar'],
  decrypted: ['entschlüsselt', 'ok', 'Mit dem hinterlegten Schlüssel entschlüsselt und plausibel (2F 2F bzw. bekanntes Format)'],
  decryption_failed: ['Entschlüsselung fehlgeschlagen', 'err', 'Schlüssel hinterlegt, aber die Prüfung des entschlüsselten Inhalts schlug fehl – falscher Schlüssel?'],
  method_not_supported: ['verschlüsselt · Verfahren nicht unterstützt', 'warn', 'Verschlüsselt mit einem Verfahren, das wMBusScope nicht entschlüsselt (z. B. Mode 7)'],
  unknown: ['unbekannt', '', 'Herstellerspezifisches oder unbekanntes Format: Verschlüsselung aus dem Kopf nicht erkennbar'] };
function encPill(d) {
  if (d.encryption && ENC_DE[d.encryption]) {
    const [t, cls, tip] = ENC_DE[d.encryption];
    const mode = d.security_mode ? ` (Mode ${d.security_mode})` : '';
    return `<span class="pill ${cls}" title="${esc(tip + mode)}">${esc(t)}</span>${d.key_set && d.encryption !== 'decrypted' ? ' ' + pill('Schlüssel hinterlegt') : ''}`;
  }
  if (d.security_mode == null) return pill('unbekannt');
  if (!d.encrypted) return pill('unverschlüsselt', 'ok');
  const why = { 5: 'AES-128-CBC (OMS Security Profile A): Inhalt nur mit dem gerätespezifischen Schlüssel des Messdienstleisters lesbar',
    7: 'AES-128-CBC mit abgeleitetem Schlüssel (OMS Profile B)', 8: 'AES-128-CTR mit CMAC', 10: 'AES-CCM' }[d.security_mode] || 'verschlüsselt';
  return `<span class="pill warn" title="${esc(why)}">verschlüsselt (Mode ${esc(d.security_mode)})</span>`;
}
function drawDevices() {
  const el = $('#dv-table');
  if (!el) return;
  const q = S.devFilter.q.toLowerCase();
  const k = S.devSort.key, dir = S.devSort.dir;
  const f = S.devFilter;
  const encOf = (d) => (d.encryption === 'none' || d.encryption === 'decrypted') ? 'plain'
    : (d.encryption === 'key_missing' || d.encryption === 'method_not_supported' || d.encryption === 'decryption_failed') ? 'enc' : 'unknown';
  const list = S.devices.filter((d) => (!q || [d.id, d.manufacturer, d.manufacturer_name, d.model, classDe(d.device_class)].join(' ').toLowerCase().includes(q))
      && (!f.medium || (d.device_class || d.device_type_name) === f.medium)
      && (!f.man || (d.manufacturer || d.manufacturer_code || '?') === f.man)
      && (!f.enc || encOf(d) === f.enc)
      && (f.lvl === '' || (f.lvl === '0' ? (d.support_level || 0) <= 2 : (d.support_level || 0) >= +f.lvl))
      && (!f.own || (f.own === 'own') === d.own))
    .sort((a, b) => ((a[k] ?? -Infinity) > (b[k] ?? -Infinity) ? dir : (a[k] ?? -Infinity) < (b[k] ?? -Infinity) ? -dir : 0));
  const pager = $('#dv-pager');
  if (!list.length) { el.innerHTML = '<p class="muted">Keine passenden Geräte empfangen.</p>'; if (pager) pager.innerHTML = ''; return; }
  const total = list.length;
  list.splice(S.devShow || DEV_PAGE);
  const h = (key, t, cls) => `<th class="sort ${cls || ''}" data-sort="${key}" tabindex="0">${t}${S.devSort.key === key ? (dir > 0 ? ' ▲' : ' ▼') : ''}</th>`;
  el.innerHTML = `<table><thead><tr><th></th>${h('id', 'ID')}${h('manufacturer', 'Hersteller')}${h('device_class', 'Gerät')}<th>Wert (letzter)</th>
    <th>Verschlüsselung</th>${h('support_level', 'Unterstützung')}${h('rssi_dbm', 'RSSI')}${h('last_seen_ms_ago', 'Zuletzt')}${h('count', 'Anzahl', 'hide-sm')}
    ${h('version', 'Ver.', 'hide-sm')}${h('mode', 'Modus', 'hide-sm')}${h('interval_min_ms', 'Intervall min.', 'hide-sm')}</tr></thead><tbody>${list.map((d) => `<tr>
    <td>${d.own ? `<button class="primary" data-edit="${esc(d.id)}" title="Eigener Zähler – umbenennen oder entfernen">✓ Eigener</button>`
      : `<button data-add="${esc(d.id)}" data-man="${esc(d.manufacturer || '')}" title="Zu eigenen Zählern hinzufügen" aria-label="Gerät ${esc(d.id)} zu eigenen Zählern hinzufügen">+ Eigener Zähler</button>`}</td>
    <td class="mono">${esc(d.id)}</td><td title="${esc(d.manufacturer_name || 'Herstellerkennung nicht in der Liste')}">${esc(d.manufacturer || d.manufacturer_code || '?')}${d.manufacturer_name ? `<span class="dev-model">${esc(d.manufacturer_name)}</span>` : ''}</td><td>${classCell(d)}</td>
    <td>${valueCell(d)}</td><td>${encPill(d)}</td><td>${levelCell(d)}</td>
    <td title="min ${esc(fmtDbm(d.rssi_min_dbm))} / max ${esc(fmtDbm(d.rssi_max_dbm))}">${fmtDbm(d.rssi_dbm)}</td><td>vor ${fmtMs(d.last_seen_ms_ago)}</td>
    <td class="hide-sm" title="davon CRC-Fehler im Rest: ${esc(d.crc_fail)}">${fmtNum(d.count)}</td>
    <td class="hide-sm">${esc(d.version)}</td><td class="hide-sm">${esc(d.mode)}</td>
    <td class="hide-sm">${d.interval_min_ms ? (d.interval_min_ms / 1000).toFixed(0) + ' s' : '–'}</td></tr>`).join('')}</tbody></table>`;
  el.querySelectorAll('[data-sort]').forEach((th) => {
    const go = () => { S.devSort = { key: th.dataset.sort, dir: S.devSort.key === th.dataset.sort ? -S.devSort.dir : 1 }; drawDevices(); };
    th.onclick = go;
    th.onkeydown = (e) => { if (e.key === 'Enter') go(); };
  });
  if (pager) {
    pager.innerHTML = `<span class="small muted">${fmtNum(list.length)} von ${fmtNum(total)} angezeigt</span>${list.length < total
      ? `<button id="dv-more">${fmtNum(Math.min(DEV_PAGE, total - list.length))} weitere anzeigen</button><button id="dv-all">Alle anzeigen</button>` : ''}`;
    const more = $('#dv-more'), all = $('#dv-all');
    if (more) more.onclick = () => { S.devShow = list.length + DEV_PAGE; drawDevices(); };
    if (all) all.onclick = () => { S.devShow = total; drawDevices(); };
  }
  el.querySelectorAll('[data-add]').forEach((b) => { b.onclick = () => addMeter(b.dataset.add, b.dataset.man, loadDevices); });
  el.querySelectorAll('[data-edit]').forEach((b) => { b.onclick = async () => {
    if (!S.meters.length) { try { S.meters = (await api('GET', '/meters')).meters; } catch (e) { /* ignore */ } }
    editMeter(b.dataset.edit, loadDevices);
  }; });
}

/* ---------- Telegrams ---------- */
async function renderTelegrams() {
  $('#view').innerHTML = `
    <div class="panel"><div class="row">
      <button id="t-pause">Anzeige pausieren</button>
      <span class="small muted" id="t-paused-info"></span>
      <span style="flex:1"></span>
      <select id="f-meter" aria-label="Filter Zähler" style="width:auto"><option value="">alle eigenen Zähler</option></select>
      <select id="f-mode" aria-label="Filter Modus" style="width:auto"><option value="">alle Modi</option><option>C1</option><option>T1</option></select>
      <select id="f-crc" aria-label="Filter CRC" style="width:auto"><option value="">CRC: alle</option><option value="valid">gültig</option><option value="invalid">ungültig</option></select>
      <button id="t-export">Exportieren (JSONL)</button></div>
      <p class="small muted">Pausieren stoppt nur die Anzeige, nicht den Funkempfang. Es werden nur eigene Zähler angezeigt.</p>
      <div id="t-table" class="tablewrap"></div></div>
    <div id="t-detail"></div>`;
  const ms = await api('GET', '/meters');
  ms.meters.forEach((m) => { const o = document.createElement('option'); o.value = m.id; o.textContent = (m.name ? m.name + ' – ' : '') + m.id; $('#f-meter').appendChild(o); });
  ['meter', 'mode', 'crc'].forEach((k) => { const el = $('#f-' + k); el.value = S.filter[k]; el.onchange = () => { S.filter[k] = el.value; renderTelegramTable(); }; });
  $('#t-pause').onclick = () => {
    S.paused = !S.paused;
    S.uiDropped = 0;
    $('#t-pause').textContent = S.paused ? 'Anzeige fortsetzen' : 'Anzeige pausieren';
    $('#t-paused-info').innerHTML = S.paused ? 'pausiert – neue Telegramme seither: <b id="paused-count">0</b>' : '';
    if (!S.paused) renderTelegramTable();
  };
  $('#t-export').onclick = () => {
    const blob = new Blob(filtered().map((t) => JSON.stringify(t) + '\n'), { type: 'application/x-ndjson' });
    const a = document.createElement('a');
    a.href = URL.createObjectURL(blob);
    a.download = `wmbusscope-telegrams-${Date.now()}.jsonl`;
    a.click();
    URL.revokeObjectURL(a.href);
  };
  await backfill();
  renderTelegramTable();
}
function filtered() {
  return S.telegrams.filter((t) => (!S.filter.meter || t.meter_id === S.filter.meter) && (!S.filter.mode || t.mode === S.filter.mode) && (!S.filter.crc || t.crc_status === S.filter.crc));
}
const DECODE_DE = { decoded: 'dekodiert', key_required: 'Schlüssel nötig', unencrypted_not_decoded: 'unverschlüsselt, Format unbekannt',
  unknown_format: 'unbekanntes Format', decryption_failed: 'Entschlüsselung fehlgeschlagen', encryption_method_not_supported: 'Verfahren nicht unterstützt',
  not_attempted: 'nicht versucht' };
const CRC_DE = { valid: ['gültig', 'ok'], invalid: ['ungültig', 'err'], not_checked: ['nicht geprüft', ''] };
const crcPill = (c) => { const [t, k] = CRC_DE[c] || [c, 'err']; return pill(t, k); };
function timeOf(t) { return t.received_at_utc ? new Date(t.received_at_utc).toLocaleString('de-DE') : 'Uptime ' + fmtMs(t.uptime_ms); }
function renderTelegramTable() {
  const el = $('#t-table');
  if (!el) return;
  const list = filtered().slice().reverse();
  if (!list.length) { el.innerHTML = '<p class="muted">Noch keine eigenen Telegramme im Puffer.</p>'; return; }
  el.innerHTML = `<table><thead><tr><th>Seq</th><th>Zeit</th><th>Zähler</th><th>Modus</th><th class="hide-sm">Format</th><th>RSSI</th><th>CRC</th><th class="hide-sm">CI</th><th>Decoder</th></tr></thead><tbody>${
    list.map((t) => `<tr class="click" data-seq="${t.seq}" tabindex="0"><td>${t.seq}</td><td>${esc(timeOf(t))}${t.time_quality !== 'ntp' ? ' ' + pill('relativ', 'warn') : ''}</td>
      <td class="mono">${esc(t.meter_id)}</td><td>${esc(t.mode)}</td><td class="hide-sm">${esc(t.frame_format)}</td><td>${fmtDbm(t.rssi_dbm)}</td>
      <td>${crcPill(t.crc_status)}</td><td class="hide-sm mono">${esc(t.ci)}</td><td>${esc(DECODE_DE[t.decode_status] || t.decode_status)}</td></tr>`).join('')}</tbody></table>`;
  el.querySelectorAll('tr[data-seq]').forEach((tr) => {
    const go = () => showTelegram(+tr.dataset.seq);
    tr.onclick = go;
    tr.onkeydown = (e) => { if (e.key === 'Enter') go(); };
  });
}
function hexBlocks(hex, fmt) {
  // Frame A: 10 + CRC, then 16 + CRC blocks. Show blocks per line.
  const b = hex.match(/../g) || [];
  if (!fmt.includes('frame_a') && !fmt.startsWith('t1')) return b.join(' ');
  const out = [];
  let i = 0;
  const take = (n) => { out.push(b.slice(i, i + n).join(' ') + '  | CRC ' + b.slice(i + n, i + n + 2).join(' ')); i += n + 2; };
  take(10);
  while (i < b.length) take(Math.min(16, b.length - i - 2));
  return out.join('\n');
}
async function showTelegram(seq) {
  let t = S.telegrams.find((x) => x.seq === seq);
  if (!t) return;
  try { t = await api('GET', '/telegrams/' + seq); } catch (e) {
    // ring moved on or device busy: show what the list has (without records)
    t = { ...t, records_status: t.records_status === 'omitted' || !t.records_status ? 'nicht geladen – Telegramm nicht mehr im Gerätepuffer oder Gerät ausgelastet' : t.records_status };
  }
  const rows = [['Sequenz', t.seq], ['Empfangen', timeOf(t)], ['Zeitqualität', t.time_quality], ['Zähler-ID', t.meter_id], ['Name', t.meter_name],
    ['Hersteller', `${t.manufacturer} (${t.manufacturer_code})`], ['Version', t.version], ['Medium', `${t.device_type} ${t.device_type_name}`],
    ['Modus / Format', `${t.mode} / Frame ${t.frame_format}`], ['Frequenz', fmtMHz(t.frequency_hz)], ['RSSI', fmtDbm(t.rssi_dbm)],
    ['L-Feld / Länge', `${t.l_field} / ${t.length} Byte`], ['C-Feld', t.c_field], ['CI / TPL-CI', `${t.ci} / ${t.tpl_ci}`], ['ELL', t.ell ? 'ja' : 'nein'],
    ['Konfigurationsfeld', t.config_field ?? '–'], ['Security Mode', t.security_mode ?? 'unbekannt'], ['Verschl. Blöcke', t.encrypted_blocks ?? 'unbekannt'],
    ['Access-Nr.', t.access_no], ['CRC', (CRC_DE[t.crc_status] || [t.crc_status])[0]], ['Decoderstatus', DECODE_DE[t.decode_status] || t.decode_status], ['Rohformat', t.raw_format],
    ['Gerät', [classDe(t.device_class), t.model].filter(Boolean).join(' · ') || '–'], ['Modell-Erkennung', (CERT_DE[t.model_certainty] || '–') + (t.identity_from_tpl ? ' (über Funkaufsatz, Kennung im Transportkopf)' : '')],
    ['Decoder', DRIVER_DE[t.driver] || t.driver || '–'], ['Unterstützung', LEVEL_DE[t.support_level] ? `Stufe ${t.support_level}: ${LEVEL_DE[t.support_level]}` : '–'],
    ['Verschlüsselung', (ENC_DE[t.encryption] || [t.encryption || '–'])[0]]];
  $('#t-detail').innerHTML = `<div class="panel"><div class="row"><h2 style="flex:1">Telegramm ${t.seq}</h2><button id="t-copy">HEX kopieren</button><button id="t-close">Schließen</button></div>
    <dl class="kv">${rows.map(([k, v]) => `<dt>${esc(k)}</dt><dd>${esc(v)}</dd>`).join('')}</dl>
    ${t.records ? `<label>Datensätze (EN 13757-3, Status: ${esc(t.records_status)})</label><div class="tablewrap"><table><thead><tr><th>DIF/VIF</th><th>Größe</th><th>Speicher</th><th>Tarif</th><th>Funktion</th><th>Wert</th></tr></thead><tbody>${
      t.records.map((r) => `<tr><td class="mono">${esc(r.dif_vif)}${r.vife ? ' / ' + esc(r.vife_first) + (r.vife > 1 ? ' +' + (r.vife - 1) : '') : ''}</td><td>${esc(r.quantity)}</td><td>${esc(r.storage)}</td><td>${esc(r.tariff)}</td><td>${esc(r.function)}</td><td>${r.value == null ? '–' : esc(r.value) + ' ' + esc(r.unit || '')}</td></tr>`).join('')}</tbody></table></div>` : `<p class="small muted">Datensätze: ${esc(t.records_status || '–')}</p>`}
    ${t.extras && (Object.keys(t.extras).length || t.meter_status || t.qds_walk_by) ? `<label>Ausgewertet</label>${t.qds_walk_by ? `<p class="small">QUNDIS-Kurztelegramm (herstellerspezifischer Block 0D FF 5F): ${t.qds_walk_by === 'decoded' ? 'unverschlüsselt, Zählerstand und Speicherwerte daraus gelesen' : 'verschlüsselt – Schlüssel nötig'}</p>` : ''}${meterDetails(t, true)}` : ''}
    ${t.values && t.values.length ? `<label>Messwerte (${esc(DRIVER_DE[t.values_driver] || t.values_driver)})</label>${valuesTable(t.values)}` : t.values_status ? `<p class="small muted">Messwerte: ${esc(VALUE_STATUS[t.values_status] || t.values_status)}</p>` : ''}
    <label>Rohdaten (Link Layer inkl. CRC, je Zeile ein CRC-Block)</label><pre class="hex">${esc(hexBlocks(t.raw_hex, t.raw_format))}</pre>
    <p class="small muted">Dekodiert werden Standard-Datensätze (EN 13757-3/OMS), QUNDIS-Kurztelegramme, Techem MK Radio 3/4 und FHKV data III sowie Ei-Rauchwarnmelder – verschlüsselte Telegramme nur mit hinterlegtem Schlüssel (Mode 5, ELL AES-CTR). Siehe <a href="#/compat">Kompatibilität</a>. Gegenprüfung z. B. mit wmbusmeters empfohlen.</p></div>`;
  $('#t-copy').onclick = () => navigator.clipboard.writeText(t.raw_hex).then(() => toast('HEX kopiert.'), () => toast('Kopieren nicht möglich (nur über HTTPS/localhost erlaubt).'));
  $('#t-close').onclick = () => { $('#t-detail').innerHTML = ''; };
  $('#t-detail').scrollIntoView({ behavior: 'smooth' });
}

/* ---------- Radio ---------- */
async function renderRadio() {
  const [r, p] = await Promise.all([api('GET', '/radio'), api('GET', '/radio/profiles')]);
  const a = r.active || {};
  $('#view').innerHTML = `
    <div class="grid">
      <div class="panel"><div class="panel-head"><h2>Aktiv</h2>${pill(...(SCAN_DE[r.state] || [r.state, '']))}</div><dl class="kv"><dt>Profil</dt><dd>${esc(a.id)}</dd>
        <dt>Modi</dt><dd>${esc(modesDe(a.modes))}</dd><dt>Frequenz</dt><dd>${fmtMHz(a.frequency_hz)}</dd><dt>Chiprate</dt><dd>${fmtNum(a.chip_rate_cps)} cps</dd>
        <dt>Frequenzhub</dt><dd>${fmtHz(a.fdev_hz)}</dd><dt title="Einseitig (SSB) angegeben; die Filterbreite ist doppelt so groß">RX-Bandbreite</dt><dd>${fmtHz(a.rx_bw_hz)} <span class="small muted">je Seite</span></dd>${a.afc_bw_hz ? `<dt>AFC-Bandbreite</dt><dd>${fmtHz(a.afc_bw_hz)}</dd>` : ''}
        <dt>Sync-Wort</dt><dd class="mono">${esc(a.sync_word)}</dd>${a.source ? `<dt>Quelle der Parameter</dt><dd class="small muted">${esc(a.source)}</dd>` : ''}</dl></div>
      <div class="panel"><h2>Nach einem Neustart</h2><dl class="kv"><dt>Profil</dt><dd>${esc(r.saved.profile)}</dd><dt>Empfang</dt><dd>${r.saved.autostart ? 'startet automatisch' : 'bleibt gestoppt'}</dd></dl>
        <label class="check" style="margin-top:12px"><input type="checkbox" id="r-auto" ${r.saved.autostart ? 'checked' : ''}> Empfang nach dem Start automatisch beginnen</label>
        <div class="actions"><button class="primary" id="r-save">Aktives Profil speichern</button><button id="r-def">Standardprofil anwenden</button></div>
        <p class="hint">„Speichern“ übernimmt das aktive Profil und den Autostart dauerhaft. „Standardprofil anwenden“ wirkt sofort, wird aber erst mit „Speichern“ dauerhaft.</p></div>
    </div>
    <div class="panel"><h2>Funkprofile</h2>
      <p class="small muted">„Anwenden“ ändert nur die laufende Konfiguration (kurze, gezählte Empfangslücke). „Speichern“ übernimmt sie dauerhaft. Ein Transceiver empfängt immer nur ein Profil; C1 und T1 teilen sich Frequenz und Sync-Wort und werden gleichzeitig empfangen.</p>
      <div class="tablewrap"><table><thead><tr><th>Profil</th><th>Beschreibung</th><th>Frequenz</th><th class="hide-sm">RX-Bandbreite</th><th>Status</th><th></th></tr></thead><tbody>
      ${p.profiles.map((x) => `<tr><td>${esc(x.id)}</td><td title="${esc('Quelle der Parameter: ' + x.source)}">${esc(x.description)}</td><td>${fmtMHz(x.frequency_hz)}</td><td class="hide-sm">${fmtHz(x.rx_bw_hz)}</td>
        <td>${x.supported ? pill('unterstützt', 'ok') : pill('nicht implementiert', 'warn')}</td>
        <td>${x.supported && x.id !== a.id ? `<button data-apply="${esc(x.id)}">Anwenden</button>` : x.id === a.id ? pill('aktiv', 'ok') : ''}</td></tr>`).join('')}</tbody></table></div>
      <p class="small muted">Expertenparameter (Frequenz, Hub, Bandbreite einzeln) sind in dieser Version nur lesbar; geändert werden können ausschließlich validierte Profile.</p></div>`;
  document.querySelectorAll('[data-apply]').forEach((b) => { b.onclick = async () => {
    try { await api('PUT', '/radio', { profile: b.dataset.apply }); toast('Profil angewendet (nicht gespeichert).'); renderRadio(); } catch (e) { toast('Fehler: ' + e.message); }
  }; });
  $('#r-save').onclick = async () => { try { await api('POST', '/radio/save', { autostart: $('#r-auto').checked }); toast('Gespeichert.'); renderRadio(); } catch (e) { toast('Fehler: ' + e.message); } };
  $('#r-def').onclick = async () => { try { await api('POST', '/radio/defaults'); toast('Standardprofil aktiv (nicht gespeichert).'); renderRadio(); } catch (e) { toast('Fehler: ' + e.message); } };
}

/* ---------- Stats ---------- */
function sparkline(values, unit) {
  if (!values || values.length < 2) return '<p class="muted small">Noch zu wenige Werte für einen Verlauf.</p>';
  const w = 100, h = 40, pad = 3;
  const min = Math.min(...values), max = Math.max(...values), span = max - min || 1;
  const pts = values.map((v, i) => [(i * w) / (values.length - 1), pad + ((max - v) * (h - 2 * pad)) / span]);
  const line = 'M' + pts.map((q) => q[0].toFixed(2) + ',' + q[1].toFixed(2)).join(' L');
  const f = (v) => (Math.round(v * 10) / 10).toLocaleString('de-DE');
  return `<div class="chart"><div class="chart-y"><span>${esc(f(max))} ${esc(unit)}</span><span>${esc(f(min))} ${esc(unit)}</span></div>
    <svg class="spark" viewBox="0 0 ${w} ${h}" preserveAspectRatio="none" role="img" aria-label="Verlauf von ${esc(f(min))} bis ${esc(f(max))} ${esc(unit)}">
    <line x1="0" y1="${pad}" x2="${w}" y2="${pad}"/><line x1="0" y1="${h / 2}" x2="${w}" y2="${h / 2}"/><line x1="0" y1="${h - pad}" x2="${w}" y2="${h - pad}"/>
    <path class="area" d="${line} L${w},${h} L0,${h} Z"/><path class="line" d="${line}"/></svg>
    <span></span><div class="chart-x small muted"><span>älter</span><span>neuer</span></div></div>`;
}
async function renderStats() {
  const [s, m] = await Promise.all([api('GET', '/statistics'), api('GET', '/meters')]);
  const c = s.counters;
  const rows = [['IRQs (FIFO-Level)', c.irq], ['Sync erkannt', c.rx_attempts], ['Vollständige Frames', c.frames_complete], ['Ungültiger Frameanfang', c.header_invalid],
    ['CRC gültig', c.crc_ok], ['CRC ungültig', c.crc_fail], ['Dekodierfehler', c.decode_errors], ['C1 / T1', `${c.mode_c1} / ${c.mode_t1}`], ['Frame A / B', `${c.frame_a} / ${c.frame_b}`],
    ['Fremde Frames (anonym)', c.foreign_frames], ['Eigene Frames', c.own_frames], ['FIFO-Überläufe', c.fifo_overruns], ['Queue-Verluste', c.queue_drops],
    ['RX-Timeouts', c.rx_timeouts], ['Reinitialisierungen', c.reinits], ['Ringpuffer verdrängt', c.ring_overwrites], ['Max. Queue-Tiefe', c.queue_max_depth],
    ['Max. IRQ→Task-Latenz', c.latency_max_us + ' µs'], ['Max. Frame-Lesedauer', c.frame_read_max_us + ' µs'], ['Max. RX-Neustartlücke', c.rx_gap_max_us + ' µs']];
  $('#view').innerHTML = `<div class="grid">${m.meters.filter((x) => x.count).map((x) => `<div class="panel"><h2>${esc(x.name || x.id)} – RSSI</h2>${sparkline(x.rssi_history_dbm, 'dBm')}
      ${x.interval_ms ? `<dl class="kv small"><dt>Intervall min/Median/max</dt><dd>${(x.interval_ms.min / 1000).toFixed(1)} / ${(x.interval_ms.median / 1000).toFixed(1)} / ${(x.interval_ms.max / 1000).toFixed(1)} s (n=${x.interval_ms.samples})</dd></dl>` : ''}</div>`).join('') || '<div class="panel muted">Noch keine eigenen Telegramme – keine Verläufe.</div>'}</div>
    <div class="panel"><h2>Empfangszähler seit Start</h2><div class="tablewrap"><table><tbody>${rows.map(([k, v]) => `<tr><td>${esc(k)}</td><td>${esc(typeof v === 'number' ? fmtNum(v) : v)}</td></tr>`).join('')}</tbody></table></div>
    <p class="small muted">Es werden nur tatsächlich gemessene Werte gezeigt; Lücken werden nicht interpoliert. Eine absolute Empfangsquote ist ohne Kenntnis der gesendeten Frames nicht bestimmbar.</p></div>`;
}

/* ---------- Network ---------- */
const IPV4 = /^(25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)(\.(25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)){3}$/;
const ip2n = (s) => s.split('.').reduce((a, o) => (a * 256) + +o, 0);
const STA_DE = { connected: ['verbunden', 'ok'], connecting: ['verbindet…', 'warn'], disconnected: ['getrennt', 'warn'], disabled: ['aus', ''],
  waiting_retry: ['nicht verbunden – neuer Versuch folgt', 'warn'] };
// Common POSIX time zones (the device stores the POSIX string).
const TZ_LIST = [['CET-1CEST,M3.5.0,M10.5.0/3', 'Mitteleuropa (Berlin, Wien)'], ['GMT0BST,M3.5.0/1,M10.5.0', 'Großbritannien (London)'],
  ['WET0WEST,M3.5.0/1,M10.5.0', 'Westeuropa (Lissabon)'], ['EET-2EEST,M3.5.0/3,M10.5.0/4', 'Osteuropa (Helsinki)'], ['MSK-3', 'Moskau'], ['UTC0', 'UTC (ohne Sommerzeit)']];
function validateStatic(f) {
  const e = {};
  ['ip', 'mask', 'gateway'].forEach((k) => { if (!IPV4.test(f[k])) e[k] = 'Ungültige IPv4-Adresse'; });
  ['dns1', 'dns2'].forEach((k) => { if (f[k] && !IPV4.test(f[k])) e[k] = 'Ungültige IPv4-Adresse'; });
  if (Object.keys(e).length) return e;
  const ip = ip2n(f.ip), m = ip2n(f.mask), gw = ip2n(f.gateway), inv = (~m) >>> 0;
  if ((inv & (inv + 1)) !== 0 || m === 0 || inv < 3) e.mask = 'Keine gültige Netzmaske';
  else {
    if (((ip & inv) >>> 0) === 0) e.ip = 'Netzadresse nicht erlaubt';
    if (((ip & inv) >>> 0) === inv) e.ip = 'Broadcastadresse nicht erlaubt';
    if (((gw & m) >>> 0) !== ((ip & m) >>> 0)) e.gateway = 'Gateway liegt nicht im Subnetz';
    if (gw === ip) e.gateway = 'Gateway darf nicht die eigene IP sein';
  }
  return e;
}
async function renderNetwork() {
  const n = await api('GET', '/network');
  const sv = n.saved, act = n.actual, tx = n.transaction;
  const sta = sv.sta;
  $('#view').innerHTML = `
    <div id="n-txn"></div>
    <div class="grid">
      <div class="panel"><h2>Aktueller Zustand</h2><dl class="kv">
        <dt>Heim-WLAN</dt><dd>${pill(...(STA_DE[act.sta.state] || [act.sta.state, '']))}</dd>${act.sta.ip ? `<dt>SSID</dt><dd>${esc(act.sta.ssid)}</dd><dt>IP</dt><dd>${esc(act.sta.ip)} <span class="small muted">(${act.sta.dhcp ? 'DHCP' : 'statisch'})</span></dd>
        <dt>Maske</dt><dd>${esc(act.sta.mask)}</dd><dt>Gateway</dt><dd>${esc(act.sta.gateway)}</dd><dt>DNS</dt><dd>${[act.sta.dns1, act.sta.dns2].filter((x) => x && x !== '0.0.0.0').map(esc).join(', ') || '–'}</dd>
        <dt>Signal</dt><dd>${fmtDbm(act.sta.rssi_dbm)} · Kanal ${esc(act.sta.channel)}${act.sta.tx_power_dbm != null ? ` <span class="small muted">· Sendeleistung ${esc(String(act.sta.tx_power_dbm).replace('.', ','))} dBm</span>` : ''}</dd>` : ''}
        <dt>MAC</dt><dd class="mono">${esc(act.sta.mac)}</dd><dt>Hostname</dt><dd>${esc(act.sta.hostname)}${act.mdns ? '.local' : ''}</dd>
        <dt>Reconnects</dt><dd>${esc(act.sta.reconnects)}</dd>
        <dt>Access Point</dt><dd>${act.ap.active ? `${esc(act.ap.ssid)} · ${esc(act.ap.ip)} · ${esc(act.ap.clients)} verbunden${act.ap.fallback ? ' (Ersatz für fehlendes WLAN)' : ''}` : 'aus'}</dd>
        <dt>Uhrzeit</dt><dd>${act.time.synced ? pill('per NTP gestellt', 'ok') : pill('nicht gestellt', 'warn')}</dd></dl></div>
      <div class="panel"><h2>WLAN-Netze in der Nähe</h2><button id="n-scan">Netzwerke suchen</button><div id="n-scanres" class="tablewrap" style="margin-top:8px"></div></div>
    </div>
    <form class="panel" id="n-form" novalidate><h2>Einstellungen ändern</h2>
      <p class="hint">Änderungen werden zuerst getestet. Steht die neue Verbindung, muss sie innerhalb des Bestätigungsfensters mit „Übernehmen“ bestätigt werden – sonst kehrt das Gerät automatisch zur letzten funktionierenden Einstellung zurück (auch nach einem Neustart).</p>
      <fieldset class="group"><legend>Heim-WLAN</legend>
        <label class="check"><input type="checkbox" id="f-sta-en" ${sta.enabled ? 'checked' : ''}> Mit einem WLAN verbinden</label>
        <div class="formgrid">
          <div><label for="f-ssid">Netzwerkname (SSID)</label><input id="f-ssid" maxlength="32" autocomplete="off" spellcheck="false" value="${esc(sta.ssid)}" placeholder="über „Netzwerke suchen“ oder eintippen"><div class="field-error" id="e-ssid"></div></div>
          <div><label for="f-pass">WLAN-Passwort</label><input id="f-pass" type="password" maxlength="63" autocomplete="new-password" placeholder="${sta.password_set ? '•••••• (unverändert)' : '8–63 Zeichen'}"><div class="field-error" id="e-pass"></div>
            ${sta.password_set ? '<label class="check sub"><input type="checkbox" id="f-pass-clear"> Gespeichertes Passwort löschen (offenes Netz)</label>' : '<input type="checkbox" id="f-pass-clear" hidden>'}</div>
        </div>
      </fieldset>
      <fieldset class="group"><legend>IP-Adresse</legend>
        <div class="formgrid">
          <div><label for="f-dhcp">Adresse beziehen</label><select id="f-dhcp"><option value="1">automatisch (DHCP)</option><option value="0">fest eingestellt (statisch)</option></select></div>
        </div>
        <div class="formgrid" id="f-static">
          ${['ip:IP-Adresse:z. B. 192.168.1.50', 'mask:Subnetzmaske:255.255.255.0', 'gateway:Gateway (Router):z. B. 192.168.1.1', 'dns1:DNS-Server 1 (optional):z. B. 192.168.1.1', 'dns2:DNS-Server 2 (optional):'].map((x) => { const [k, l, ph] = x.split(':'); return `<div><label for="f-${k}">${l}</label><input id="f-${k}" inputmode="decimal" autocomplete="off" placeholder="${ph}" value="${esc(sta[k] || (k === 'mask' ? '255.255.255.0' : ''))}"><div class="field-error" id="e-${k}"></div></div>`; }).join('')}
        </div>
      </fieldset>
      <fieldset class="group"><legend>Gerätename und Uhrzeit</legend>
        <div class="formgrid">
          <div><label for="f-host">Gerätename (Hostname)</label><input id="f-host" maxlength="32" autocomplete="off" spellcheck="false" value="${esc(sv.hostname)}"><div class="field-error" id="e-host"></div>
            <label class="check sub"><input type="checkbox" id="f-mdns" ${sv.mdns ? 'checked' : ''}> <span>Erreichbar als <span id="f-mdns-name">${esc(sv.hostname)}</span>.local (mDNS)</span></label></div>
          <div><label for="f-ntp">Zeitserver (NTP)</label><input id="f-ntp" maxlength="63" autocomplete="off" spellcheck="false" value="${esc(sv.ntp_server)}"></div>
          <div><label for="f-tzsel">Zeitzone</label><select id="f-tzsel">${TZ_LIST.map(([v, t]) => `<option value="${esc(v)}">${esc(t)}</option>`).join('')}<option value="">andere (POSIX-Angabe)…</option></select>
            <input id="f-tz" maxlength="47" autocomplete="off" spellcheck="false" value="${esc(sv.timezone)}" style="margin-top:6px" aria-label="Zeitzone als POSIX-Angabe"></div>
        </div>
      </fieldset>
      <fieldset class="group"><legend>Eigenes WLAN des Geräts (Access Point)</legend>
        <p class="hint">Darüber lässt sich das Gerät auch ohne Heim-WLAN erreichen, Adresse 192.168.4.1.</p>
        <div class="formgrid">
          <div><label for="f-apmode">Access Point</label><select id="f-apmode"><option value="fallback">wenn Heim-WLAN fehlt</option><option value="always">immer an</option><option value="off">aus</option></select></div>
          <div><label for="f-apssid">Name (SSID)</label><input id="f-apssid" maxlength="32" autocomplete="off" spellcheck="false" value="${esc(sv.ap.ssid)}"></div>
          <div><label for="f-appass">Passwort</label><input id="f-appass" type="password" maxlength="63" autocomplete="new-password" placeholder="•••••• (unverändert)"><div class="field-error" id="e-appass"></div></div>
          <div><label for="f-apch">Funkkanal</label><select id="f-apch">${Array.from({ length: 13 }, (_, i) => `<option value="${i + 1}"${+sv.ap.channel === i + 1 ? ' selected' : ''}>Kanal ${i + 1}</option>`).join('')}</select></div>
        </div>
      </fieldset>
      <fieldset class="group"><legend>Absicherung</legend>
        <div class="opt"><span class="lbl-inline">Neue Einstellung innerhalb von</span><span class="fields"><input id="f-conf" class="tiny" type="number" min="30" max="900" value="${esc(sv.confirm_timeout_s)}" aria-label="Bestätigungsfenster in Sekunden"><span class="lbl-inline">Sekunden</span></span><span class="lbl-inline">bestätigen, sonst Rückkehr zur alten</span></div>
      </fieldset>
      <div class="actions"><button class="primary">Testen und anwenden</button><button type="button" id="n-rollback" ${n.previous_available ? '' : 'disabled'} title="${n.previous_available ? '' : 'Keine vorherige Einstellung gespeichert'}">Vorherige Einstellung testen</button>
        <span class="grow"></span><button type="button" class="danger" id="n-reset">Auf Werkszustand zurücksetzen…</button></div>
    </form>`;
  $('#f-dhcp').value = sta.dhcp ? '1' : '0';
  $('#f-apmode').value = sv.ap.mode;
  const tzSync = () => { const known = TZ_LIST.some(([v]) => v === $('#f-tz').value); $('#f-tzsel').value = known ? $('#f-tz').value : ''; $('#f-tz').hidden = known; };
  $('#f-tzsel').onchange = () => { if ($('#f-tzsel').value) $('#f-tz').value = $('#f-tzsel').value; $('#f-tz').hidden = !!$('#f-tzsel').value; if (!$('#f-tzsel').value) $('#f-tz').focus(); };
  tzSync();
  $('#f-host').oninput = () => { $('#f-mdns-name').textContent = $('#f-host').value || '…'; };
  const toggle = () => { $('#f-static').style.display = $('#f-dhcp').value === '1' ? 'none' : ''; };
  $('#f-dhcp').onchange = toggle;
  toggle();
  drawTxn(tx);
  if (tx.state !== 'none') {
    every(2000, async () => {
      const x = await api('GET', '/network');
      if (x.transaction.state === 'none') { clearTimers(); renderNetwork(); } else drawTxn(x.transaction);
    });
  }
  $('#n-scan').onclick = scanWifi;
  // Typing an SSID by hand switches the WLAN client on (2026-12-03: the SSID
  // was entered without the checkbox, the device tested "STA off").
  $('#f-ssid').oninput = () => { if ($('#f-ssid').value.trim()) $('#f-sta-en').checked = true; };
  $('#n-form').onsubmit = submitNetwork;
  $('#n-rollback').onclick = async () => { if (!await confirmDlg('Vorherige Konfiguration', 'Vorherige Konfiguration testen? Sie muss danach ebenfalls bestätigt werden.', 'Testen')) return; try { await api('POST', '/network/rollback'); toast('Wird getestet…'); renderNetwork(); } catch (e) { toast('Fehler: ' + e.message); } };
  $('#n-reset').onclick = async () => {
    const w = await dialog({ title: 'Netzwerk zurücksetzen', text: 'Netzwerkeinstellungen auf Werkszustand (Setup-AP) zurücksetzen? Zählerliste und Funkeinstellungen bleiben erhalten.',
      input: { label: 'Zur Bestätigung RESET eingeben', maxlength: 5 }, ok: 'Zurücksetzen', danger: true });
    if (w !== 'RESET') return;
    try { await api('POST', '/network/reset', { confirm: 'RESET' }); toast('Zurückgesetzt – Verbindung über den Setup-AP herstellen.', 8000); } catch (e) { toast('Fehler: ' + e.message); }
  };
}
function drawTxn(tx) {
  const el = $('#n-txn');
  if (!el) return;
  if (tx.state === 'none') {
    const R = { confirmed: 'übernommen und gespeichert', manual_rollback: 'verworfen – vorherige Einstellung aktiv',
      connect_failed: 'WLAN-Verbindung fehlgeschlagen (SSID/Passwort prüfen) – vorherige Einstellung aktiv',
      confirm_timeout: 'nicht übernommen (Zeit abgelaufen) – vorherige Einstellung aktiv', network_reset: 'Netzwerk auf Werkszustand zurückgesetzt',
      rolled_back_after_reset: 'nicht übernommen (Neustart vor dem Übernehmen) – vorherige Einstellung aktiv' };
    // wifi_err_reason_t of the failed attempt
    const why = { 201: 'Netz nicht gefunden – SSID (Groß-/Kleinschreibung) und Entfernung prüfen', 202: 'Anmeldung abgelehnt – Passwort prüfen',
      15: 'Passwort falsch?', 204: 'Passwort falsch?', 203: 'Zuordnung abgelehnt', 205: 'Verbindung fehlgeschlagen' }[tx.sta_reason];
    if (tx.last_result === 'connect_failed' && tx.sta_reason) R.connect_failed = `WLAN-Verbindung fehlgeschlagen: ${why || 'Grund ' + tx.sta_reason} – vorherige Einstellung aktiv`;
    el.innerHTML = tx.last_result && tx.last_result !== 'none' ? `<div class="notice${tx.last_result === 'connect_failed' ? ' warn' : ''}">Letzte Änderung: ${esc(R[tx.last_result] || tx.last_result)}</div>` : '';
    return;
  }
  const testing = tx.state === 'testing';
  const viaAp = location.hostname === '192.168.4.1' || location.hostname === '192.168.71.1';
  el.innerHTML = `<div class="notice warn"><b>${testing ? 'Neue Konfiguration wird getestet…' : 'Verbindung hergestellt – jetzt „Übernehmen“ drücken.'}</b>
    ${testing && viaAp ? '<br>Wechselt das Gerät dabei auf den Kanal des Heim-WLANs, kann die Verbindung zum Setup-AP kurz abbrechen. Das Handy dann wieder mit dem wMBusScope-WLAN verbinden; diese Seite aktualisiert sich selbst.' : ''}
    ${tx.new_ip ? `<br>Neue Adresse im Heim-WLAN: <a href="http://${esc(tx.new_ip)}/">${esc(tx.new_ip)}</a> · ${esc(tx.new_hostname)}.local
      <br>„Übernehmen“ speichert die Einstellungen dauerhaft. Danach ist das Gerät im Heim-WLAN unter dieser Adresse erreichbar${viaAp ? '; der Setup-AP schaltet sich ab, sobald 2 Minuten lang niemand mehr verbunden ist' : ''}.` : ''}
    <br>Ohne Übernehmen automatische Rückkehr zur vorherigen Einstellung in <b>${esc(tx.seconds_remaining)}</b> s.
    ${tx.state === 'awaiting_confirmation' ? '<div class="row" style="margin-top:8px"><button class="primary" id="n-confirm">Übernehmen</button><button id="n-abort">Verwerfen</button></div>' : ''}</div>`;
  const c = $('#n-confirm');
  if (c) c.onclick = async () => { try { await api('POST', '/network/confirm'); toast('Bestätigt und gespeichert.'); renderNetwork(); } catch (e) { toast('Fehler: ' + e.message); } };
  const a = $('#n-abort');
  if (a) a.onclick = async () => {
    if (!await confirmDlg('Verwerfen', 'Die neue Verbindung funktioniert. Wirklich verwerfen und zur vorherigen Einstellung zurückkehren?', 'Verwerfen', true)) return;
    try { await api('POST', '/network/rollback'); renderNetwork(); } catch (e) { toast('Fehler: ' + e.message); }
  };
}
async function scanWifi() {
  const out = $('#n-scanres');
  const btn = $('#n-scan');
  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
  out.textContent = 'Suche läuft…';
  btn.disabled = true;
  try {
    // During the scan the radio leaves the AP channel for a few seconds; a
    // phone on the setup AP may miss single requests. Retry instead of
    // giving up on the first error (2026-12-03: scan "not always working").
    let j = null;
    for (let t = 0; !j; t++) {
      try { j = await api('POST', '/network/scan'); } catch (e) { if (t >= 4) throw e; await sleep(1500); }
    }
    let errors = 0;
    for (let i = 0; i < 25; i++) {
      await sleep(1000);
      let s;
      try { s = await api('GET', '/jobs/' + j.job_id); errors = 0; } catch (e) { if (++errors >= 6) throw e; continue; }
      if (s.state === 'running') continue;
      if (s.state === 'failed') { out.textContent = 'Suche fehlgeschlagen.'; return; }
      const list = (s.result || []).sort((a, b) => b.rssi_dbm - a.rssi_dbm);
      out.innerHTML = `<table><thead><tr><th>SSID</th><th>RSSI</th><th>Kanal</th><th>Verschl.</th></tr></thead><tbody>${list.map((x, i) =>
        `<tr class="click" data-i="${i}" tabindex="0"><td>${x.hidden ? '<i>versteckt</i>' : esc(x.ssid)}</td><td>${esc(x.rssi_dbm)} dBm</td><td>${esc(x.channel)}</td><td>${esc(x.encryption)}</td></tr>`).join('')}</tbody></table>
        <p class="small muted">Eintrag anklicken übernimmt die SSID. Versteckte Netze manuell eintragen.</p>`;
      out.querySelectorAll('tr[data-i]').forEach((tr) => { tr.onclick = () => { const x = list[+tr.dataset.i]; if (!x.hidden) { $('#f-ssid').value = x.ssid; $('#f-sta-en').checked = true; $('#f-pass').focus(); } }; });
      return;
    }
    out.textContent = 'Zeitüberschreitung bei der Suche.';
  } catch (e) { out.textContent = 'Fehler: ' + e.message + ' – bitte erneut suchen oder die SSID von Hand eintragen.'; }
  finally { btn.disabled = false; }
}
async function submitNetwork(e) {
  e.preventDefault();
  document.querySelectorAll('#n-form .field-error').forEach((x) => { x.textContent = ''; });
  const v = (id) => $('#' + id).value.trim();
  const body = { sta: { enabled: $('#f-sta-en').checked, ssid: v('f-ssid'), dhcp: v('f-dhcp') === '1' }, hostname: v('f-host'), mdns: $('#f-mdns').checked,
    ntp_server: v('f-ntp'), timezone: v('f-tz'), ap: { mode: v('f-apmode'), ssid: v('f-apssid'), channel: +v('f-apch') }, confirm_timeout_s: +v('f-conf') };
  let bad = false;
  const err = (k, m) => { $('#e-' + k).textContent = m; bad = true; };
  if (body.sta.enabled && (!body.sta.ssid || new TextEncoder().encode(body.sta.ssid).length > 32)) err('ssid', 'SSID 1–32 Byte erforderlich');
  const pw = $('#f-pass').value;
  if (pw && (pw.length < 8 || pw.length > 63)) err('pass', '8–63 Zeichen');
  if (pw) body.sta.password = pw;
  if ($('#f-pass-clear').checked) body.sta.password_clear = true;
  if (!/^[a-z0-9]([a-z0-9-]{0,30}[a-z0-9])?$/.test(body.hostname)) err('host', 'Nur a–z, 0–9 und „-“, max. 32 Zeichen');
  const apw = $('#f-appass').value;
  if (apw && (apw.length < 8 || apw.length > 63)) err('appass', '8–63 Zeichen');
  if (apw) body.ap.password = apw;
  if (!body.sta.dhcp) {
    const f = { ip: v('f-ip'), mask: v('f-mask'), gateway: v('f-gateway'), dns1: v('f-dns1'), dns2: v('f-dns2') };
    const ve = validateStatic(f);
    Object.entries(ve).forEach(([k, m]) => err(k, m));
    Object.assign(body.sta, f);
  }
  if (bad) return;
  if (!body.sta.enabled && body.sta.ssid) {
    const on = await dialog({ title: 'WLAN-Client ist aus', text: `Eine SSID ist eingetragen, aber „WLAN-Client (STA) aktiv“ ist nicht angehakt. Soll das Gerät sich mit „${body.sta.ssid}“ verbinden?`, ok: 'Ja, verbinden', cancel: 'Nein, aus lassen' });
    if (on) { body.sta.enabled = true; $('#f-sta-en').checked = true; }
  }
  if (!await confirmDlg('Netzwerk testen', 'Konfiguration testen? Die WLAN-Verbindung kann kurz unterbrochen werden. Ohne Bestätigung erfolgt ein automatischer Rückfall.', 'Testen')) return;
  try { await api('PUT', '/network', body); toast('Test gestartet.'); renderNetwork(); } catch (ex) { toast('Abgelehnt: ' + ex.message, 6000); }
}

/* ---------- Captures / MQTT ---------- */
/* ---------- SD-Karte ---------- */
const SD_STATE = { mounted: ['eingebunden', 'ok'], full: ['voll – Aufzeichnung pausiert', 'err'], no_card: ['keine Karte', 'warn'],
  no_filesystem: ['nicht formatiert / unlesbar', 'warn'], error: ['Fehler', 'err'], ejected: ['ausgeworfen', ''], formatting: ['wird formatiert…', 'warn'],
  not_in_profile: ['nicht vorhanden', ''] };
const FLASH_STATE = { mounted: ['bereit', 'ok'], full: ['voll – Aufzeichnung pausiert', 'err'], no_card: ['wird eingebunden…', 'warn'],
  no_filesystem: ['beschädigt – Formatieren nötig', 'err'], error: ['Fehler', 'err'], formatting: ['wird formatiert…', 'warn'] };
const logState = (d) => ((d.medium === 'flash' ? FLASH_STATE : SD_STATE)[d.state] || [d.state, '']);
const unitDe = (u) => ({ m3: 'm³', 'm3/h': 'm³/h' }[u] || u || '');
const fmtDec = (v, d) => (v == null ? '–' : Number(v).toLocaleString('de-DE', { minimumFractionDigits: d, maximumFractionDigits: d }));
const fmtBytes = (b) => (b == null ? '–' : b >= 1073741824 ? (b / 1073741824).toLocaleString('de-DE', { maximumFractionDigits: 1 }) + ' GB'
  : b >= 1048576 ? (b / 1048576).toLocaleString('de-DE', { maximumFractionDigits: 1 }) + ' MB' : b >= 1024 ? Math.round(b / 1024) + ' KB' : b + ' B');
async function pollJob(id, maxS) {
  for (let i = 0; i < maxS; i++) {
    await new Promise((r) => setTimeout(r, 1000));
    const x = await api('GET', '/jobs/' + id);
    if (x.state === 'done') return x.result;
  }
  return null;
}
async function sdDownload(path) {
  const h = {};
  if (S.token) h.Authorization = 'Bearer ' + S.token;
  try {
    const r = await fetch(API + '/storage/download?path=' + encodeURIComponent(path), { headers: h });
    if (!r.ok) throw new Error('HTTP ' + r.status);
    const blob = await r.blob();
    const p = path.split('/');
    const name = p[2] === 'tel' ? `${p[3]}_${p[4]}` : p[2] === 'daily' ? p[3].replace('.csv', '_tageswerte.csv') : p[p.length - 1];
    const a = document.createElement('a');
    a.href = URL.createObjectURL(blob);
    a.download = name;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(a.href), 5000);
  } catch (e) { toast('Download fehlgeschlagen: ' + e.message); }
}
// Flash wear of the log partition since boot: block erases, rate per day and
// the arithmetic lifetime at 100,000 erase cycles per block (typical NOR flash
// endurance), assuming LittleFS spreads the erases over all blocks.
function wearText(w) {
  const l = w.log || {}, up = w.uptime_s || 0;
  let t = `${fmtNum(l.erases || 0)} Blocklöschungen seit dem Start (${fmtNum(l.erase_kb || 0)} KB)`;
  if (up >= 3600 && l.erases > 0 && l.blocks) {
    const perDay = l.erases * 86400 / up, years = 100000 * l.blocks / perDay / 365;
    t += ` · ≈ ${fmtNum(Math.round(perDay))} je Tag · rechnerisch ${years >= 1000 ? 'über 1000' : fmtNum(Math.round(years))} Jahre bis 100 000 Zyklen je Block`;
  } else if (up < 3600) t += ' · Hochrechnung ab 1 h Laufzeit';
  return t;
}

async function renderStorage() {
  const s = await api('GET', '/storage');
  const sd = s.sd, c = sd.settings, fl = sd.medium === 'flash';
  if (sd.medium === 'none') {
    $('#view').innerHTML = `<div class="notice">Dieses Board hat keinen SD-Steckplatz und keinen Aufzeichnungsbereich im Flash. Eigene Telegramme bleiben nur im RAM-Ringpuffer
      (${esc(s.ram_ring.capacity)} Telegramme, nach einem Neustart leer).</div>`;
    return;
  }
  const medium = fl ? 'Interner Flash' : 'SD-Karte';
  $('#view').innerHTML = `
    <div class="cols">
      <div class="panel"><div class="panel-head"><h2>${medium}</h2><span id="sd-pill"></span></div><div id="sd-state"></div>
        <div class="row" style="margin-top:12px">${fl ? '<button id="sd-flush">Jetzt schreiben</button>' : '<button id="sd-mount">Erneut einbinden</button><button id="sd-eject">Sicher entfernen</button>'}
          <span style="flex:1"></span><button id="sd-format" class="danger">${fl ? 'Aufzeichnung löschen…' : 'Formatieren…'}</button></div></div>
      <form class="panel" id="sd-form"><h2>Aufzeichnung</h2>
        <label class="check"><input type="checkbox" id="sd-log" ${c.logging ? 'checked' : ''}> Telegramme der eigenen Zähler ${fl ? 'im internen Flash' : 'auf der SD-Karte'} speichern</label>
        <label class="check"><input type="checkbox" id="sd-raw" ${c.raw_hex ? 'checked' : ''}> Rohdaten (HEX) mitschreiben – für eine spätere Auswertung mit wmbusmeters</label>
        <div class="formgrid"><div><label for="sd-ret">Aufbewahren (Monate, 0 = unbegrenzt)</label><input id="sd-ret" type="number" min="0" max="120" value="${c.retention_months}"></div>
          ${fl ? `<div><label for="sd-fl">Schreiben alle (Minuten)</label><input id="sd-fl" type="number" min="1" max="60" value="${esc(c.flush_minutes)}"></div>` : ''}</div>
        <p class="small muted">${fl
          ? `Der Bereich ist fest begrenzt (${fmtBytes(sd.total_bytes)}) und getrennt von der Weboberfläche. Es bleiben immer mindestens ${fmtBytes(c.min_free_bytes)} frei: Wird es knapp, werden die ältesten Tagesdateien gelöscht, nie die Tageswerte. Ältere Dateien als die Aufbewahrungszeit werden ebenfalls gelöscht.
             Telegramme warten bis zum nächsten Schreiben im RAM; ein Stromausfall verliert höchstens diesen Block. Ein Schreibvorgang belegt den Flash kurz (gemessen unter 0,2 s, ohne Empfangsverluste); auch kürzere Intervalle sind für die Lebensdauer des Flash unbedenklich.`
          : `Ältere Monatsdateien werden automatisch gelöscht, ebenso wenn weniger als ${esc(c.min_free_mb)} MB frei sind. Die Tageswerte (Verlauf) bleiben erhalten.`}</p>
        <div class="row"><button class="primary">Speichern</button></div></form>
    </div>
    <div class="panel"><div class="panel-head"><h2>Dateien</h2><span class="small muted mono" id="sd-dir"></span></div><div id="sd-files"><p class="muted small">…</p></div></div>
    <div class="grid">
      <div class="panel"><h2>Dateiformat</h2><p class="small">${fl ? 'Eine CSV-Datei je Zähler und Tag (<span class="mono">tel/&lt;id&gt;/JJJJ-MM-TT.csv</span>' : 'Eine CSV-Datei je Zähler und Monat (<span class="mono">tel/&lt;id&gt;/JJJJ-MM.csv</span>'}, Trennzeichen „;“, Dezimalpunkt):
        Ortszeit, UTC, Zählerstand, Einheit, Quelle, Statusbyte, RSSI, Modus, CRC, Dekodierstatus, Sequenz, Boot-ID und optional die Rohdaten.
        Dazu je Zähler eine Datei mit Tageswerten (<span class="mono">daily/&lt;id&gt;.csv</span>: erster/letzter Stand, Telegramme, RSSI).</p>
        <p class="small muted">Gespeichert werden nur eigene Zähler. Ohne NTP-Zeit wartet ein Telegramm bis zu 10 Minuten im RAM auf die Uhrzeit; danach landet es in <span class="mono">unsynced.csv</span>.</p></div>
      <div class="panel"><h2>RAM und interner Speicher</h2><dl class="kv"><dt>RAM-Ringpuffer</dt><dd>${esc(s.ram_ring.capacity)} eigene Telegramme (Seq. ${esc(s.ram_ring.oldest_seq)} – ${esc(s.ram_ring.newest_seq)})</dd>
        <dt>LittleFS (Weboberfläche)</dt><dd>${fmtBytes(s.littlefs.used_bytes)} von ${fmtBytes(s.littlefs.total_bytes)}</dd></dl>
        <p class="small muted">${fl ? 'Die Aufzeichnung liegt in einer eigenen Flash-Partition und kann die Weboberfläche nicht verdrängen.' : 'Der Funkempfang läuft unabhängig von der SD-Karte weiter: Karte und Funkchip hängen an getrennten SPI-Bussen.'}</p></div>
    </div>`;
  let dir = '/meterscope';
  const drawState = (x) => {
    const d = x.sd, k = d.counters, [t, cl] = logState(d);
    $('#sd-pill').innerHTML = pill(t, cl);
    const used = d.total_bytes ? 100 * (d.total_bytes - d.free_bytes) / d.total_bytes : 0;
    $('#sd-state').innerHTML = `${d.state === 'no_filesystem' ? '<div class="notice warn">Die Karte wurde erkannt, enthält aber kein lesbares FAT-Dateisystem (z. B. exFAT/NTFS oder leer). Zum Verwenden bitte formatieren.</div>' : ''}
      ${d.state === 'no_card' ? '<div class="notice">Keine Karte erkannt. Nach dem Einstecken wird sie innerhalb von 30 s eingebunden.</div>' : ''}
      ${d.state === 'no_filesystem' && fl ? '<div class="notice warn">Das Dateisystem im Aufzeichnungsbereich ist beschädigt. „Aufzeichnung löschen…“ legt es neu an.</div>' : ''}
      <dl class="kv">${fl ? '' : `<dt>Karte</dt><dd>${esc((d.card_type || '').toUpperCase())}${d.card_bytes ? ' · ' + fmtBytes(d.card_bytes) : ''}</dd>`}
      ${d.total_bytes ? `<dt>Belegt</dt><dd>${fmtBytes(d.total_bytes - d.free_bytes)} von ${fmtBytes(d.total_bytes)} (${esc(d.filesystem)})<div class="bar" style="margin-top:6px"><i style="width:${used.toFixed(1)}%"></i></div></dd>` : ''}
      <dt>Geschrieben</dt><dd>${fmtNum(k.lines_written)} Telegramme · ${fmtNum(k.days_written)} Tageswerte · ${fmtBytes(k.bytes_written)}</dd>
      ${d.last_write_ago_ms != null ? `<dt>Zuletzt</dt><dd>vor ${fmtMs(d.last_write_ago_ms)}</dd>` : ''}
      <dt>Ausstehend</dt><dd>${fmtNum(k.pending)}${d.waiting_for_time ? ' (warten auf NTP-Zeit)' : ''}${fl && d.next_flush_in_s != null && k.pending ? ` · nächstes Schreiben in ${fmtMs(d.next_flush_in_s * 1000)}` : ''}</dd>
      ${fl ? `<dt>Schreibvorgänge</dt><dd>${fmtNum(k.flushes)} · längster ${fmtNum(k.flush_max_ms)} ms${k.files_deleted ? ' · ' + fmtNum(k.files_deleted) + ' alte Dateien gelöscht' : ''}</dd>` : ''}
      ${fl && x.flash_wear ? `<dt>Flash-Belastung</dt><dd>${wearText(x.flash_wear)}</dd>` : ''}
      ${k.write_errors || k.records_missed ? `<dt>Probleme</dt><dd>${fmtNum(k.write_errors)} Schreibfehler · ${fmtNum(k.records_missed)} nicht gespeichert</dd>` : ''}
      ${d.last_error ? `<dt>Letzter Fehler</dt><dd>${esc(d.last_error)}</dd>` : ''}
      ${d.pins ? `<dt>Pins</dt><dd class="small">SCK ${d.pins.sck} · MISO ${d.pins.miso} · MOSI ${d.pins.mosi} · CS ${d.pins.cs}</dd>` : ''}</dl>`;
    if ($('#sd-eject')) $('#sd-eject').disabled = !(d.state === 'mounted' || d.state === 'full');
    if ($('#sd-flush')) $('#sd-flush').disabled = !(d.state === 'mounted' && k.pending > 0);
    $('#sd-format').disabled = fl ? d.state === 'formatting' : ['no_card', 'ejected', 'formatting', 'not_in_profile'].includes(d.state);
    return d;
  };
  const loadFiles = async () => {
    $('#sd-dir').textContent = dir;
    try {
      const f = await api('GET', '/storage/files?dir=' + encodeURIComponent(dir));
      const up = dir !== '/meterscope' ? `<tr><td colspan="3"><a href="#" data-dir="${esc(dir.split('/').slice(0, -1).join('/'))}">‹ zurück</a></td></tr>` : '';
      const rows = f.entries.sort((a, b) => (b.dir - a.dir) || a.name.localeCompare(b.name)).map((e) => e.dir
        ? `<tr><td colspan="3"><a href="#" data-dir="${esc(dir + '/' + e.name)}">${ico('disk')} ${esc(e.name)}</a></td></tr>`
        : `<tr><td class="mono">${esc(e.name)}</td><td class="muted">${fmtBytes(e.size)}</td><td style="text-align:right"><button class="small" data-dl="${esc(dir + '/' + e.name)}">Herunterladen</button></td></tr>`).join('');
      $('#sd-files').innerHTML = rows || up ? `<table><tbody>${up}${rows}</tbody></table>` : '<p class="muted small">Noch keine Dateien.</p>';
      $('#sd-files').querySelectorAll('[data-dir]').forEach((a) => { a.onclick = (e) => { e.preventDefault(); dir = a.dataset.dir; loadFiles(); }; });
      $('#sd-files').querySelectorAll('[data-dl]').forEach((b) => { b.onclick = () => sdDownload(b.dataset.dl); });
    } catch (e) { $('#sd-files').innerHTML = `<p class="muted small">${esc(e.message)}</p>`; }
  };
  const d0 = drawState(s);
  if (d0.state === 'mounted' || d0.state === 'full') loadFiles(); else $('#sd-files').innerHTML = `<p class="muted small">${fl ? 'Aufzeichnungsbereich nicht bereit.' : 'Keine Karte eingebunden.'}</p>`;
  every(4000, async () => { if ($('#sd-state')) drawState(await api('GET', '/storage')); });
  if ($('#sd-flush')) $('#sd-flush').onclick = async () => { try { await api('POST', '/storage/action', { action: 'flush' }); toast('Wird geschrieben…'); setTimeout(renderStorage, 2500); } catch (e) { toast(e.message); } };
  if ($('#sd-mount')) $('#sd-mount').onclick = async () => { try { await api('POST', '/storage/action', { action: 'mount' }); toast('Karte wird eingebunden…'); setTimeout(renderStorage, 2500); } catch (e) { toast(e.message); } };
  if ($('#sd-eject')) $('#sd-eject').onclick = async () => {
    if (!await confirmDlg('Karte sicher entfernen', 'Die laufenden Tageswerte werden geschrieben und die Karte abgemeldet. Danach kann sie entnommen werden. Zum erneuten Verwenden „Erneut einbinden“ wählen oder neu starten.', 'Entfernen')) return;
    try { await api('POST', '/storage/action', { action: 'eject' }); toast('Karte abgemeldet – sie kann jetzt entnommen werden.'); setTimeout(renderStorage, 1500); } catch (e) { toast(e.message); }
  };
  $('#sd-format').onclick = async () => {
    const v = await dialog(fl
      ? { title: 'Aufzeichnung löschen', text: 'ALLE aufgezeichneten Telegramme und Tageswerte im internen Flash werden unwiderruflich gelöscht und der Bereich neu angelegt. Einstellungen, Zählerliste und Weboberfläche bleiben. Während des Löschens (bis etwa eine Minute) kann der Empfang kurz stocken. Zum Bestätigen FORMATIEREN eingeben.',
        input: { label: 'Bestätigung', placeholder: 'FORMATIEREN', maxlength: 12 }, ok: 'Löschen', danger: true }
      : { title: 'SD-Karte formatieren', text: 'ALLE Daten auf der Karte werden unwiderruflich gelöscht (auch Dateien anderer Geräte). Die Karte wird als FAT32 (bzw. FAT16 bei kleinen Karten) neu angelegt. Zum Bestätigen FORMATIEREN eingeben.',
        input: { label: 'Bestätigung', placeholder: 'FORMATIEREN', maxlength: 12 }, ok: 'Formatieren', danger: true });
    if (v == null) return;
    if (v.trim().toUpperCase() !== 'FORMATIEREN') { toast('Nicht bestätigt – nichts geändert.'); return; }
    try {
      const j = await api('POST', '/storage/format', { confirm: 'FORMAT' });
      toast(fl ? 'Lösche… das kann bis zu einer Minute dauern.' : 'Formatiere… das kann bei großen Karten bis zu einer Minute dauern.', 6000);
      const r = await pollJob(j.job_id, 180);
      toast(r && r.ok ? (fl ? 'Gelöscht und neu angelegt.' : 'Formatiert und eingebunden.') : 'Fehlgeschlagen: ' + (r ? r.message : 'keine Antwort'), 6000);
      renderStorage();
    } catch (e) { toast('Abgelehnt: ' + e.message, 6000); }
  };
  $('#sd-form').onsubmit = async (e) => {
    e.preventDefault();
    const ret = Number($('#sd-ret').value);
    if (!Number.isInteger(ret) || ret < 0 || ret > 120) { toast('Aufbewahrung: 0 – 120 Monate'); return; }
    const body = { logging: $('#sd-log').checked, raw_hex: $('#sd-raw').checked, retention_months: ret };
    if (fl) {
      const m = Number($('#sd-fl').value);
      if (!Number.isInteger(m) || m < 1 || m > 60) { toast('Schreibintervall: 1 – 60 Minuten'); return; }
      body.flush_minutes = m;
    }
    try { await api('PUT', '/storage', body); toast('Gespeichert.'); } catch (ex) { toast('Abgelehnt: ' + ex.message); }
  };
}

/* ---------- Verlauf ---------- */
function barChart(rows, unit, dec) {
  const vals = rows.map((r) => (r.consumption == null ? null : Math.max(0, r.consumption)));
  const max = Math.max(0, ...vals.filter((v) => v != null)) || 1;
  return `<div class="vchart"><div class="vchart-y"><span>${fmtDec(max, dec)} ${esc(unit)}</span><span>0</span></div>
    <div class="vchart-bars">${rows.map((r, i) => `<div class="vbar${r.today ? ' today' : ''}${r.partial ? ' partial' : ''}" title="${esc(r.lbl)}: ${r.consumption == null ? 'kein Wert' : fmtDec(r.consumption, dec) + ' ' + esc(unit)}${r.today ? ' (bisher)' : ''}">
      <i style="height:${vals[i] == null ? 0 : (100 * vals[i] / max).toFixed(1)}%"></i></div>`).join('')}</div>
    <span></span><div class="chart-x small muted"><span>${esc(rows[0].lbl)}</span><span>${esc(rows[rows.length - 1].lbl)}</span></div></div>`;
}
const MONTH_DE = ['Jan', 'Feb', 'Mär', 'Apr', 'Mai', 'Jun', 'Jul', 'Aug', 'Sep', 'Okt', 'Nov', 'Dez'];
async function renderHistory() {
  const [m, s] = await Promise.all([api('GET', '/meters'), api('GET', '/storage')]);
  const sd = s.sd;
  if (!m.meters.length) { $('#view').innerHTML = '<div class="notice">Keine eigenen Zähler eingetragen. <a href="#/meters">Zähler hinzufügen</a></div>'; return; }
  if (sd.state !== 'mounted' && sd.state !== 'full') {
    $('#view').innerHTML = sd.medium === 'none'
      ? '<div class="notice">Der Verbrauchsverlauf braucht eine SD-Karte oder einen Aufzeichnungsbereich im Flash; beides hat dieses Board nicht.</div>'
      : `<div class="notice warn">Der Verbrauchsverlauf wird ${sd.medium === 'flash' ? 'im internen Flash' : 'auf der SD-Karte'} gespeichert. Zustand: ${esc(logState(sd)[0])}. <a href="#/captures">Zur Aufzeichnung</a></div>`;
    return;
  }
  S.hist = S.hist && m.meters.some((x) => x.id === S.hist.id) ? S.hist : { id: m.meters[0].id, range: 'd30' };
  const ranges = [['d7', '7 Tage'], ['d30', '30 Tage'], ['d90', '90 Tage'], ['m12', '12 Monate'], ['m36', '3 Jahre']];
  $('#view').innerHTML = `
    <div class="panel"><div class="row" style="justify-content:space-between">
      <div><label for="h-meter">Zähler</label><select id="h-meter">${m.meters.map((x) => `<option value="${esc(x.id)}"${x.id === S.hist.id ? ' selected' : ''}>${esc(x.name || x.id)} (${esc(x.id)})</option>`).join('')}</select></div>
      <div class="seg" role="group" aria-label="Zeitraum">${ranges.map(([k, t]) => `<button type="button" data-r="${k}" class="${k === S.hist.range ? 'on' : ''}">${t}</button>`).join('')}</div></div></div>
    <div class="tiles" id="h-tiles"></div>
    <div class="panel"><div class="panel-head"><h2 id="h-title">Verbrauch</h2><span class="small muted" id="h-sub"></span></div><div id="h-chart"><p class="muted small">Lade…</p></div></div>
    <div class="cols"><div class="panel"><h2>Werte</h2><div id="h-table" class="table-scroll"></div></div>
      <div class="panel"><h2>Export</h2><p class="small">Die Rohdaten liegen als CSV ${sd.medium === 'flash' ? 'im internen Flash' : 'auf der SD-Karte'} und lassen sich direkt herunterladen.</p>
        <div class="row"><button id="h-dl-daily">Tageswerte (CSV)</button><a class="btn" href="#/captures">Alle Dateien</a></div>
        <p class="small muted" style="margin-top:10px">Verbrauch eines Tages = letzter Stand des Tages minus letzter Stand des Vortags. Tage ohne Empfang werden nicht interpoliert:
          ihr Verbrauch erscheint am nächsten Tag mit Empfang (Hinweis „+n Tage“). Der heutige Wert ist vorläufig.</p></div></div>`;
  const load = async () => {
    const monthly = S.hist.range[0] === 'm';
    const count = Number(S.hist.range.slice(1));
    let h;
    try { h = await api('GET', `/history?meter_id=${S.hist.id}&resolution=${monthly ? 'month' : 'day'}&count=${count}`); } catch (e) {
      $('#h-chart').innerHTML = `<p class="muted small">${esc(e.message)}</p>`; return;
    }
    const unit = unitDe(h.unit), dec = h.decimals;
    const rows = h.rows.map((r) => ({ ...r, lbl: monthly ? `${MONTH_DE[Number(r.month.slice(5)) - 1]} ${r.month.slice(2, 4)}` : fmtDateDe(r.date).slice(0, 6) }));
    if (!rows.length) {
      $('#h-chart').innerHTML = '<p class="muted small">Noch keine Daten. Die Tageswerte entstehen mit den ersten aufgezeichneten Telegrammen.</p>';
      $('#h-table').innerHTML = ''; $('#h-tiles').innerHTML = ''; return;
    }
    const sum = rows.reduce((a, r) => a + (r.consumption || 0), 0);
    const full = rows.filter((r) => r.consumption != null && !r.today && !r.partial);
    const avg = full.length ? full.reduce((a, r) => a + r.consumption, 0) / (monthly ? full.length : full.reduce((a, r) => a + 1 + (r.gap_days || 0), 0)) : null;
    const today = !monthly ? rows.find((r) => r.today) : null;
    const prev = !monthly ? rows.filter((r) => !r.today).slice(-1)[0] : null;
    const tile = (l, v, sub) => `<div class="tile"><div class="lbl">${esc(l)}</div><div class="val">${v}</div><div class="sub">${esc(sub || '')}</div></div>`;
    $('#h-tiles').innerHTML = (monthly
      ? [tile('Im Zeitraum', fmtDec(sum, dec) + ' ' + unit, `${rows.length} Monate`), tile('Ø pro Monat', avg == null ? '–' : fmtDec(avg, dec) + ' ' + unit, 'vollständige Monate'),
        tile('Aktueller Monat', fmtDec(rows[rows.length - 1].consumption, dec) + ' ' + unit, 'bisher')]
      : [tile('Heute', today ? fmtDec(today.consumption, dec) + ' ' + unit : '–', 'bisher'), tile('Gestern', prev ? fmtDec(prev.consumption, dec) + ' ' + unit : '–', prev ? fmtDateDe(prev.date) : ''),
        tile('Im Zeitraum', fmtDec(sum, dec) + ' ' + unit, `${rows.length} ${rows.length === 1 ? "Tag" : "Tage"} mit Daten`), tile('Ø pro Tag', avg == null ? '–' : fmtDec(avg, dec) + ' ' + unit, 'ohne heute')]).join('');
    $('#h-title').textContent = monthly ? 'Verbrauch je Monat' : 'Verbrauch je Tag';
    $('#h-sub').textContent = unit ? 'in ' + unit : '';
    let crow = rows;
    if (!monthly) {  // one slot per day of the range, also without data (0.9.15)
      const byDate = new Map(rows.map((r) => [r.date, r]));
      const end = new Date((rows.find((r) => r.today) || rows[rows.length - 1]).date + 'T12:00:00');
      const now = new Date(); now.setHours(12, 0, 0, 0);
      if (now > end) end.setTime(now.getTime());
      crow = [];
      for (let i = count - 1; i >= 0; i--) {
        const d = new Date(end.getTime() - i * 86400000);
        const k = `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
        crow.push(byDate.get(k) || { date: k, consumption: null, lbl: fmtDateDe(k).slice(0, 6) });
      }
    }
    $('#h-chart').innerHTML = barChart(crow, unit, dec);
    $('#h-table').innerHTML = `<table><thead><tr><th>${monthly ? 'Monat' : 'Tag'}</th>${monthly ? '' : '<th>Zählerstand</th>'}<th>Verbrauch</th><th class="hide-sm">Telegramme</th></tr></thead><tbody>${rows.slice().reverse().map((r) => `<tr>
      <td>${monthly ? esc(MONTH_DE[Number(r.month.slice(5)) - 1] + ' ' + r.month.slice(0, 4)) : esc(fmtDateDe(r.date))}${r.today ? ' <span class="muted small">heute</span>' : ''}</td>
      ${monthly ? '' : `<td>${fmtDec(r.last, dec)} ${esc(unit)}</td>`}
      <td>${fmtDec(r.consumption, dec)} ${esc(unit)}${r.gap_days ? ` <span class="muted small">+${r.gap_days} Tage</span>` : ''}${r.partial ? ' <span class="muted small">unvollständig</span>' : ''}</td>
      <td class="hide-sm">${fmtNum(r.telegrams)}</td></tr>`).join('')}</tbody></table>`;
  };
  $('#h-meter').onchange = () => { S.hist.id = $('#h-meter').value; load(); };
  document.querySelectorAll('.seg [data-r]').forEach((b) => {
    b.onclick = () => { S.hist.range = b.dataset.r; document.querySelectorAll('.seg [data-r]').forEach((x) => x.classList.toggle('on', x === b)); load(); };
  });
  $('#h-dl-daily').onclick = () => sdDownload(`/meterscope/daily/${S.hist.id}.csv`);
  load();
}

/* ---------- E-Mail ---------- */
const MAIL_ERR = { dns_failed: 'Servername nicht auflösbar', connect_failed: 'Server nicht erreichbar', connect_timeout: 'Server antwortet nicht (Port/Firewall?)',
  timeout: 'Zeitüberschreitung', tls_failed: 'TLS-Verbindung fehlgeschlagen', certificate_invalid: 'Serverzertifikat ungültig',
  starttls_unavailable: 'Server bietet kein STARTTLS – Port/Verschlüsselung prüfen', auth_failed: 'Anmeldung abgelehnt (Benutzer/Passwort; bei Gmail & Co. ein App-Passwort verwenden)',
  tls_required: 'Anmeldung nur mit Verschlüsselung', sender_rejected: 'Absenderadresse abgelehnt', recipient_rejected: 'Empfänger abgelehnt',
  message_rejected: 'Nachricht abgelehnt', connection_lost: 'Verbindung abgebrochen', low_memory: 'zu wenig freier Arbeitsspeicher – wird später erneut versucht',
  no_network: 'kein WLAN', not_configured: 'nicht vollständig eingerichtet', smtp_error: 'Fehler vom Mailserver' };
const MAIL_STATE = { disabled: ['aus', ''], idle: ['bereit', 'ok'], sending: ['sendet…', 'warn'], error: ['Fehler beim letzten Versand', 'err'] };
const KIND_DE = { daily: 'Tagesbericht', weekly: 'Wochenbericht', monthly: 'Monatsbericht', alert: 'Warnung', test: 'Test' };
const WEEKDAYS = ['Montag', 'Dienstag', 'Mittwoch', 'Donnerstag', 'Freitag', 'Samstag', 'Sonntag'];
async function renderMail() {
  const m = await api('GET', '/mail');
  const chk = (id, on, label) => `<label class="check"><input type="checkbox" id="${id}"${on ? ' checked' : ''}> ${label}</label>`;
  $('#view').innerHTML = `
    <div class="cols">
      <div class="panel"><div class="panel-head"><h2>Status</h2><span id="ml-pill"></span></div><div id="ml-state"></div></div>
      <div class="panel"><h2>Versand</h2><div id="ml-log" class="table-scroll"></div></div>
    </div>
    <form id="ml-form" novalidate>
      <div class="panel"><h2>Mailserver</h2>
        ${chk('ml-en', m.enabled, 'E-Mail-Berichte und Warnungen aktiv')}
        <div class="formgrid">
          <div><label for="ml-host">SMTP-Server</label><input id="ml-host" list="ml-hosts" maxlength="64" value="${esc(m.host)}" placeholder="z. B. smtp.gmail.com"><div class="field-error" id="mle-host"></div>
            <datalist id="ml-hosts"><option value="smtp.gmail.com"><option value="mail.gmx.net"><option value="smtp.web.de"><option value="securesmtp.t-online.de"><option value="smtp.ionos.de"></datalist></div>
          <div><label for="ml-sec">Verschlüsselung</label><select id="ml-sec"><option value="starttls">STARTTLS (Port 587)</option><option value="tls">SSL/TLS (Port 465)</option><option value="none">keine (nur lokaler Relay, Port 25)</option></select></div>
          <div><label for="ml-port">Port</label><input id="ml-port" class="short" type="number" min="1" max="65535" value="${esc(m.port)}"><div class="field-error" id="mle-port"></div></div>
          <div><label for="ml-user">Benutzername</label><input id="ml-user" maxlength="64" autocomplete="off" spellcheck="false" value="${esc(m.username)}" placeholder="meist die E-Mail-Adresse"></div>
          <div><label for="ml-pass">Passwort</label><input id="ml-pass" type="password" maxlength="64" autocomplete="new-password" placeholder="${m.password_set ? '•••••• (unverändert)' : ''}"><div class="field-error" id="mle-pass"></div>
            ${m.password_set ? '<label class="check sub"><input type="checkbox" id="ml-pass-clear"> Gespeichertes Passwort löschen</label>' : '<input type="checkbox" id="ml-pass-clear" hidden>'}</div>
        </div>
        <div class="formgrid">
          <div><label for="ml-from">Absenderadresse</label><input id="ml-from" type="email" maxlength="64" value="${esc(m.from)}" placeholder="wmbusscope@example.de"><div class="field-error" id="mle-from"></div></div>
          <div><label for="ml-fname">Absendername</label><input id="ml-fname" maxlength="32" value="${esc(m.from_name)}"></div>
          <div><label for="ml-to">Empfänger</label><input id="ml-to" maxlength="160" spellcheck="false" value="${esc(m.recipients)}" placeholder="bis zu 3, durch Komma getrennt"><div class="field-error" id="mle-to"></div></div>
        </div>
        ${chk('ml-verify', m.verify_certificate, 'Serverzertifikat prüfen (empfohlen; Stammzertifikate der Mozilla-Liste)')}
        <p class="small muted">Bei Gmail, GMX, WEB.DE u. a. ist meist ein App-Passwort bzw. die Freigabe für „externe Programme“ nötig. Das Passwort wird nur im Gerät gespeichert (NVS, unverschlüsselt) und nie angezeigt;
          ändert sich Server, Port oder Benutzer, muss es neu eingegeben werden. Die Mails enthalten nur die eigenen Zähler.</p>
        <div class="actions"><button type="button" id="ml-test">Testmail senden</button><span id="ml-testres" class="small"></span></div></div>
      <div class="grid">
        <div class="panel"><h2>Berichte</h2>
          <div class="opt">${chk('ml-daily', m.daily_enabled, 'Tagesbericht')}<span class="fields"><span class="lbl-inline">um</span><input id="ml-dt" class="dep" type="time" value="${esc(m.daily_time)}" aria-label="Uhrzeit Tagesbericht"></span></div>
          <div class="opt">${chk('ml-weekly', m.weekly_enabled, 'Wochenbericht')}<span class="fields"><span class="lbl-inline">am</span><select id="ml-wd" class="dep" aria-label="Wochentag">${WEEKDAYS.map((d, i) => `<option value="${i + 1}"${m.weekly_day === i + 1 ? ' selected' : ''}>${d}</option>`).join('')}</select>
            <span class="lbl-inline">um</span><input id="ml-wt" class="dep" type="time" value="${esc(m.weekly_time)}" aria-label="Uhrzeit Wochenbericht"></span></div>
          <div class="opt">${chk('ml-monthly', m.monthly_enabled, 'Monatsbericht')}<span class="fields"><span class="lbl-inline">am</span><select id="ml-md" class="dep" aria-label="Tag im Monat">${Array.from({ length: 28 }, (_, i) => `<option value="${i + 1}"${m.monthly_day === i + 1 ? ' selected' : ''}>${i + 1}.</option>`).join('')}</select>
            <span class="lbl-inline">um</span><input id="ml-mt" class="dep" type="time" value="${esc(m.monthly_time)}" aria-label="Uhrzeit Monatsbericht"></span></div>
          <p class="small muted">Ist das Gerät zur Sendezeit aus oder offline, wird der Bericht bis zu 3 Stunden später nachgeholt. Der Verbrauch bezieht sich auf den Stand beim vorigen Bericht derselben Art.</p>
          <p class="small muted" style="margin-bottom:4px">Vorschau jetzt senden (ändert die Bezugswerte der regulären Berichte nicht):</p>
          <div class="row"><button type="button" data-now="daily">Tagesbericht</button><button type="button" data-now="weekly">Wochenbericht</button><button type="button" data-now="monthly">Monatsbericht</button></div></div>
        <div class="panel"><h2>Inhalt der Berichte</h2>
          ${chk('ml-c-read', m.content_readings, 'Zählerstände, Stichtagswerte und Gerätestatus')}
          ${chk('ml-c-cons', m.content_consumption, 'Verbrauch seit dem vorigen Bericht')}
          ${chk('ml-c-table', m.content_daily_table, 'Tabelle der Tageswerte (Wochen- und Monatsbericht, braucht die SD-Karte)')}
          ${chk('ml-c-rx', m.content_reception, 'Empfang (letztes Telegramm, Signal, Anzahl)')}
          ${chk('ml-c-sys', m.content_system, 'Systemzustand (Laufzeit, WLAN, MQTT, SD-Karte)')}</div>
        <div class="panel"><h2>Warnungen</h2>
          <div class="opt">${chk('ml-a-silent', m.alert_silent, 'Zähler nicht mehr empfangen seit')}<span class="fields"><input id="ml-a-sh" class="dep tiny" type="number" min="1" max="168" value="${esc(m.alert_silent_hours)}" aria-label="Stunden ohne Empfang"><span class="lbl-inline">Stunden</span></span></div>
          ${chk('ml-a-status', m.alert_status, 'Zähler meldet Batterie schwach oder Fehler')}
          <div class="opt">${chk('ml-a-limit', m.alert_limit, 'Tagesverbrauch über')}<span class="fields"><input id="ml-a-lv" class="dep short" type="number" min="0.001" step="0.001" value="${esc(m.alert_limit_value)}" aria-label="Grenzwert pro Tag in der Einheit des Zählers" title="in der Einheit des Zählers, z. B. m³"><span class="lbl-inline">m³ bzw. Zählereinheit</span></span></div>
          ${chk('ml-a-leak', m.alert_leak, 'Dauerverbrauch: innerhalb von 24 h keine Stunde ohne Verbrauch (mögliches Leck)')}
          ${chk('ml-a-sd', m.alert_sd, 'Problem mit der SD-Karte')}
          ${chk('ml-a-restart', m.alert_restart, 'Unerwarteter Neustart (Absturz, Watchdog, Unterspannung)')}
          <div class="opt" style="margin-top:14px"><span class="lbl-inline">Gleiche Warnung erneut frühestens nach</span><span class="fields"><input id="ml-a-rep" class="tiny" type="number" min="1" max="168" value="${esc(m.alert_repeat_hours)}" aria-label="Wiederholabstand in Stunden"><span class="lbl-inline">Stunden</span></span></div></div>
      </div>
      <div class="actions" style="margin:4px 0 16px"><button class="primary">Speichern</button></div>
    </form>`;
  $('#ml-sec').value = m.security;
  const defaultPort = { starttls: 587, tls: 465, none: 25 };
  $('#ml-sec').onchange = () => {
    const p = Number($('#ml-port').value);
    if (Object.values(defaultPort).includes(p)) $('#ml-port').value = defaultPort[$('#ml-sec').value];
    $('#ml-verify').disabled = $('#ml-sec').value === 'none';
  };
  $('#ml-verify').disabled = m.security === 'none';
  const deps = [['#ml-daily', ['#ml-dt']], ['#ml-weekly', ['#ml-wd', '#ml-wt']], ['#ml-monthly', ['#ml-md', '#ml-mt']], ['#ml-a-silent', ['#ml-a-sh']], ['#ml-a-limit', ['#ml-a-lv']]];
  const syncDeps = () => deps.forEach(([c, l]) => l.forEach((x) => { $(x).disabled = !$(c).checked; }));
  deps.forEach(([c]) => { $(c).addEventListener('change', syncDeps); });
  syncDeps();
  const drawState = (x) => {
    const s = x.state, [t, c] = MAIL_STATE[s.status] || [s.status, ''];
    $('#ml-pill').innerHTML = pill(t, c);
    const lk = s.last_report_date || {};
    $('#ml-state').innerHTML = `<dl class="kv">
      <dt>Gesendet</dt><dd>${fmtNum(s.sent)} seit Start · ${fmtNum(s.sent_total)} insgesamt${s.failed ? ` · ${fmtNum(s.failed)} fehlgeschlagen` : ''}</dd>
      ${s.last_error ? `<dt>Letzter Fehler</dt><dd>${esc(MAIL_ERR[s.last_error] || s.last_error)}</dd>` : ''}
      <dt>Warteschlange</dt><dd>${fmtNum(s.queued)}</dd>
      <dt>Letzte Berichte</dt><dd>Tag ${lk.daily ? esc(fmtDateDe(lk.daily)) : '–'} · Woche ${lk.weekly ? esc(fmtDateDe(lk.weekly)) : '–'} · Monat ${lk.monthly ? esc(fmtDateDe(lk.monthly)) : '–'}</dd>
      ${!s.time_synced ? '<dt>Uhrzeit</dt><dd>' + pill('nicht synchron', 'warn') + ' Berichte und Warnungen warten auf NTP</dd>' : ''}</dl>`;
    $('#ml-log').innerHTML = x.log.length ? `<table><thead><tr><th>Zeit</th><th>Art</th><th>Ergebnis</th></tr></thead><tbody>${x.log.map((e) => `<tr>
      <td class="small">${e.at_utc ? new Date(e.at_utc).toLocaleString('de-DE', { dateStyle: 'short', timeStyle: 'short' }) : '–'}</td>
      <td class="small">${esc(KIND_DE[e.type] || e.type)}<span class="sub-line">${esc(e.subject)}</span></td>
      <td class="small">${e.ok ? pill('gesendet', 'ok') : pill(e.final ? 'fehlgeschlagen' : 'wird wiederholt', e.final ? 'err' : 'warn') + ' ' + esc(MAIL_ERR[e.code] || e.code || '')}
        ${!e.ok && e.detail ? `<span class="sub-line mono">${esc(e.detail)}</span>` : ''}</td></tr>`).join('')}</tbody></table>` : '<p class="muted small">Seit dem Start wurde noch nichts gesendet.</p>';
  };
  drawState(m);
  every(4000, async () => { if ($('#ml-state')) drawState(await api('GET', '/mail')); });
  const collect = () => {
    let bad = false;
    document.querySelectorAll('#ml-form .field-error').forEach((e) => { e.textContent = ''; });
    const err = (k, msg) => { $('#mle-' + k).textContent = msg; bad = true; };
    const v = (id) => $(id).value.trim();
    const body = {
      enabled: $('#ml-en').checked, host: v('#ml-host'), port: Number(v('#ml-port')), security: $('#ml-sec').value, verify_certificate: $('#ml-verify').checked,
      username: v('#ml-user'), from: v('#ml-from'), from_name: v('#ml-fname'), recipients: v('#ml-to'),
      daily_enabled: $('#ml-daily').checked, daily_time: v('#ml-dt') || '07:00', weekly_enabled: $('#ml-weekly').checked, weekly_day: Number($('#ml-wd').value),
      weekly_time: v('#ml-wt') || '07:00', monthly_enabled: $('#ml-monthly').checked, monthly_day: Number($('#ml-md').value), monthly_time: v('#ml-mt') || '07:00',
      content_readings: $('#ml-c-read').checked, content_consumption: $('#ml-c-cons').checked, content_daily_table: $('#ml-c-table').checked,
      content_reception: $('#ml-c-rx').checked, content_system: $('#ml-c-sys').checked,
      alert_silent: $('#ml-a-silent').checked, alert_silent_hours: Number(v('#ml-a-sh')), alert_status: $('#ml-a-status').checked,
      alert_limit: $('#ml-a-limit').checked, alert_limit_value: Number(v('#ml-a-lv')), alert_leak: $('#ml-a-leak').checked, alert_sd: $('#ml-a-sd').checked,
      alert_restart: $('#ml-a-restart').checked, alert_repeat_hours: Number(v('#ml-a-rep')),
    };
    const pw = $('#ml-pass').value;
    if (pw) body.password = pw;
    if ($('#ml-pass-clear').checked) body.password_clear = true;
    const mail = /^[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}$/;
    if (body.host && !/^[A-Za-z0-9]([A-Za-z0-9.-]{0,62}[A-Za-z0-9])?$/.test(body.host)) err('host', 'Hostname oder IPv4-Adresse');
    if (body.enabled && !body.host) err('host', 'Server erforderlich');
    if (!Number.isInteger(body.port) || body.port < 1 || body.port > 65535) err('port', '1 – 65535');
    if (body.from && !mail.test(body.from)) err('from', 'gültige E-Mail-Adresse');
    if (body.enabled && !body.from) err('from', 'Absender erforderlich');
    const rc = body.recipients.split(/[,; ]+/).filter(Boolean);
    if (rc.length > 3) err('to', 'höchstens 3 Empfänger');
    if (rc.some((a) => !mail.test(a))) err('to', 'ungültige Adresse');
    if (body.enabled && !rc.length) err('to', 'mindestens ein Empfänger');
    if (body.security === 'none' && body.username) err('pass', 'Anmeldung nur mit Verschlüsselung (STARTTLS/TLS)');
    const changed = body.host !== m.host || body.port !== m.port || body.username !== m.username;
    if (m.password_set && changed && !pw && !body.password_clear) err('pass', 'Server/Benutzer geändert – Passwort bitte neu eingeben');
    if (!(body.alert_limit_value > 0)) body.alert_limit_value = m.alert_limit_value;
    return bad ? null : body;
  };
  $('#ml-form').onsubmit = async (e) => {
    e.preventDefault();
    const body = collect();
    if (!body) return;
    try { await api('PUT', '/mail', body); toast('Gespeichert.'); renderMail(); } catch (ex) { toast('Abgelehnt: ' + ex.message, 6000); }
  };
  $('#ml-test').onclick = async () => {
    const body = collect();
    if (!body) return;
    const out = $('#ml-testres');
    out.textContent = 'Sende Testmail…';
    try {
      const j = await api('POST', '/mail/test', body);
      const r = await pollJob(j.job_id, 90);
      out.innerHTML = !r ? 'Keine Antwort.' : r.ok ? pill('Testmail gesendet', 'ok') + ` <span class="muted">(${(r.duration_ms / 1000).toFixed(1)} s)</span>`
        : pill('Fehlgeschlagen', 'err') + ' ' + esc(MAIL_ERR[r.code] || r.code) + (r.message ? `<span class="sub-line mono">${esc(r.message)}</span>` : '');
    } catch (ex) { out.textContent = 'Fehler: ' + ex.message; }
  };
  document.querySelectorAll('[data-now]').forEach((b) => {
    b.onclick = async () => {
      try {
        const j = await api('POST', '/mail/send', { report: b.dataset.now });
        toast(KIND_DE[b.dataset.now] + ' wird gesendet…');
        const r = await pollJob(j.job_id, 90);
        toast(!r ? 'Keine Antwort.' : r.ok ? 'Gesendet.' : 'Fehlgeschlagen: ' + (MAIL_ERR[r.code] || r.code), 6000);
      } catch (ex) { toast('Abgelehnt: ' + ex.message, 6000); }
    };
  });
}
const MQTT_STATE = { disabled: ['deaktiviert', ''], waiting_network: ['wartet auf WLAN', 'warn'], connecting: ['verbindet…', 'warn'], connected: ['verbunden', 'ok'], error: ['Fehler', 'err'] };
const MQTT_ERR = { dns_failed: 'Hostname nicht auflösbar', tcp_connect_failed: 'Broker nicht erreichbar (TCP)', timeout: 'Zeitüberschreitung',
  connection_lost: 'Verbindung verloren', bad_credentials: 'Benutzer/Passwort falsch', not_authorized: 'nicht autorisiert',
  client_id_rejected: 'Client-ID abgelehnt', server_unavailable: 'Broker nicht verfügbar', bad_protocol: 'Protokoll nicht unterstützt', no_network: 'kein WLAN' };
async function renderMqtt() {
  const m = await api('GET', '/mqtt');
  const b = m.base_topic;
  $('#view').innerHTML = `
    <div class="grid">
      <div class="panel"><h2>Status</h2><div id="q-state"></div></div>
      <div class="panel"><h2>Topics</h2><dl class="kv">
        <dt>Verfügbarkeit</dt><dd class="mono">${esc(b)}/status</dd>
        <dt>Gerät</dt><dd class="mono">${esc(b)}/state</dd>
        <dt>Zählerstand</dt><dd class="mono">${esc(b)}/meter/&lt;id&gt;/value</dd>
        <dt>Zählerdiagnose</dt><dd class="mono">${esc(b)}/meter/&lt;id&gt;/state</dd>
        <dt>Rohtelegramme</dt><dd class="mono">${esc(b)}/meter/&lt;id&gt;/telegram</dd>
        <dt>Discovery</dt><dd class="mono">${esc(m.discovery_prefix)}/…/${esc(m.node_id)}…</dd></dl>
        <p class="small muted">Gesendet werden nur eigene Zähler. Geräte in Reichweite werden nie per MQTT weitergegeben.</p></div>
    </div>
    <form class="panel" id="q-form" novalidate><h2>Einstellungen</h2>
      <label class="check"><input type="checkbox" id="q-en" ${m.enabled ? 'checked' : ''}> MQTT einschalten</label>
      <fieldset class="group"><legend>Broker</legend>
        <div class="formgrid">
          <div><label for="q-host">Adresse (Hostname oder IP)</label><input id="q-host" maxlength="64" autocomplete="off" spellcheck="false" value="${esc(m.host)}" placeholder="z. B. 192.168.1.10"><div class="field-error" id="qe-host"></div></div>
          <div><label for="q-port">Port</label><input id="q-port" class="short" type="number" min="1" max="65535" value="${esc(m.port)}" placeholder="1883"><div class="field-error" id="qe-port"></div></div>
          <div><label for="q-user">Benutzername (optional)</label><input id="q-user" maxlength="64" autocomplete="off" spellcheck="false" value="${esc(m.username)}"></div>
          <div><label for="q-pass">Passwort (optional)</label><input id="q-pass" type="password" maxlength="64" autocomplete="new-password" placeholder="${m.password_set ? '•••••• (unverändert)' : ''}"><div class="field-error" id="qe-pass"></div>
            ${m.password_set ? '<label class="check sub"><input type="checkbox" id="q-pass-clear"> Gespeichertes Passwort löschen</label>' : '<input type="checkbox" id="q-pass-clear" hidden>'}</div>
        </div>
        <p class="hint">Ohne TLS – nur im vertrauenswürdigen lokalen Netz verwenden. Wird Adresse, Port oder Benutzer geändert, muss das Passwort neu eingegeben werden (es wird nie an einen anderen Server gesendet).</p>
      </fieldset>
      <fieldset class="group"><legend>Topics</legend>
        <div class="formgrid">
          <div><label for="q-pfx">Topic-Präfix</label><input id="q-pfx" maxlength="32" spellcheck="false" value="${esc(m.topic_prefix)}"><div class="field-error" id="qe-pfx"></div></div>
          <div><label for="q-cid">Client-ID</label><input id="q-cid" maxlength="32" spellcheck="false" value="${esc(m.client_id)}" placeholder="leer = ${esc(m.client_id_effective)}"><div class="field-error" id="qe-cid"></div></div>
        </div>
        <label class="check"><input type="checkbox" id="q-raw" ${m.raw_telegrams ? 'checked' : ''}> Rohtelegramme eigener Zähler zusätzlich senden (für einen lokalen Decoder wie wmbusmeters)</label>
      </fieldset>
      <fieldset class="group"><legend>Home Assistant</legend>
        <label class="check"><input type="checkbox" id="q-disc" ${m.discovery ? 'checked' : ''}> Geräte automatisch in Home Assistant anlegen (MQTT-Discovery)</label>
        <div class="formgrid"><div><label for="q-dpfx">Discovery-Präfix</label><input id="q-dpfx" maxlength="32" spellcheck="false" value="${esc(m.discovery_prefix)}" placeholder="homeassistant"><div class="field-error" id="qe-dpfx"></div></div></div>
      </fieldset>
      <div class="actions"><button class="primary">Speichern und verbinden</button><button type="button" id="q-test">Verbindung testen</button><span id="q-testres" class="small"></span></div>
    </form>
    <div class="panel"><h2>Home Assistant</h2>
      <p>Mit aktivierter Discovery erscheinen in Home Assistant (MQTT-Integration) automatisch das Gerät <b>wMBusScope</b> mit Diagnosewerten
        und je eigenem Zähler ein Gerät mit <b>Zählerstand</b> (m³, <span class="mono">total_increasing</span> – geeignet für das Energie-Dashboard und Utility Meter),
        Signalstärke, letztem Empfang, Telegrammzähler und Dekodierstatus.</p>
      <p class="small muted">Ein Zähler wird angemeldet, sobald nach dem Start ein Telegramm von ihm empfangen wurde. Ein aus dem Speicher wiederhergestellter Stand
        wird nicht erneut als neuer Messwert gesendet. Wird ein Zähler aus der Liste entfernt, verschwindet er auch aus Home Assistant.</p></div>`;
  const drawState = (x) => {
    const st = x.state, [txt, cls] = MQTT_STATE[st.status] || [st.status, ''];
    $('#q-state').innerHTML = `<dl class="kv"><dt>Zustand</dt><dd>${pill(txt, cls)}${st.last_error ? ' ' + esc(MQTT_ERR[st.last_error] || st.last_error) : ''}</dd>
      ${st.connected_for_ms !== undefined ? `<dt>Verbunden seit</dt><dd>${fmtMs(st.connected_for_ms)}</dd>` : ''}
      ${st.retry_in_ms !== undefined ? `<dt>Nächster Versuch</dt><dd>in ${Math.ceil(st.retry_in_ms / 1000)} s</dd>` : ''}
      <dt>Verbindungen</dt><dd>${esc(st.connects)} · Abbrüche ${esc(st.disconnects)} · Fehlversuche ${esc(st.connect_failures)}</dd>
      <dt>Gesendet</dt><dd>${fmtNum(st.published)} Nachrichten${st.publish_failed ? ` · ${fmtNum(st.publish_failed)} fehlgeschlagen` : ''}</dd>
      <dt>Discovery</dt><dd>${fmtNum(st.discovery_messages)} Konfigurationen</dd>
      ${x.raw_telegrams ? `<dt>Rohtelegramme</dt><dd>${fmtNum(st.raw_published)} gesendet · ${fmtNum(st.raw_dropped)} verworfen</dd>` : ''}</dl>`;
  };
  drawState(m);
  every(3000, async () => drawState(await api('GET', '/mqtt')));
  const deps = () => { $('#q-dpfx').disabled = !$('#q-disc').checked; };
  $('#q-disc').onchange = deps; deps();
  const collect = () => {
    let bad = false;
    const err = (k, msg) => { $('#qe-' + k).textContent = msg; bad = true; };
    document.querySelectorAll('#q-form .field-error').forEach((e) => { e.textContent = ''; });
    const v = (id) => $(id).value.trim();
    const body = { enabled: $('#q-en').checked, host: v('#q-host'), port: Number(v('#q-port')), username: v('#q-user'),
      client_id: v('#q-cid'), topic_prefix: v('#q-pfx'), discovery: $('#q-disc').checked, discovery_prefix: v('#q-dpfx'), raw_telegrams: $('#q-raw').checked };
    const pw = $('#q-pass').value;
    if (pw) body.password = pw;
    if ($('#q-pass-clear').checked) body.password_clear = true;
    if (body.host && !/^[A-Za-z0-9]([A-Za-z0-9.-]{0,62}[A-Za-z0-9])?$/.test(body.host)) err('host', 'Hostname oder IPv4-Adresse');
    if (body.enabled && !body.host) err('host', 'Broker erforderlich');
    if (!Number.isInteger(body.port) || body.port < 1 || body.port > 65535) err('port', '1 – 65535');
    if (body.client_id && !/^[A-Za-z0-9_-]{1,32}$/.test(body.client_id)) err('cid', 'nur A–Z a–z 0–9 _ -');
    const tp = /^[A-Za-z0-9_-]+(\/[A-Za-z0-9_-]+)*$/;
    if (!tp.test(body.topic_prefix) || body.topic_prefix.length > 32) err('pfx', 'z. B. wmbusscope (keine Platzhalter + #)');
    if (!tp.test(body.discovery_prefix) || body.discovery_prefix.length > 32) err('dpfx', 'Standard: homeassistant');
    const changed = body.host !== m.host || body.port !== m.port || body.username !== m.username;
    if (m.password_set && changed && !pw && !body.password_clear) err('pass', 'Broker/Benutzer geändert – Passwort bitte neu eingeben');
    return bad ? null : body;
  };
  $('#q-form').onsubmit = async (e) => {
    e.preventDefault();
    const body = collect();
    if (!body) return;
    if (m.discovery && !body.discovery && !await confirmDlg('Discovery abschalten', 'Die wMBusScope-Geräte und -Entitäten werden aus Home Assistant entfernt. Fortfahren?', 'Abschalten')) return;
    try { await api('PUT', '/mqtt', body); toast('Gespeichert.'); renderMqtt(); } catch (ex) { toast('Abgelehnt: ' + ex.message, 6000); }
  };
  $('#q-test').onclick = async () => {
    const body = collect();
    if (!body) return;
    if (!body.host) { $('#qe-host').textContent = 'Broker erforderlich'; return; }
    const out = $('#q-testres');
    out.textContent = 'Teste…';
    try {
      const j = await api('POST', '/mqtt/test', body);
      for (let i = 0; i < 30; i++) {
        await new Promise((r) => setTimeout(r, 1000));
        const x = await api('GET', '/jobs/' + j.job_id);
        if (x.state === 'done') {
          out.innerHTML = x.result.ok ? pill('Verbindung erfolgreich', 'ok') : pill('Fehlgeschlagen', 'err') + ' ' + esc(MQTT_ERR[x.result.code] || x.result.message);
          return;
        }
      }
      out.textContent = 'Keine Antwort.';
    } catch (ex) { out.textContent = 'Fehler: ' + ex.message; }
  };
}

/* ---------- System ---------- */
// Feature report from /capabilities (PLAN_HARDWARE phase 1): state + reason.
const FEAT_STATE = { available: ['verfügbar', 'ok'], not_built: ['nicht enthalten', ''], no_hardware: ['keine Hardware', 'warn'],
  insufficient_memory: ['zu wenig Speicher', 'warn'], disabled: ['ausgeschaltet', ''], error: ['Störung', 'err'] };
const FEAT_GROUPS = [
  ['Funk', [['radio_rx', 'Funkempfang'], ['mode_c1', 'Modus C1'], ['mode_t1', 'Modus T1'], ['mode_s1', 'Modus S1'], ['payload_decoding', 'Dekodierung auf dem Gerät'], ['device_list', 'Geräteliste']]],
  ['Schnittstellen', [['usb_serial', 'USB (NDJSON)'], ['wifi', 'WLAN'], ['http_api', 'REST-API'], ['websocket', 'Live-Stream (WebSocket)'], ['web_ui', 'Weboberfläche'], ['oled', 'Display']]],
  ['Speicher', [['sd_logging', 'Aufzeichnung (SD/Flash)'], ['history', 'Verbrauchsverlauf']]],
  ['Dienste', [['mqtt', 'MQTT'], ['home_assistant_discovery', 'Home-Assistant-Discovery'], ['mqtt_tls', 'MQTT mit TLS'], ['email', 'E-Mail'], ['email_tls', 'E-Mail mit TLS'], ['ota', 'OTA-Update'], ['battery', 'Akkumessung']]]];
function featuresPanel(cap) {
  const f = cap && cap.features;
  if (!f) return '';
  const known = new Set(FEAT_GROUPS.flatMap(([, l]) => l.map(([k]) => k)));
  const extra = Object.keys(f).filter((k) => !known.has(k)).map((k) => [k, k]);
  const groups = extra.length ? [...FEAT_GROUPS, ['Weitere', extra]] : FEAT_GROUPS;
  const row = ([k, label]) => {
    const x = f[k];
    if (!x) return '';
    const [txt, cls] = FEAT_STATE[x.state] || [x.state, ''];
    return `<tr><td>${esc(label)}</td><td>${pill(txt, cls)}</td><td class="small muted">${esc(x.reason || '')}</td></tr>`;
  };
  return `<div class="panel"><h2>Funktionen</h2><p class="small muted">Was diese Firmware auf diesem Board kann, mit Grund, wenn etwas fehlt. Erkennung beim Start, Zustände live.</p>
    <div class="tablewrap"><table><thead><tr><th>Funktion</th><th>Status</th><th>Grund</th></tr></thead><tbody>${
      groups.map(([g, l]) => `<tr><th colspan="3">${esc(g)}</th></tr>${l.map(row).join('')}`).join('')}</tbody></table></div></div>`;
}

// Memory plan from /capabilities (PLAN_HARDWARE phase 2).
function resourcesPanel(cap) {
  const r = cap && cap.resources;
  if (!r) return '';
  const a = r.allocated || {};
  const row = (k, v) => `<dt>${esc(k)}</dt><dd>${v}</dd>`;
  const alloc = (plan, got, bytes) => `${fmtNum(got)}${got !== plan ? ` <span class="small muted">(geplant ${fmtNum(plan)})</span>` : ''} · ${fmtBytes(bytes)}`;
  return `<div class="panel"><h2>Speicherplan</h2><p class="small muted">Beim Start aus der erkannten Hardware berechnet: ${r.tier === 'psram' ? 'mit PSRAM' : 'ohne PSRAM'}${r.source !== 'auto' ? ', mit Board-Vorgaben' : ''}${r.buffers_in_psram ? ', Puffer im PSRAM' : ''}.</p>
    <dl class="kv">${row('Geräteliste', alloc(r.max_devices, a.devices, a.devices_bytes))}${row('Telegrammspeicher', alloc(r.telegram_ring, a.telegram_ring, a.telegram_ring_bytes))}
      ${row('Live-Ansichten', fmtNum(r.live_views))}${row('WS-Warteschlange je Ansicht', fmtNum(r.ws_queue_per_client))}
      ${row('Telegramme je Seite', fmtNum(r.telegrams_per_page))}${row('Geräte je Seite', fmtNum(r.devices_per_page))}
      ${row('Gleichzeitige Antworten', fmtNum(r.json_in_flight))}${row('Webserver-Reserve', `${fmtBytes(r.web_min_free)} frei, Block ${fmtBytes(r.web_min_block)}`)}</dl></div>`;
}

const RESET_DE = { power_on: 'Einschalten', external: 'Reset-Taste', software: 'Neustart durch die Firmware', panic: 'Absturz', interrupt_watchdog: 'Watchdog (Interrupt)',
  task_watchdog: 'Watchdog (Task)', other_watchdog: 'Watchdog', deep_sleep: 'Aufwachen aus dem Tiefschlaf', brownout: 'Unterspannung', sdio: 'SDIO', unknown: 'unbekannt (z. B. Reset über USB)' };
const BAT_DE = { not_available: 'keine Akkumessung auf diesem Board', not_calibrated: 'Messung vorhanden, nicht kalibriert' };
async function renderSystem() {
  // /diagnostics already contains the /system object (one request less).
  const [d, logs, cap] = await Promise.all([api('GET', '/diagnostics'), api('GET', '/logs?limit=24'), api('GET', '/capabilities').catch(() => null)]);
  const sys = d.system;
  const hw = d.hardware;
  const inv = hw.inventory || {};
  $('#view').innerHTML = `<div class="grid">
    <div class="panel"><h2>Firmware</h2><dl class="kv"><dt>Version</dt><dd>${esc(sys.firmware)}</dd><dt>Build</dt><dd>${esc(sys.build)}</dd><dt>IDF</dt><dd>${esc(sys.idf)}</dd>
      <dt>Board</dt><dd>${esc(sys.board_name)}</dd><dt>Boot-ID</dt><dd class="mono">${esc(sys.boot_id)}</dd><dt>Letzter Start durch</dt><dd>${esc(RESET_DE[sys.reset_reason] || sys.reset_reason)}</dd><dt>Laufzeit</dt><dd>${fmtMs(sys.uptime_ms)}</dd></dl></div>
    <div class="panel"><h2>Erkannte Hardware</h2><dl class="kv"><dt>MCU</dt><dd>${esc(sys.mcu.model)} rev ${esc(sys.mcu.revision)}, ${esc(sys.mcu.cores)} ${sys.mcu.cores === 1 ? 'Kern' : 'Kerne'}, ${esc(sys.mcu.cpu_mhz)} MHz</dd>
      <dt>Flash</dt><dd>${fmtBytes(sys.memory.flash_size)}</dd><dt>PSRAM</dt><dd>${sys.memory.psram_size ? fmtBytes(sys.memory.psram_size) : 'keiner'}</dd>
      <dt>RAM nach dem Start</dt><dd>${inv.heap_8bit_free_after_start == null ? 'wird 30 s nach dem Start gemessen' : `${fmtBytes(inv.heap_8bit_free_after_start)} frei, größter Block ${fmtBytes(inv.heap_8bit_max_block_after_start)}`}</dd>
      <dt>Funkchip</dt><dd>${esc(hw.radio.family_detected)} (${esc(hw.radio.status)}${hw.radio.reg_version ? ', RegVersion ' + esc(hw.radio.reg_version) : ''})</dd><dt>OLED</dt><dd>${esc(hw.oled.status)}</dd>
      <dt>SD</dt><dd>${hw.sd.present_in_profile ? esc(hw.sd.status) : 'kein Slot im Boardprofil'}</dd><dt>Akku</dt><dd>${esc(BAT_DE[hw.battery.status] || hw.battery.status)}</dd></dl></div>
    <div class="panel"><h2>Speicher und Tasks</h2><dl class="kv"><dt title="byte-adressierbarer Heap: die Grenze für Puffer, Webserver und TLS">RAM frei</dt><dd>${fmtNum(sys.memory.heap_8bit_free)} B (größter Block ${fmtNum(sys.memory.heap_8bit_max_block)} B)</dd>
      <dt>RAM min. seit Start</dt><dd>${fmtNum(sys.memory.heap_8bit_min_free)} B</dd><dt title="inkl. IRAM, nur für Code/32-Bit-Zugriffe nutzbar">Heap gesamt frei / min.</dt><dd>${fmtNum(sys.memory.heap_free)} / ${fmtNum(sys.memory.heap_min_free)} B</dd>
      ${Object.entries(d.task_stack_free_bytes).map(([k, v]) => `<dt>Stack ${esc(k)}</dt><dd>${fmtNum(v)} B frei</dd>`).join('')}
      <dt>HTTP-Anfragen</dt><dd>${fmtNum(d.api.http_requests)} (Fehler ${fmtNum(d.api.http_errors)})</dd><dt>WS-Events</dt><dd>${fmtNum(d.api.ws_events_sent)} gesendet, ${fmtNum(d.api.ws_events_dropped)} verworfen</dd>
      <dt>Auth-Fehler</dt><dd>${fmtNum(d.api.auth_failures)}</dd></dl></div>
    <div class="panel"><h2>Aktionen</h2><div class="row"><button id="s-self">Selbsttest starten</button><button id="s-find" title="Status-LED blinkt 15 s schnell">Gerät finden</button><button class="danger" id="s-restart">Neu starten…</button>${S.tokenAuth ? '<button id="s-logout">Abmelden</button>' : ''}</div>
      <div id="s-selfres" class="small" style="margin-top:8px"></div>
      <p class="small muted">OTA-Update und getrennter Werksreset folgen in einer späteren Version. Wiederherstellung jederzeit per USB (siehe Hilfe).</p></div>
    <div class="panel"><h2>Zugriff</h2>${S.tokenAuth ? `<p class="small">Aktuell: <b id="s-acc"></b></p>
      <p class="small muted">„Offen im WLAN“: Jeder im lokalen Netz kann Daten sehen und den Empfang bedienen; WLAN-Änderungen, Netzwerk-Reset, Neustart und dieser Schalter verlangen weiter das Token. „Token erforderlich“: Jeder Zugriff braucht das Token.</p>
      <div class="row"><button id="s-acc-open">Offen im WLAN</button><button id="s-acc-token">Token erforderlich</button></div>`
      : '<p class="small">Offen im lokalen Netz. Die Token-Anmeldung ist in dieser Firmware abgeschaltet: Jeder im WLAN kann das Gerät bedienen, auch WLAN-Einstellungen und Neustart. Nur in einem vertrauenswürdigen Netz betreiben, kein Portforwarding.</p>'}</div></div>
    ${featuresPanel(cap)}
    ${resourcesPanel(cap)}
    <div class="panel"><h2>Systemlog (redigiert)</h2><pre class="hex">${esc(logs.items.map((l) => `${fmtMs(l.uptime_ms).padStart(12)}  ${l.level.padEnd(5)}  ${l.msg}`).join('\n'))}</pre></div>`;
  $('#s-self').onclick = async () => { const r = await api('POST', '/diagnostics/selftest'); $('#s-selfres').innerHTML = `Ergebnis: ${r.result === 'pass' ? pill('bestanden', 'ok') : pill('fehlgeschlagen', 'err')} · Radio-Task ${r.radio_task_responds ? 'antwortet' : 'antwortet nicht'} · LittleFS ${r.littlefs_mounted ? 'ok' : 'fehlt'}`; };
  $('#s-find').onclick = () => api('POST', '/led/action', { action: 'locate' }).then(() => toast('Die Status-LED blinkt jetzt 15 s lang schnell.')).catch((e) => toast('Nicht möglich: ' + e.message, 6000));
  $('#s-restart').onclick = async () => { if (!await confirmDlg('Neustart', 'Gerät neu starten? Der Funkempfang ist für einige Sekunden unterbrochen. Die letzten Zählerstände werden vorher gesichert.', 'Neu starten', true)) return; try { await api('POST', '/system/restart'); toast('Neustart…'); } catch (e) { toast('Fehler: ' + e.message); } };
  if (!S.tokenAuth) return;
  $('#s-logout').onclick = () => { forgetToken(); toast('Gespeichertes Token entfernt.'); if (S.access === 'token') renderLogin(); };
  $('#s-logout').textContent = 'Gespeichertes Token entfernen';
  $('#s-acc').textContent = S.access === 'open' ? 'Offen im WLAN' : 'Token erforderlich';
  const setAcc = async (mode) => {
    try { await api('PUT', '/access', { mode }); S.access = mode; toast('Zugriffsmodus geändert.'); renderSystem(); } catch (e) { toast('Fehler: ' + e.message); }
  };
  $('#s-acc-open').onclick = () => setAcc('open');
  $('#s-acc-token').onclick = async () => { if (await confirmDlg('Zugriffsmodus', 'Ab sofort braucht jeder Zugriff das API-Token. Fortfahren?', 'Umstellen')) setAcc('token'); };
}

/* ---------- Device classes, support levels, value labels (0.9.0) ---------- */
const CLASS_DE = { unknown: 'unbekannt', water: 'Wasserzähler', cold_water: 'Kaltwasserzähler', warm_water: 'Warmwasserzähler', hot_water: 'Heißwasserzähler',
  heat: 'Wärmezähler', cooling: 'Kältezähler', heat_cooling: 'Wärme-/Kältezähler', heat_cost_allocator: 'Heizkostenverteiler', electricity: 'Stromzähler',
  gas: 'Gaszähler', oil: 'Ölzähler', steam: 'Dampfzähler', compressed_air: 'Druckluftzähler', pressure: 'Drucksensor', smoke_detector: 'Rauchwarnmelder',
  gas_detector: 'Gaswarnmelder', room_sensor: 'Raumsensor', door_window: 'Tür-/Fensterkontakt', pulse_counter: 'Impulszähler', voltage_sensor: 'Spannungssensor',
  ad_converter: 'A/D-Wandler', breaker: 'Schalter (Strom)', valve: 'Ventil', display: 'Anzeigeeinheit', repeater: 'Repeater', radio_converter: 'Funkmodul/-konverter',
  comm_controller: 'Kommunikationsgerät', system_component: 'Systemkomponente', waste_water: 'Abwasserzähler', garbage: 'Abfallzähler', other: 'sonstiges' };
const classDe = (c) => CLASS_DE[c] || MEDIUM_DE[c] || c || 'unbekannt';
const CLASS_ICON = { water: 'drop', cold_water: 'drop', warm_water: 'drop', hot_water: 'drop', waste_water: 'drop', heat: 'flame', heat_cooling: 'flame', steam: 'flame',
  cooling: 'snow', heat_cost_allocator: 'radiator', electricity: 'bolt', voltage_sensor: 'bolt', breaker: 'bolt', gas: 'gas', oil: 'gas', compressed_air: 'gas',
  smoke_detector: 'smoke', gas_detector: 'smoke', room_sensor: 'thermo', pressure: 'thermo', repeater: 'relay', radio_converter: 'relay', comm_controller: 'relay' };
const CERT_DE = { identified: 'eindeutig über Hersteller, Version und Typ', suspected: 'vermutet (Version nicht eindeutig)', none: 'nicht in der Datenbank' };
const LEVEL_DE = { 1: 'Hersteller bekannt', 2: 'Gerätetyp erkannt', 3: 'Modell identifiziert', 4: 'Decoder implementiert', 5: 'mit Referenztelegrammen getestet', 6: 'mit realer Hardware verifiziert' };
const DRIVER_DE = { none: 'kein Decoder', oms: 'OMS/EN 13757-3 generisch', qds_walkby: 'QUNDIS Kurztelegramm', techem_mkradio3: 'Techem MK Radio 3',
  techem_mkradio4: 'Techem MK Radio 4', techem_fhkv3: 'Techem FHKV data III', ei_smoke: 'Ei Electronics Rauchwarnmelder' };
function classCell(d) {
  const ic = CLASS_ICON[d.device_class] || 'chip';
  const cls = classDe(d.device_class || d.device_type_name);
  const tip = [d.model ? 'Modell: ' + d.model : '', (d.model_certainty || d.model) ? 'Erkennung: ' + (CERT_DE[d.model_certainty || 'identified'] || d.model_certainty) : '', d.device_type_name ? 'Medium: ' + (MEDIUM_DE[d.device_type_name] || d.device_type_name) : ''].filter(Boolean).join('\n');
  return `<span class="dev-cls" title="${esc(tip)}"><svg class="i" aria-hidden="true"><use href="#i-${ic}"/></svg>${esc(cls)}</span>${d.model ? `<span class="dev-model">${esc(d.model)}${d.model_certainty === 'suspected' ? ' (vermutet)' : ''}</span>` : ''}`;
}
function levelCell(d) {
  const l = d.support_level || 0;
  const bars = [1, 2, 3, 4, 5, 6].map((i) => `<i class="${i <= l ? 'on' : ''}"></i>`).join('');
  const tip = `Stufe ${l}/6: ${LEVEL_DE[l] || 'nichts bekannt'}${d.driver && d.driver !== 'none' ? '\nDecoder: ' + (DRIVER_DE[d.driver] || d.driver) : ''}`;
  return `<span title="${esc(tip)}"><span class="lvl" aria-label="Unterstützungsstufe ${l} von 6">${bars}</span> <span class="small muted">${l}</span></span>`;
}
const VALUE_DE = { total: 'Zählerstand', due_value: 'Stichtagswert', due_date: 'Stichtag', month_value: 'Monatswert', month_date: 'Monatsstichtag',
  consumption_since_due: 'Verbrauch seit Stichtag', current_date: 'Aktuelles Datum', current_hca: 'Einheiten aktuelle Periode', previous_hca: 'Einheiten Vorperiode',
  previous_date: 'Stichtag Vorperiode', temp_room: 'Raumtemperatur', temp_radiator: 'Heizkörpertemperatur', error_date: 'Fehlerdatum', tpl_status: 'Gerätestatus',
  status: 'Fehlerflags', head_status: 'Melderstatus', dust_level: 'Verschmutzungsgrad (0–31)', battery_voltage: 'Batteriespannung', obstacle_distance: 'Hindernisabstand',
  alarm_counter: 'Rauchalarme', last_alarm_date: 'Letzter Rauchalarm', removed_counter: 'Demontagen', last_remove_date: 'Letzte Demontage', duration_removed: 'Dauer demontiert',
  test_button_counter: 'Testknopf betätigt', test_button_last_date: 'Letzter Test', installation_date: 'Installationsdatum', last_sound_check_date: 'Letzter Signaltest',
  message_datetime: 'Zeitstempel des Melders', battery_change_date: 'Batteriewechsel', qds_walk_by: 'QUNDIS-Kurztelegramm',
  battery_percent: 'Batterie', battery_days: 'Batterie-Restlaufzeit' };
const QTY_DE = { volume: 'Volumen', energy: 'Energie', mass: 'Masse', power: 'Leistung', volume_flow: 'Durchfluss', mass_flow: 'Massenstrom',
  flow_temperature: 'Vorlauftemperatur', return_temperature: 'Rücklauftemperatur', temperature_difference: 'Temperaturdifferenz', external_temperature: 'Außen-/Raumtemperatur',
  pressure: 'Druck', date: 'Datum', datetime: 'Datum/Uhrzeit', hca_units: 'Heizkosten-Einheiten', on_time: 'Einschaltdauer', operating_time: 'Betriebsdauer',
  fabrication_no: 'Fabrikationsnummer', enhanced_id: 'Erweiterte Kennung', bus_address: 'Busadresse', error_flags: 'Fehlerflags', digital_input: 'Digitaleingang',
  digital_output: 'Digitalausgang', cumulation_counter: 'Zähler', reset_counter: 'Rücksetzungen', voltage: 'Spannung', current: 'Strom', relative_humidity: 'Rel. Luftfeuchte',
  dimensionless: 'Wert (dimensionslos)', remaining_battery_life: 'Batterie-Restlaufzeit', battery_operating_time: 'Batterie-Betriebszeit', model_version: 'Modell/Version',
  hardware_version: 'Hardwareversion', firmware_version: 'Firmwareversion', software_version: 'Softwareversion', parameter_set: 'Parametersatz', access_number: 'Zugriffszähler',
  customer: 'Kunde', customer_location: 'Kundenstandort', duration_of_tariff: 'Tarifdauer', duration_since_readout: 'Zeit seit Auslesung', storage_interval: 'Speicherintervall',
  rf_level: 'Funkpegel', temperature: 'Temperatur', text: 'Text' };
function valueLabel(v) {
  if (VALUE_DE[v.key]) return VALUE_DE[v.key];
  const m = /^volume_delta_s(\d+)$/.exec(v.key);
  if (m) return `Volumendifferenz Speicher ${m[1]}`;
  const me = /^energy_delta_s(\d+)$/.exec(v.key);
  if (me) return `Energiedifferenz Speicher ${me[1]}`;
  if (v.kind === 'flags' && v.key !== 'status' && v.key !== 'head_status') return `Status „${v.key}“`;
  let l = QTY_DE[v.quantity] || v.key;
  const sfx = [];
  if (/_forward/.test(v.key)) sfx.push('vorwärts');
  if (/_backward/.test(v.key)) sfx.push('rückwärts');
  if (v.function === 'maximum') sfx.push('Maximum');
  if (v.function === 'minimum') sfx.push('Minimum');
  if (v.function === 'during_error') sfx.push('bei Fehler');
  if (v.storage) sfx.push('Speicher ' + v.storage);
  if (v.tariff) sfx.push('Tarif ' + v.tariff);
  if (v.subunit) sfx.push('Untereinheit ' + v.subunit);
  if (v.quantity === 'other' || v.quantity === 'unknown') l = 'Feld ' + v.key;
  return l + (sfx.length ? ` (${sfx.join(', ')})` : '');
}
function valuesTable(vals) {
  const fmt = (v) => {
    if (v.value == null) return '<span class="muted">nicht gesetzt</span>';
    if (v.kind === 'number') return `<b>${esc(fmtValue(v.value))}</b> ${esc(UNIT_DE[v.unit] || v.unit || '')}`;
    if (v.kind === 'date') return esc(fmtDateDe(v.value));
    if (v.kind === 'datetime') { const [d, t] = v.value.split('T'); return esc(fmtDateDe(d) + ' ' + t); }
    if (v.kind === 'flags') return v.value === 'OK' ? pill('OK', 'ok') : v.value.split(' ').map((x) => pill(x, 'warn')).join(' ');
    return v.raw ? `<span class="mono small" title="nicht interpretierte Rohdaten">${esc(v.value)}</span>` : esc(v.value);
  };
  return `<div class="tablewrap"><table class="values"><thead><tr><th>Messwert</th><th>Wert</th><th class="hide-sm">Schlüssel</th><th class="hide-sm">Quelle</th></tr></thead><tbody>${
    vals.map((v) => `<tr><td>${esc(valueLabel(v))}</td><td>${fmt(v)}</td><td class="hide-sm mono small">${esc(v.key)}</td><td class="hide-sm small muted">${v.source === 'driver' ? 'Herstellerformat' : 'Datensatz'}</td></tr>`).join('')}</tbody></table></div>`;
}
const UNIT_DE = { 'm³': 'm³', HCA: 'Einh.' };

/* ---------- Compatibility ---------- */
async function renderCompat() {
  const c = await api('GET', '/catalog');
  const lv = c.families_per_level || {};
  $('#view').innerHTML = `
    <div class="panel"><h2>Unterstützte Geräte</h2>
      <p class="small">wMBusScope erkennt Hersteller, Geräteart und – soweit bekannt – das Modell jedes empfangenen Geräts aus dem unverschlüsselten Kopf des Telegramms, also auch bei verschlüsselten Geräten. Ob die Messwerte gelesen werden können, hängt vom Decoder und der Verschlüsselung ab.</p>
      <dl class="kv"><dt>Herstellerkennungen</dt><dd>${fmtNum(c.manufacturers)}</dd><dt>Gerätefamilien</dt><dd>${fmtNum(c.families)} (${fmtNum(c.models)} Kennungen)</dd>
        <dt>Decoder</dt><dd>${c.drivers.filter((d) => d.id !== 'none').map((d) => esc(DRIVER_DE[d.id] || d.name)).join(', ')}</dd>
        <dt>Entschlüsselung</dt><dd>OMS Security Mode 5 (AES-128-CBC), ELL AES-128-CTR (z. B. Kamstrup), QUNDIS-Kurztelegramm – nur eigene Zähler mit hinterlegtem Schlüssel</dd></dl>
      <div class="tablewrap" style="margin-top:10px"><table><thead><tr><th>Stufe</th><th>Bedeutung</th><th>Familien</th></tr></thead><tbody>
        ${[1, 2, 3, 4, 5, 6].map((i) => `<tr><td>${levelCell({ support_level: i })}</td><td>${esc(LEVEL_DE[i])}</td><td>${i >= 3 ? fmtNum(lv[i] || 0) : '–'}</td></tr>`).join('')}</tbody></table></div>
      <p class="small muted">Quelle der Erkennungsdaten: wmbusmeters (nur Kennungen) und DLMS-Herstellerliste. Stufe 5 = Hauptwert stimmt bei allen vergleichbaren öffentlichen Referenztelegrammen mit wmbusmeters überein; Kompakttelegramme sind davon ausgenommen. Zähler hinter einem Funkaufsatz werden wie bei wmbusmeters über die Kennung im Transportkopf erkannt. Eine Liste aller Geräte nach Geräteart mit ihrem Prüfstand steht in der <a href="https://github.com/SleXx88/wMBusScope/blob/main/docs/GERAETE.md" target="_blank" rel="noopener">Geräteliste</a> im Repository. Mit einem echten Gerät geprüft ist bisher nur der QUNDIS Q water 5.5.</p></div>
    <div class="panel"><h2>Gerätefamilien</h2>
      <div class="filters"><input id="cf-q" placeholder="Modell, Hersteller suchen…" aria-label="Gerätefamilien suchen" value="${esc(S.compat.q)}">
        <select id="cf-cls" aria-label="Geräteart"><option value="">alle Gerätearten</option>${c.classes.filter((x) => x !== 'unknown').map((x) => `<option value="${esc(x)}">${esc(classDe(x))}</option>`).join('')}</select>
        <select id="cf-lvl" aria-label="Mindeststufe"><option value="">alle Stufen</option><option value="4">ab Stufe 4 (Decoder)</option><option value="5">ab Stufe 5 (getestet)</option></select></div>
      <div id="cf-table" class="tablewrap" style="margin-top:8px"></div><div class="row" id="cf-pages"></div></div>
    <div class="panel"><h2>Herstellerkennungen</h2>
      <div class="filters"><input id="cm-q" placeholder="Kennung oder Name, z. B. QDS oder Techem" aria-label="Hersteller suchen"></div>
      <div id="cm-table" class="tablewrap" style="margin-top:8px"><p class="small muted">Suchbegriff eingeben.</p></div></div>`;
  $('#cf-cls').value = S.compat.cls;
  $('#cf-lvl').value = S.compat.lvl;
  let tq = null;
  const go = () => { S.compat.off = 0; loadFamilies(); };
  $('#cf-q').oninput = () => { S.compat.q = $('#cf-q').value; clearTimeout(tq); tq = setTimeout(go, 300); };
  $('#cf-cls').onchange = () => { S.compat.cls = $('#cf-cls').value; go(); };
  $('#cf-lvl').onchange = () => { S.compat.lvl = $('#cf-lvl').value; go(); };
  let tm = null;
  $('#cm-q').oninput = () => { clearTimeout(tm); tm = setTimeout(loadManufacturers, 300); };
  await loadFamilies();
}
async function loadFamilies() {
  const p = new URLSearchParams({ offset: S.compat.off, limit: 15 });
  if (S.compat.q) p.set('q', S.compat.q);
  if (S.compat.cls) p.set('class', S.compat.cls);
  if (S.compat.lvl) p.set('min_level', S.compat.lvl);
  const r = await api('GET', '/catalog/families?' + p);
  const el = $('#cf-table');
  if (!el) return;
  el.innerHTML = r.families.length ? `<table><thead><tr><th>Modell / Familie</th><th>Geräteart</th><th class="hide-sm">Kennungen (Hersteller, Version, Typ)</th><th>Decoder</th><th>Stufe</th></tr></thead><tbody>${
    r.families.map((f) => `<tr><td>${esc(f.model)}<span class="dev-model mono">${esc(f.id)}${f.reference_telegrams ? ' · ' + f.reference_telegrams + ' Referenztelegramme' : ''}</span></td>
      <td>${classCell({ device_class: f.class })}</td><td class="hide-sm mono small">${esc(f.detect.slice(0, 8).join('  '))}${f.detect.length > 8 ? ' …' : ''}</td>
      <td>${esc(DRIVER_DE[f.driver] || f.driver)}</td><td>${levelCell({ support_level: f.support_level, driver: f.driver })}</td></tr>`).join('')}</tbody></table>`
    : '<p class="muted">Keine passende Gerätefamilie.</p>';
  const pg = $('#cf-pages');
  const from = r.offset + 1, to = r.offset + r.families.length;
  pg.innerHTML = r.total > 15 ? `<span class="small muted">${from}–${to} von ${r.total}</span><span style="flex:1"></span><button id="cf-prev" ${r.offset ? '' : 'disabled'}>Zurück</button><button id="cf-next" ${to < r.total ? '' : 'disabled'}>Weiter</button>` : `<span class="small muted">${r.total} Familien</span>`;
  const prev = $('#cf-prev'), next = $('#cf-next');
  if (prev) prev.onclick = () => { S.compat.off = Math.max(0, S.compat.off - 15); loadFamilies(); };
  if (next) next.onclick = () => { S.compat.off += 15; loadFamilies(); };
}
async function loadManufacturers() {
  const q = $('#cm-q').value.trim();
  const el = $('#cm-table');
  if (!q) { el.innerHTML = '<p class="small muted">Suchbegriff eingeben.</p>'; return; }
  const r = await api('GET', '/catalog/manufacturers?' + new URLSearchParams({ q, limit: 50 }));
  el.innerHTML = r.manufacturers.length ? `<table><thead><tr><th>Kennung</th><th>M-Feld</th><th>Name</th></tr></thead><tbody>${
    r.manufacturers.map((m) => `<tr><td class="mono">${esc(m.code)}</td><td class="mono small">${esc(m.m_field)}</td><td>${esc(m.name)}</td></tr>`).join('')}</tbody></table>${r.total > 50 ? `<p class="small muted">${r.total} Treffer, die ersten 50 angezeigt.</p>` : ''}`
    : '<p class="muted">Keine Herstellerkennung gefunden.</p>';
}

/* ---------- Help ---------- */
const HELP_TOC = [['h-start', 'Kurzstart'], ['h-setup', 'Einrichtung'], ['h-pages', 'Seiten'], ['h-radio', 'Funkmodi'], ['h-values', 'Verbrauchswerte'],
  ['h-crypt', 'Verschlüsselung'], ['h-store', 'Aufzeichnung'], ['h-mqtt', 'MQTT'], ['h-fbh', 'Fußbodenheizung'], ['h-mail', 'E-Mail'], ['h-led', 'Display und LED'], ['h-trouble', 'Fehlersuche'],
  ['h-terms', 'Begriffe'], ['h-api', 'API'], ['h-usb', 'USB'], ['h-boards', 'Boards']];
async function renderHelp() {
  const sec = (id, title, body) => `<div class="panel" id="${id}"><h2>${esc(title)}</h2>${body}</div>`;
  $('#view').innerHTML = `<div class="panel"><div class="toc" role="navigation" aria-label="Inhalt der Hilfe">${HELP_TOC.map(([id, t]) => `<button type="button" data-to="${id}">${esc(t)}</button>`).join('')}</div>
      <p class="small muted" style="margin:8px 0 0">Version, Lizenz und verwendete Komponenten stehen unter <a href="#/info">Info</a>.</p></div>
  ${sec('h-fbh', 'Fußbodenheizung (FHZ-Monitor)', `<p>Nur im Build <span class="mono">heltec_v4_fbh</span> für die FHZ-Monitor-Platine: zwei 1-Wire-Busse mit DS18B20 (Vorlauf GPIO 4, Rücklauf GPIO 6) und acht Ventileingänge über Optokoppler (K1–K8 = GPIO 38, 39, 40, 41, 42, 47, 48, 3).</p>
    <ul><li>Fühler werden über ihre 64-Bit-Adresse zugeordnet (gleiche Schreibweise wie die <span class="mono">address</span> in ESPHome). Neue Fühler erscheinen nach „Busse neu durchsuchen“ und lassen sich per Klick übernehmen.</li>
    <li>Ein Heizkreis verbindet einen Vorlauf- und einen Rücklauffühler; die Spreizung ist Vorlauf minus Rücklauf.</li>
    <li>Ventile sind „offen“, solange am Eingang die 24-V-Ansteuerung des Stellantriebs anliegt (300 ms entprellt). „Invertiert“ dreht die Logik um.</li>
    <li>In Home Assistant erscheint ein eigenes Gerät <b>Fußbodenheizung</b> mit Temperaturen, Spreizungen und Ventilen. Antwortet ein Fühler nicht mehr, wird er nach 15 Minuten „nicht verfügbar“.</li>
    <li>Das Auslesen läuft in einem eigenen Task auf Kern 0 mit niedriger Priorität; der Funkempfang auf Kern 1 wird dadurch nicht gebremst.</li></ul>`)}
  ${sec('h-start', 'Kurzstart', `<ol>
    <li>Eigene Zählernummer unter „Eigene Zähler“ eintragen (8 Stellen vom Typenschild) – oder unter „Geräte in Reichweite“ den eigenen Zähler suchen und per Klick übernehmen.</li>
    <li>Empfang läuft standardmäßig im Profil C1T1 (868,95 MHz). Die Antenne möglichst nahe am Zähler und nicht direkt an Metall platzieren.</li>
    <li>Telegramme kommen je nach Zählerkonfiguration selten (z. B. alle 7–8 Minuten). Ein kurzer Test ohne Treffer beweist nichts.</li>
    <li>Verschlüsselte Zähler brauchen den AES-Schlüssel vom Messdienstleister (siehe Verschlüsselung).</li></ol>`)}
  ${sec('h-setup', 'Erste Einrichtung und Netzwerk', `<ol>
    <li>Ohne WLAN-Konfiguration öffnet das Gerät das WLAN <b>wMBusScope-XXXX</b> (XXXX = Ende der MAC-Adresse). Das Passwort wird beim ersten Start zufällig erzeugt. Das Display zeigt bis zum Abschluss der Einrichtung nur abwechselnd Logo mit Version, WLAN-Name mit Passwort und einen QR-Code, den die Handykamera zum Verbinden scannen kann. Ohne Display per USB: <code>python tools/wmbusscope.py auth show</code>.</li>
    <li>Mit diesem WLAN verbinden (QR-Code oder Passwort) und <code>http://192.168.4.1/</code> öffnen – die Adresse steht auch neben dem QR-Code.</li>
    <li>Unter „Netzwerk“ das Heim-WLAN wählen, Passwort eingeben, DHCP oder feste IPv4-Adresse einstellen und „Testen und anwenden“ klicken.</li>
    <li>Die neue Adresse innerhalb des Bestätigungsfensters (Standard 5 Minuten) mit „Übernehmen“ bestätigen. Ohne Bestätigung, bei falschen Daten oder nach einem Neustart vor der Bestätigung kehrt das Gerät zur vorherigen Einstellung zurück.</li></ol>
    <p class="small muted">Der Hostname lautet standardmäßig <code>wmbusscope-xxxx</code>. Ist das Heim-WLAN länger als 60 s weg, öffnet sich zusätzlich wieder das Geräte-WLAN (einstellbar). Der Funkempfang läuft in jedem Fall weiter.</p>`)}
  ${sec('h-pages', 'Die Seiten im Überblick', `<dl class="kv hkv">
    <dt>Dashboard</dt><dd>Funkstatus, Zähler eigener und aller Telegramme, Verlauf je eigenem Zähler, Warnungen</dd>
    <dt>Eigene Zähler</dt><dd>Zählerliste pflegen, Namen, AES-Schlüssel, letzter Stand, Empfangsstatistik und Messwerte</dd>
    <dt>Verlauf</dt><dd>Tagesverbrauch und Stundenverlauf aus der Aufzeichnung</dd>
    <dt>Geräte in Reichweite</dt><dd>alle empfangenen wM-Bus-Geräte mit Kopfdaten, nur im Arbeitsspeicher; per Klick als eigenen Zähler übernehmen</dd>
    <dt>Live-Telegramme</dt><dd>Telegramme eigener Zähler mit Rohdaten und Feldinterpretation; „Pause“ hält nur die Anzeige an, nicht den Empfang</dd>
    <dt>Analyse</dt><dd>Signalstärke, Sendeintervalle, CRC-Fehler und Verluste</dd>
    <dt>Funk</dt><dd>Empfangsprofil, Expertenparameter; „Anwenden“ gilt bis zum Neustart, „Speichern“ dauerhaft</dd>
    <dt>Netzwerk</dt><dd>WLAN, IP-Adresse, Geräte-WLAN, Hostname, Zeitserver und Zeitzone</dd>
    <dt>MQTT / Home Assistant</dt><dd>Broker, Topics und automatische Einrichtung in Home Assistant</dd>
    <dt>E-Mail</dt><dd>Tages-, Wochen- und Monatsberichte sowie Warnungen per E-Mail</dd>
    <dt>Display und LED</dt><dd>Displayseiten, Einschaltdauer, Nachtmodus, Taste, eigene Display-Hardware und Status-LED</dd>
    <dt>Aufzeichnung</dt><dd>Speicherung eigener Telegramme und Tageswerte auf SD-Karte oder im internen Flash</dd>
    <dt>System</dt><dd>Firmware, Hardware, Speicher, Protokoll, Selbsttest, Neustart und Zugriffsmodus</dd>
    <dt>Kompatibilität</dt><dd>erkannte Hersteller, Gerätefamilien und Decoder mit Unterstützungsstufe</dd></dl>`)}
  ${sec('h-radio', 'Funkmodi', `<dl class="kv hkv"><dt>C1</dt><dd>868,95 MHz, 100 kcps NRZ, Frame A oder B. Häufigster Modus moderner Zähler.</dd>
    <dt>T1</dt><dd>868,95 MHz, 100 kcps, 3-aus-6-Kodierung. Wird zusammen mit C1 empfangen (Profil C1T1).</dd>
    <dt>C1T1 breit</dt><dd>wie C1T1 mit breiterem Empfangsfilter – hilft bei Zählern mit größerer Frequenzabweichung, empfängt aber etwas mehr Rauschen.</dd>
    <dt>S1</dt><dd>868,30 MHz, 32,768 kcps Manchester. In dieser Firmware noch nicht implementiert.</dd></dl>
    <p class="small muted">wMBusScope empfängt nur. Es sendet nie auf 868 MHz und verändert keine Zähler.</p>`)}
  ${sec('h-values', 'Verbrauchswerte', `<p>Aus unverschlüsselten Telegrammen dekodiert wMBusScope den Hauptwert (Volumen, Energie oder HKV-Einheiten, aktueller Stand) sowie die Uhrzeit des Zählers; bei eigenen Zählern zusätzlich alle weiteren Messwerte wie Stichtagswerte. Angezeigt wird immer der zuletzt empfangene Stand – kein Live-Wert, keine Interpolation. Werte fremder Geräte werden nur im Arbeitsspeicher gehalten und nicht weitergegeben. Bitte Fernmeldegeheimnis und Datenschutz beachten (Aussendungen, die nicht für einen selbst bestimmt sind).</p>
    <p>Bei Wärme- und Kältezählern ist die Energie der Hauptwert. Gaszähler senden ihren Stand oft als „unkorrigiert“ oder „im Normzustand“; beides gilt als Hauptwert. Sitzt ein Zähler hinter einem Funkaufsatz, trägt der äußere Kopf die Kennung des Aufsatzes. Dann wird das Modell wie bei wmbusmeters über die Kennung im Transportkopf erkannt; Adresse und Zählernummer bleiben die des Funktelegramms.</p>
    <p><b>Batterie:</b> Angezeigt wird nur, was das Gerät selbst sendet. Eine Prozentangabe kommt nur von wenigen Geräten (z. B. Axioma), andere senden die Restlaufzeit oder die Spannung, die meisten nur eine Warnung. „Kein Batteriealarm“ heißt deshalb nur, dass das Gerät keine Warnung meldet, nicht dass die Batterie voll ist. Gewarnt wird über das Statusbyte und über die Statusflags der Hersteller, deren Bedeutung aus den Treiberbeschreibungen von wmbusmeters stammt. Die gesetzten Flags stehen unter „Herstellerstatus“.</p>
    <p class="small muted">Die Werte dienen der Information und ersetzen keine Abrechnung. Maßgeblich ist die Anzeige des Zählers.</p>`)}
  ${sec('h-crypt', 'Verschlüsselung', `<p>„Security Mode 0“ bedeutet unverschlüsselt. Bei Mode 5 ist ein gerätespezifischer AES-Schlüssel vom Messdienstleister nötig; ohne ihn zeigt wMBusScope „Schlüssel nötig“ (API: <code>key_required</code>). Kamstrup und einige andere verschlüsseln stattdessen im erweiterten Kopf (ELL, AES-CTR); auch das wird mit dem Schlüssel entschlüsselt. Mode 7 wird erkannt, aber noch nicht entschlüsselt. Kompakte Telegramme (CI 79, 7B, 73) werden noch nicht ausgewertet, Werte kommen dann nur aus den vollständigen Telegrammen. Es gibt keine Schlüsselsuche.</p>
    <p>Den Schlüssel unter „Eigene Zähler“ beim jeweiligen Zähler hinterlegen (32 Hexadezimalzeichen). Er lässt sich danach nur ersetzen oder löschen, nicht mehr anzeigen, und erscheint in keinem Log, Export oder MQTT-Topic.</p>
    <p class="small muted">Gespeichert wird er im internen Speicher (NVS) ohne Flash-Verschlüsselung: Wer das Gerät in die Hand bekommt, kann ihn auslesen.</p>`)}
  ${sec('h-store', 'Aufzeichnung und Verlauf', `<p>Telegramme eigener Zähler und daraus berechnete Tageswerte werden auf der SD-Karte gespeichert oder – bei Boards ohne SD-Slot und mit 8 oder 16 MB Flash (Heltec V2, V3, V4) – im internen Flash. Geschrieben wird gesammelt (Standard alle 15 Minuten), um den Flash zu schonen; vor einem geplanten Neustart wird alles geschrieben. Ist der Speicher fast voll, werden die ältesten Telegrammdateien gelöscht, die Tageswerte bleiben.</p>
    <p class="small muted">Ohne Aufzeichnung gibt es keinen Verlauf und keine Verbrauchsseiten auf dem Display. Ohne Uhrzeit (NTP) wartet ein Telegramm bis zu 10 Minuten auf die Zeit.</p>`)}
  ${sec('h-mqtt', 'MQTT und Home Assistant', `<p>wMBusScope sendet an einen MQTT-Broker im eigenen Netz. Topics beginnen mit <code>wmbusscope/&lt;MAC&gt;/</code>: <code>status</code> (online/offline), <code>state</code> (Diagnose), <code>meter/&lt;ID&gt;/value</code> und <code>meter/&lt;ID&gt;/state</code> je eigenem Zähler, optional <code>meter/&lt;ID&gt;/telegram</code> mit dem Rohtelegramm für einen eigenen Decoder.</p>
    <p>Mit „Home Assistant Discovery“ legt Home Assistant Gerät und Sensoren selbst an. Zählerstände sind als <code>total_increasing</code> gekennzeichnet und eignen sich für das Energie-Dashboard und Verbrauchszähler (Utility Meter). Zusatzwerte stehen in <code>meter/&lt;ID&gt;/extra</code>, darunter <code>battery_low</code> (Statusbyte oder Batterieflag des Herstellers) und, wenn das Gerät sie sendet, Batterie in Prozent, Restlaufzeit und Spannung.</p>
    <p class="small muted">Es werden nur eigene Zähler gesendet, nie fremde Geräte und nie Schlüssel.</p>`)}
  ${sec('h-mail', 'E-Mail-Berichte', `<p>Berichte mit Zählerständen und Verbrauch täglich, wöchentlich oder monatlich sowie Warnungen (z. B. kein Empfang eines eigenen Zählers). Versand per SMTP mit SSL/TLS (Port 465), STARTTLS (587) oder unverschlüsselt an ein Relay im LAN (25). Das Serverzertifikat wird gegen die eingebauten Mozilla-Stammzertifikate geprüft.</p>
    <p class="small muted">TLS braucht rund 50 KB zusammenhängenden Arbeitsspeicher. Auf Boards ohne PSRAM wird der Versand bei zu wenig Speicher abgelehnt (<code>low_memory</code>) statt den Empfang zu gefährden.</p>`)}
  ${sec('h-led', 'Display und Status-LED', `<p>Nach dem Einschalten erscheint kurz das Logo mit der Firmwareversion. Danach zeigt das Display reihum Übersicht, Zählerstände, Verbrauch (heute, gestern, Woche ab Montag, Monat ab dem 1.) und ein Balkendiagramm der letzten 7 Tage je eigenem Zähler – berechnet aus den gespeicherten Tageswerten, daher nur mit Aufzeichnung.</p>
    <dl class="kv hkv small"><dt>LED: kurzer Blitz</dt><dd>Telegramm eines eigenen Zählers</dd><dt>schwaches Flackern</dt><dd>Funkaktivität (optional)</dd><dt>kurzes Glimmen alle 5 s</dt><dd>Herzschlag (optional)</dd>
      <dt>langer Puls alle 4 s</dt><dd>Empfang gestoppt</dd><dt>Doppelblitz alle 3 s</dt><dd>kein Heim-WLAN</dd>
      <dt>1 s an / 1 s aus</dt><dd>Einrichtung über das Geräte-WLAN</dd><dt>2× pro Sekunde</dt><dd>Funkchip-Fehler</dd><dt>Dreifachblitz</dt><dd>abgesicherter Modus</dd><dt>4× pro Sekunde, 15 s</dt><dd>„Gerät finden“</dd></dl>
    <p class="small muted">Einstellungen unter „Display und LED“; dort und unter „System“ lässt sich das Gerät per Blinken wiederfinden.</p>`)}
  ${sec('h-trouble', 'Fehlersuche', `<dl class="kv hkv">
    <dt>Kein Telegramm vom eigenen Zähler</dt><dd>Zählernummer prüfen (8 Stellen, führende Nullen). Unter „Geräte in Reichweite“ nachsehen, ob überhaupt etwas empfangen wird. Mindestens 20–30 Minuten warten. Sendet der Zähler nur im S-Mode, kann diese Firmware ihn noch nicht empfangen.</dd>
    <dt>Viele CRC-Fehler, schwaches Signal</dt><dd>Antenne prüfen und anders platzieren, Abstand zu Metall, USB-Netzteil und WLAN-Router vergrößern; ggf. Profil „C1T1 breit“ probieren.</dd>
    <dt>„Schlüssel nötig“</dt><dd>Der Zähler ist verschlüsselt; Schlüssel beim Messdienstleister oder Vermieter erfragen.</dd>
    <dt>Weboberfläche nicht erreichbar</dt><dd>IP-Adresse steht auf dem Display und im Router. Nach 60 s ohne Heim-WLAN erscheint das Geräte-WLAN. Sonst über USB zurücksetzen.</dd>
    <dt>Keine Uhrzeit, kein Verlauf</dt><dd>Zeitserver (NTP) unter „Netzwerk“ prüfen; das Gerät braucht dafür Zugang zum Zeitserver im LAN oder Internet.</dd>
    <dt>LED blitzt dreifach, Gerät nicht erreichbar</dt><dd>Abgesicherter Modus nach drei Abstürzen in Folge: Der Funkempfang und USB laufen weiter, Netzwerk, Weboberfläche und Display sind aus. Strom kurz trennen startet normal; das Protokoll lässt sich per USB lesen (<code>wmbusscope.py logs --port COM7</code>).</dd></dl>`)}
  ${sec('h-terms', 'Begriffe', `<dl class="kv hkv small">
    <dt>wM-Bus</dt><dd>Wireless M-Bus (EN 13757-4), Funkstandard für Verbrauchszähler; OMS ist das darauf aufbauende Profil</dd>
    <dt>Telegramm</dt><dd>eine Funkaussendung eines Zählers</dd><dt>RSSI</dt><dd>Empfangsstärke in dBm; −60 ist stark, −100 sehr schwach</dd>
    <dt>CRC</dt><dd>Prüfsumme; „gültig“ heißt fehlerfrei empfangen</dd><dt>Frame A/B</dt><dd>zwei Rahmenformate im C-Mode</dd>
    <dt>CI-Feld</dt><dd>gibt an, wie die Nutzdaten aufgebaut sind</dd><dt>Security Mode</dt><dd>Art der Verschlüsselung (0 = keine, 5 = AES-128-CBC, 7 = AES mit Schlüsselableitung)</dd>
    <dt>AMR / Walk-by</dt><dd>regelmäßige Aussendung für Fernauslesung / häufigere Aussendung für das Ablesen im Vorbeigehen</dd>
    <dt>Herstellerkennung</dt><dd>drei Buchstaben, z. B. QDS für QUNDIS</dd></dl>
    <p class="small muted">Beispiel QUNDIS Q water 5.5 (Datenblatt): C-Mode Walk-by alle 112 s (08–18 Uhr), AMR alle 450 s ganztägig; S-Mode AMR alle 4 h. Die tatsächliche Konfiguration hängt vom Zähler ab.</p>`)}
  ${sec('h-api', 'API', `<p>REST unter <code>/api/v1</code>. ${S.tokenAuth ? 'Im Modus „Offen im WLAN“ ohne Anmeldung; geschützte Aktionen und der Modus „Token erforderlich“ verlangen <code>Authorization: Bearer &lt;Token&gt;</code>.' : 'Ohne Anmeldung (Token-Prüfung in dieser Firmware abgeschaltet).'} Maschinenlesbare Beschreibung: <a href="/api/v1/openapi.json">/api/v1/openapi.json</a>. Live-Ereignisse über WebSocket <code>/ws/live</code> mit Einmal-Ticket aus <code>POST /api/v1/ws/ticket</code>.</p>
    <p class="small muted">Zusätzlich gibt es über USB (115200 Baud) einen zeilenweisen JSON-Kanal. Das Kommandozeilenwerkzeug <code>tools/wmbusscope.py</code> im Quellcode nutzt beide Wege.</p>`)}
  ${sec('h-usb', 'Wiederherstellung und Update über USB', `<pre class="hex">python tools/wmbusscope.py ports
python tools/wmbusscope.py network status --port COM7
python tools/wmbusscope.py network reset --port COM7   # Geräte-WLAN, Zähler bleiben erhalten
python tools/wmbusscope.py auth show --port COM7       # AP-Passwort anzeigen</pre>
    <p>Updates laufen derzeit über USB. Am einfachsten mit den fertigen Dateien aus den <a href="https://github.com/SleXx88/wMBusScope/releases" target="_blank" rel="noopener">Releases</a>: Für ein Update nur die Dateien <code>…-firmware.bin</code> (an 0x10000) und <code>…-web.bin</code> flashen, dann bleiben Einstellungen und Zähler erhalten. Die Datei <code>…-komplett.bin</code> ist für die Erstinstallation und setzt alle Einstellungen zurück. Wer selbst baut: <code>pio run -e &lt;Board&gt; -t upload</code> und <code>-t uploadfs</code> für die Weboberfläche. Ein Update über WLAN (OTA) gibt es noch nicht.</p>
    <p class="small muted">Nicht bestätigte Netzwerkänderungen werden nach Ablauf des Bestätigungsfensters und nach jedem Neustart automatisch zurückgenommen. Nur HTTP ohne TLS: ausschließlich in vertrauenswürdigen lokalen Netzen betreiben, kein Portforwarding.</p>`)}
  ${sec('h-boards', 'Unterstützte Boards', `<p>Alle Boards brauchen die 868-MHz-Ausführung und haben das gleiche 0,96-Zoll-OLED (SSD1306, 128 × 64). Im Alltag getestet: LILYGO T3 V1.6/V1.6.1 (SX1276) und Heltec WiFi LoRa 32 V4 (SX1262). Auf echter Hardware gestartet, Empfang noch nicht geprüft: TTGO LoRa32 V2.0.</p>
    <p>Gebaut, aber ohne Hardware geprüft: LILYGO T3 V1.3, T3 V1.6.1 mit TCXO, T3-S3 V1.x mit SX1262 oder SX1276, TTGO LoRa32 V1.0, Heltec WiFi LoRa 32 V1, V2 und V3. Für jedes Board gibt es eine eigene Firmware-Datei; welches Profil läuft, steht unter <a href="#/info">Info</a>.</p>
    <p class="small muted">Nicht geeignet: Varianten mit SX1278 (433 MHz) oder SX1280 (2,4 GHz). Boards ohne dieses Display (z. B. Heltec Wireless Stick, LILYGO T-Beam) haben kein Profil.</p>`)}`;
  document.querySelectorAll('.toc [data-to]').forEach((b) => { b.onclick = () => document.getElementById(b.dataset.to)?.scrollIntoView({ behavior: 'smooth', block: 'start' }); });
}

/* ---------- Info ---------- */
// Project facts shown on the info page. Keep THIRD_PARTY in step with platformio.ini.
const ABOUT = {
  publisher: 'Martin Teske', github_user: 'SleXx88', repo: 'https://github.com/SleXx88/wMBusScope', year: '2026',
  license: 'GPL-3.0-or-later',  // D40
};
const THIRD_PARTY = [
  ['Arduino-ESP32', '2.0.17', 'LGPL-2.1-or-later', 'https://github.com/espressif/arduino-esp32'],
  ['ESP-IDF (mit FreeRTOS, lwIP, mbedTLS)', '4.4.7', 'Apache-2.0 (FreeRTOS: MIT, lwIP: BSD-3-Clause)', 'https://github.com/espressif/esp-idf'],
  ['ESPAsyncWebServer', '3.12.1', 'LGPL-3.0', 'https://github.com/ESP32Async/ESPAsyncWebServer'],
  ['AsyncTCP', '3.6.1', 'LGPL-3.0', 'https://github.com/ESP32Async/AsyncTCP'],
  ['ArduinoJson', '7.4.3', 'MIT', 'https://github.com/bblanchon/ArduinoJson'],
  ['ESP8266 and ESP32 OLED driver for SSD1306 displays', '4.6.2', 'MIT', 'https://github.com/ThingPulse/esp8266-oled-ssd1306'],
  ['PubSubClient', '2.8', 'MIT', 'https://github.com/knolleary/pubsubclient'],
  ['OneWire (nur Build heltec_v4_fbh)', '2.3.8', 'MIT-artig (Jim Studt, Paul Stoffregen u. a.)', 'https://github.com/PaulStoffregen/OneWire'],
  ['QR Code generator (Nayuki, ESP-IDF-Komponente qrcode)', '4.4.7', 'MIT (Wrapper: Apache-2.0)', 'https://github.com/nayuki/QR-Code-generator'],
  ['Mozilla-Stammzertifikate (über certifi)', 'eingebettet', 'MPL-2.0', 'https://github.com/certifi/python-certifi'],
  ['Herstellerliste (DLMS-FLAG-Kennungen) aus wmbusmeters', 'eingebettet', 'CC0-1.0', 'https://github.com/wmbusmeters/wmbusmeters'],
  ['Neuere Herstellerkennungen aus dem DLMS-FLAG-Verzeichnis', 'eingebettet', 'nur Fakten (Kennung, Firma, Land)', 'https://www.dlms.com/flag-id-directory/'],
];
const LICENSE_DE = {
  'GPL-3.0-or-later': 'GNU General Public License v3.0 oder später', 'GPL-3.0-only': 'GNU General Public License v3.0',
  'AGPL-3.0-or-later': 'GNU Affero General Public License v3.0 oder später', MIT: 'MIT-Lizenz', 'Apache-2.0': 'Apache License 2.0',
};
async function renderInfo() {
  const [sys, cap] = await Promise.all([api('GET', '/system'), api('GET', '/capabilities').catch(() => null)]);
  const radio = cap && cap.hardware && cap.hardware.radio;
  const logo = ($('#nav .logo') || {}).innerHTML || '';
  const lic = ABOUT.license
    ? `<a href="https://spdx.org/licenses/${esc(ABOUT.license)}.html" target="_blank" rel="noopener">${esc(LICENSE_DE[ABOUT.license] || ABOUT.license)}</a> <span class="muted mono small">${esc(ABOUT.license)}</span>`
    : `${pill('noch nicht festgelegt', 'warn')} <span class="small muted">bis dahin alle Rechte beim Herausgeber</span>`;
  const ext = (url, text) => `<a href="${esc(url)}" target="_blank" rel="noopener">${esc(text || url.replace(/^https:\/\//, ''))}</a>`;
  $('#view').innerHTML = `
    <div class="panel about-head"><span class="about-logo" aria-hidden="true">${logo}</span>
      <div><h2>wMBusScope</h2><p>Lokaler Empfänger und Diagnosewerkzeug für Wireless M-Bus (EN 13757-4, OMS) auf ESP32 mit SX1276/SX1262 – ohne Cloud, nur Empfang.</p>
        <div class="row">${pill('Firmware ' + sys.firmware, 'ok')}${/-(alpha|beta|rc)/i.test(sys.firmware) ? pill('Vorabversion', 'warn') : ''}${pill(sys.board_name)}${pill('nur Empfang (RX)')}</div></div></div>
    <div class="grid">
      <div class="panel"><h2>Software</h2><dl class="kv"><dt>Firmware</dt><dd>${esc(sys.firmware)}</dd><dt>Erstellt</dt><dd>${esc(sys.build)}</dd>
        <dt>Weboberfläche</dt><dd>gehört zur Firmware ${esc(sys.firmware)}</dd><dt>API</dt><dd><code>/api/v1</code> · <a href="/api/v1/openapi.json">OpenAPI</a></dd>
        <dt>ESP-IDF</dt><dd>${esc(sys.idf)}</dd><dt>Arduino-Core</dt><dd>${esc(sys.arduino || '–')}</dd><dt>Boardprofil</dt><dd class="mono">${esc(sys.board_profile)}</dd></dl></div>
      <div class="panel"><h2>Projekt</h2><dl class="kv"><dt>Herausgeber</dt><dd>${esc(ABOUT.publisher)}</dd>
        <dt>Copyright</dt><dd>© ${esc(ABOUT.year)} ${esc(ABOUT.publisher)}</dd><dt>Lizenz</dt><dd>${lic}</dd>
        <dt>Quellcode</dt><dd>${ext(ABOUT.repo)}</dd><dt>Fehler melden</dt><dd>${ext(ABOUT.repo + '/issues', 'GitHub Issues')}</dd>
        <dt>Versionen</dt><dd>${ext(ABOUT.repo + '/releases', 'Releases')}</dd></dl>
        <p class="small muted">Name und Logo „wMBusScope“ gehören dem Herausgeber und sind nicht Teil der Softwarelizenz.</p></div>
      <div class="panel"><h2>Dieses Gerät</h2><dl class="kv"><dt>Board</dt><dd>${esc(sys.board_name)}</dd>
        <dt>Prozessor</dt><dd>${esc(sys.mcu.model)} rev ${esc(sys.mcu.revision)}, ${esc(sys.mcu.cores)} × ${esc(sys.mcu.cpu_mhz)} MHz</dd>
        <dt>Speicher</dt><dd>${fmtBytes(sys.memory.flash_size)} Flash${sys.memory.psram_size ? ', ' + fmtBytes(sys.memory.psram_size) + ' PSRAM' : ', kein PSRAM'}</dd>
        <dt>Funkchip</dt><dd>${radio ? esc(radio.ident || radio.expected_family) + (radio.frontend ? ' · Verstärker ' + esc(radio.frontend) : '') : '–'}</dd>
        <dt>MAC (WLAN)</dt><dd class="mono">${esc(sys.mcu.mac_sta || '–')}</dd><dt>Laufzeit</dt><dd>${fmtMs(sys.uptime_ms)}</dd></dl>
        <p class="small muted">Weitere Werte unter <a href="#/system">System</a>.</p></div>
    </div>
    <div class="grid">
      <div class="panel"><h2>Datenschutz</h2><ul class="small">
        <li>Alle Daten bleiben auf dem Gerät und im eigenen Netz. Keine Cloud, keine Telemetrie, kein Konto.</li>
        <li>Verbindungen nach außen nur zu selbst eingerichteten Diensten: Zeitserver (NTP), E-Mail-Server, MQTT-Broker.</li>
        <li>Fremde Geräte erscheinen nur im Arbeitsspeicher und werden weder gespeichert noch weitergegeben.</li>
        <li>Schlüssel und Passwörter erscheinen in keinem Log, Export oder MQTT-Topic.</li></ul></div>
      <div class="panel"><h2>Hinweise</h2><ul class="small">
        <li>wMBusScope sendet nie auf 868 MHz und verändert keine Zähler.</li>
        <li>Kein geeichtes Messgerät: Werte dienen der Information, nicht der Abrechnung. Maßgeblich ist die Anzeige des Zählers.</li>
        <li>Die Software wird ohne Gewähr bereitgestellt.</li>
        <li>Herstellernamen wie QUNDIS oder Techem dienen nur der Gerätezuordnung; es besteht keine Verbindung zu diesen Herstellern oder zur OMS-Group.</li></ul></div>
    </div>
    <div class="panel"><h2>Verwendete Komponenten</h2>
      <div class="tablewrap"><table><thead><tr><th>Komponente</th><th>Version</th><th>Lizenz</th><th class="hide-sm">Quelle</th></tr></thead><tbody>
        ${THIRD_PARTY.map(([n, v, l, u]) => `<tr><td>${esc(n)}</td><td class="mono small">${esc(v)}</td><td class="small">${esc(l)}</td><td class="hide-sm small">${ext(u)}</td></tr>`).join('')}</tbody></table></div>
      <p class="small muted">Funktreiber, wM-Bus-Protokoll, Decoder, Verschlüsselung und Weboberfläche sind Eigenentwicklungen. Aus wmbusmeters (GPL-3.0) wurden nur Fakten wie Gerätekennungen, Feldpositionen und die Namen von Statusflags übernommen, kein Code. Ebenso stammen aus SzczepanLeon/esphome-components, Kustonium/esphome-wmbus-bridge-rawonly und RadioLib nur Funkparameter und Erkenntnisse zum Empfang. Grundlagen: EN 13757-2/-3/-4/-7, OMS-Spezifikation, Datenblätter von Semtech, LILYGO und Heltec.</p></div>`;
}

/* ---------- Display ---------- */
const DISP_STATE = { on: ['an', 'ok'], off: ['aus (Energiespar-/Nachtmodus)', ''], disabled: ['deaktiviert', ''], not_found: ['nicht gefunden', 'err'], no_hardware: ['keine Hardware eingestellt', 'warn'], starting: ['startet', 'warn'] };
const DISP_PAGES = [['overview', 'Übersicht (Funk, eigene Telegramme, Netzwerk)'], ['meters', 'Zählerstände – je eigenem Zähler eine Seite'], ['radio', 'Funkstatistik'], ['network', 'Netzwerk und MQTT'], ['system', 'System (Laufzeit, Speicher, Uhrzeit)'],
  ['consumption', 'Verbrauch je Zähler: heute, gestern, Woche, Monat'], ['chart', 'Verbrauch je Zähler: Balkendiagramm der letzten 7 Tage']];
const LED_PATTERN = { idle: 'Ruhe', locate: 'Gerät finden (blinkt schnell)', safe_mode: 'abgesicherter Modus (3× Blitz)', radio_error: 'Funkfehler (blinkt schnell)',
  setup: 'Einrichtung (blinkt langsam)', wlan_lost: 'kein WLAN (2× Blitz)', stopped: 'Empfang gestoppt (langer Puls)', night: 'Nachtpause', off: 'aus' };
function gpioOptions(list, cur, needOut, allowNone) {
  const usable = list.filter((g) => (needOut ? g.output : g.input));
  let html = allowNone ? `<option value="-1"${cur < 0 ? ' selected' : ''}>keiner</option>` : '';
  if (cur >= 0 && !usable.some((g) => g.gpio === cur)) html += `<option value="${cur}" selected>GPIO ${cur} (nicht zulässig)</option>`;
  html += usable.map((g) => `<option value="${g.gpio}"${g.gpio === cur ? ' selected' : ''}>GPIO ${g.gpio}${g.warning ? ' ⚠' : ''}</option>`).join('');
  return html;
}
async function renderDisplay() {
  const d = await api('GET', '/display');
  const c = d.config, hw = d.hardware;
  const sel = (id, opts, cur) => `<select id="${id}">${opts.map(([v, t]) => `<option value="${v}"${String(v) === String(cur) ? ' selected' : ''}>${esc(t)}</option>`).join('')}</select>`;
  const chk = (id, on, label) => `<label class="check"><input type="checkbox" id="${id}"${on ? ' checked' : ''}> ${esc(label)}</label>`;
  $('#view').innerHTML = `
    <div class="cols">
      <div class="panel"><div class="panel-head"><h2>Status</h2><span id="dp-pill"></span></div><div id="dp-state"></div>
        <div class="row" style="margin-top:12px"><button id="dp-prev">◀ Zurück</button><button id="dp-next">Weiter ▶</button><button id="dp-wake">Einschalten</button><button id="dp-off">Ausschalten</button><button id="dp-test">Testbild</button></div></div>
      <div class="panel"><h2>Bedienung am Gerät</h2><p class="small">Mit einer Taste an einem freien GPIO:</p>
        <dl class="kv small"><dt>kurz drücken</dt><dd>Display einschalten, bei eingeschaltetem Display nächste Seite</dd><dt>lang (1,5 s)</dt><dd>Display aus- bzw. wieder einschalten</dd></dl>
        <p class="small muted">Manuelles Blättern hält den automatischen Wechsel für 30 s an.</p></div>
    </div>
    <form id="dp-form" novalidate>
      <div class="grid">
        <div class="panel"><h2>Inhalte</h2>
          ${chk('dp-en', c.enabled, 'Display verwenden')}
          <fieldset class="group"><legend>Angezeigte Seiten</legend>${DISP_PAGES.map(([k, t]) => chk('dp-pg-' + k, c.pages.includes(k), t)).join('')}</fieldset>
          <div class="opt">${chk('dp-rot', c.auto_rotate, 'Seiten automatisch wechseln, alle')}<span class="fields"><input id="dp-sec" class="dep tiny" type="number" min="2" max="120" value="${c.page_seconds}" aria-label="Sekunden je Seite"><span class="lbl-inline">Sekunden</span></span></div>
          <p class="hint">Die Zählerseite zeigt Stand, Alter und Signal. Die Verbrauchsseiten rechnen aus den gespeicherten Tageswerten (Aufzeichnung auf SD-Karte oder Flash nötig); Woche ab Montag, Monat ab dem 1.</p></div>
        <div class="panel"><h2>Einschaltdauer</h2>
          <label for="dp-pow">Modus</label>${sel('dp-pow', [['always_on', 'Immer an'], ['timeout', 'Aus nach Zeit (Taste oder Telegramm weckt)'], ['on_demand', 'Nur auf Anforderung (Taste oder Weboberfläche)']], c.power)}
          <div class="opt"><span class="lbl-inline">Nach dem Wecken an für</span><span class="fields"><input id="dp-to" class="tiny" type="number" min="5" max="3600" value="${c.timeout_s}" aria-label="Anzeigedauer in Sekunden"><span class="lbl-inline">Sekunden</span></span></div>
          ${chk('dp-wot', c.wake_on_telegram, 'Bei neuem Telegramm eines eigenen Zählers einschalten und diesen Zähler zeigen')}
          <fieldset class="group"><legend>Nachtmodus</legend>
          <div class="opt">${chk('dp-night', c.night, 'Nachts von')}<span class="fields"><input id="dp-nf" type="time" value="${c.night_from}" aria-label="Nacht von"><span class="lbl-inline">bis</span><input id="dp-nt" type="time" value="${c.night_to}" aria-label="Nacht bis"></span>
            ${sel('dp-na', [['dim', 'stark dimmen'], ['off', 'ausschalten (Taste weckt)']], c.night_action)}</div></fieldset>
          <p class="small muted">Braucht die Uhrzeit per NTP; die Zeitzone kommt aus den Netzwerkeinstellungen. Ohne Uhrzeit bleibt das Display wie tagsüber.</p></div>
        <div class="panel"><h2>Taste</h2>
          <label for="dp-btn">GPIO der Taste</label><select id="dp-btn">${gpioOptions(d.gpio, c.button_gpio, false, true)}</select><div class="field-error" id="dp-btn-w"></div>
          ${chk('dp-bal', c.button_active_low, 'Gedrückt = LOW (Taste gegen GND)')}
          <label for="dp-bpull">Interner Widerstand</label>${sel('dp-bpull', [['up', 'Pull-up'], ['down', 'Pull-down'], ['none', 'keiner (extern beschaltet)']], c.button_pull)}
          <p class="small muted">Der Pin wird nur gelesen, nie als Ausgang geschaltet. Viele Boards haben eine BOOT-Taste an GPIO 0.</p></div>
        <div class="panel"><h2>Darstellung</h2>
          <label for="dp-con">Helligkeit (Kontrast) <span id="dp-con-v" class="muted">${c.contrast}</span></label><input id="dp-con" type="range" min="1" max="255" value="${c.contrast}">
          ${chk('dp-flip', c.rotate_180, 'Um 180° drehen')}
          ${chk('dp-inv', c.invert, 'Invertiert (hell auf dunkel tauschen)')}
          ${chk('dp-shift', c.pixel_shift, 'Einbrennschutz: Inhalt minütlich um 1 Pixel verschieben')}</div>
      </div>
      <div class="panel"><h2>Hardware</h2>
        <label for="dp-src">Display</label>${sel('dp-src', [['board', hw.board_has_display ? `Display des Boards (SDA ${hw.board_sda}, SCL ${hw.board_scl})` : 'Board hat laut Profil kein Display'], ['custom', 'Eigene Hardware']], c.hardware)}
        <div id="dp-custom" class="formgrid">
          <div><label for="dp-drv">Controller</label>${sel('dp-drv', [['ssd1306', 'SSD1306'], ['sh1106', 'SH1106 (1,3″-Module)']], c.driver)}</div>
          <div><label for="dp-geo">Größe</label>${sel('dp-geo', [['128x64', '128 × 64'], ['128x32', '128 × 32']], c.geometry)}</div>
          <div><label for="dp-sda">SDA</label><select id="dp-sda">${gpioOptions(d.gpio, c.sda, true, true)}</select></div>
          <div><label for="dp-scl">SCL</label><select id="dp-scl">${gpioOptions(d.gpio, c.scl, true, true)}</select></div>
          <div><label for="dp-rst">RST (optional)</label><select id="dp-rst">${gpioOptions(d.gpio, c.rst, true, true)}</select></div>
          <div><label for="dp-addr">I²C-Adresse</label>${sel('dp-addr', [['auto', 'automatisch (0x3C/0x3D)'], ['0x3C', '0x3C'], ['0x3D', '0x3D']], c.i2c_addr)}</div>
          <div><label for="dp-hz">I²C-Takt</label>${sel('dp-hz', [['400000', '400 kHz'], ['100000', '100 kHz (lange Leitungen)']], c.i2c_hz)}</div>
        </div>
        <div class="field-error" id="dp-pinw"></div>
        <div class="row" style="margin-top:8px"><button type="button" id="dp-scan">I²C-Bus durchsuchen</button><span id="dp-scanres" class="small"></span></div>
        <p class="small muted">Zur Auswahl stehen nur freie Pins: gesperrt sind Funkchip, SD-Karte, Akkumessung, HF-Verstärker, Flash/PSRAM, USB und die serielle Diagnose (je nach Chip). SDA/SCL brauchen Pull-up-Widerstände (auf fertigen Modulen meist vorhanden). Änderungen gelten sofort, ohne Neustart.</p>
      </div>
      <div class="actions" style="margin-bottom:16px"><button class="primary">Display-Einstellungen speichern</button><span id="dp-err" class="field-error"></span></div>
    </form>
    <form class="panel" id="led-form" novalidate><div class="panel-head"><h2>Status-LED</h2><span id="led-pill"></span></div><div id="led-body" class="muted small">lädt…</div></form>`;
  const gp = (n) => d.gpio.find((g) => g.gpio === n);
  const custom = () => $('#dp-src').value === 'custom';
  const syncUi = () => {
    $('#dp-custom').style.display = custom() ? '' : 'none';
    $('#dp-to').disabled = $('#dp-pow').value === 'always_on';
    $('#dp-wot').disabled = $('#dp-pow').value !== 'timeout';
    ['dp-nf', 'dp-nt', 'dp-na'].forEach((id) => { $('#' + id).disabled = !$('#dp-night').checked; });
    const b = gp(+$('#dp-btn').value);
    $('#dp-btn-w').textContent = b && b.warning ? b.warning : '';
    const noPull = b && b.pull === false;
    $('#dp-bpull').disabled = !!noPull;
    if (noPull) $('#dp-bpull').value = 'none';
    $('#dp-sec').disabled = !$('#dp-rot').checked;
    const w = custom() ? ['dp-sda', 'dp-scl', 'dp-rst'].map((id) => gp(+$('#' + id).value)).filter((g) => g && g.warning).map((g) => `GPIO ${g.gpio}: ${g.warning}`) : [];
    $('#dp-pinw').textContent = w.join(' · ');
  };
  ['dp-pow', 'dp-night', 'dp-rot', 'dp-btn', 'dp-sda', 'dp-scl', 'dp-rst'].forEach((id) => { $('#' + id).onchange = syncUi; });
  $('#dp-src').onchange = () => {  // start custom hardware from the board's I2C pins
    if (custom() && +$('#dp-sda').value < 0 && hw.board_sda >= 0) { $('#dp-sda').value = hw.board_sda; $('#dp-scl').value = hw.board_scl; }
    syncUi();
  };
  $('#dp-con').oninput = () => { $('#dp-con-v').textContent = $('#dp-con').value; };
  syncUi();
  const act = (a) => api('POST', '/display/action', { action: a }).then(() => setTimeout(refreshDisplayState, 300)).catch((e) => toast('Fehler: ' + e.message));
  $('#dp-prev').onclick = () => act('prev');
  $('#dp-next').onclick = () => act('next');
  $('#dp-wake').onclick = () => act('wake');
  $('#dp-off').onclick = () => act('off');
  $('#dp-test').onclick = () => act('test');
  $('#dp-scan').onclick = async () => {
    const body = custom() ? { sda: +$('#dp-sda').value, scl: +$('#dp-scl').value } : {};
    const out = $('#dp-scanres');
    out.textContent = 'suche …';
    try {
      const j = await api('POST', '/display/scan', body);
      for (let i = 0; i < 20; i++) {
        await new Promise((r) => setTimeout(r, 500));
        const x = await api('GET', '/jobs/' + j.job_id);
        if (x.state === 'done') {
          const a = x.result.addresses;
          out.innerHTML = a.length ? `Gefunden an SDA ${x.result.sda}/SCL ${x.result.scl}: ${a.map((v) => pill(v, v === '0x3C' || v === '0x3D' ? 'ok' : '')).join(' ')}` : `Kein Gerät an SDA ${x.result.sda}/SCL ${x.result.scl} gefunden.`;
          return;
        }
      }
      out.textContent = 'Keine Antwort.';
    } catch (e) { out.textContent = 'Fehler: ' + e.message; }
  };
  $('#dp-form').onsubmit = async (e) => {
    e.preventDefault();
    const pages = DISP_PAGES.map(([k]) => k).filter((k) => $('#dp-pg-' + k).checked);
    if (!pages.length) { $('#dp-err').textContent = 'Mindestens eine Seite auswählen.'; return; }
    const body = {
      enabled: $('#dp-en').checked, pages, page_seconds: +$('#dp-sec').value, auto_rotate: $('#dp-rot').checked,
      power: $('#dp-pow').value, timeout_s: +$('#dp-to').value, wake_on_telegram: $('#dp-wot').checked,
      night: $('#dp-night').checked, night_from: $('#dp-nf').value, night_to: $('#dp-nt').value, night_action: $('#dp-na').value,
      button_gpio: +$('#dp-btn').value, button_active_low: $('#dp-bal').checked, button_pull: $('#dp-bpull').value,
      contrast: +$('#dp-con').value, rotate_180: $('#dp-flip').checked, invert: $('#dp-inv').checked, pixel_shift: $('#dp-shift').checked,
      hardware: $('#dp-src').value,
    };
    if (custom()) Object.assign(body, { driver: $('#dp-drv').value, geometry: $('#dp-geo').value, sda: +$('#dp-sda').value, scl: +$('#dp-scl').value, rst: +$('#dp-rst').value, i2c_addr: $('#dp-addr').value, i2c_hz: +$('#dp-hz').value });
    $('#dp-err').textContent = '';
    try { await api('PUT', '/display', body); toast('Gespeichert und angewendet.'); setTimeout(refreshDisplayState, 800); } catch (err) { $('#dp-err').textContent = err.message; }
  };
  every(2000, refreshDisplayState);
  renderLed(d.gpio);
}
async function renderLed(gpioList) {
  let l;
  try { l = await api('GET', '/led'); } catch (e) { $('#led-body').textContent = 'Nicht verfügbar: ' + e.message; return; }
  const c = l.config, bl = l.hardware.board_led_gpio;
  const chk = (id, on, label) => `<label class="check"><input type="checkbox" id="${id}"${on ? ' checked' : ''}> ${esc(label)}</label>`;
  const cur = c.gpio === 'board' ? 'board' : String(c.gpio);
  const outs = gpioList.filter((g) => g.output && g.gpio !== bl);
  $('#led-body').classList.remove('muted', 'small');
  $('#led-body').innerHTML = `
    <p class="hint">Zeigt ohne Display und Weboberfläche, was das Gerät tut: kurzer Blitz bei jedem Telegramm eines eigenen Zählers, Warnmuster bei Problemen.</p>
    <div class="cols">
      <div>
        ${chk('led-en', c.enabled, 'LED verwenden')}
        <label for="led-pin">LED-Anschluss</label><select id="led-pin">
          <option value="board"${cur === 'board' ? ' selected' : ''}>${bl >= 0 ? `LED des Boards (GPIO ${bl})` : 'LED des Boards – laut Profil keine vorhanden'}</option>
          <option value="-1"${cur === '-1' ? ' selected' : ''}>keine LED</option>
          ${cur !== 'board' && +cur >= 0 && !outs.some((g) => String(g.gpio) === cur) ? `<option value="${esc(cur)}" selected>GPIO ${esc(cur)} (nicht zulässig)</option>` : ''}
          ${outs.map((g) => `<option value="${g.gpio}"${String(g.gpio) === cur ? ' selected' : ''}>eigene LED an GPIO ${g.gpio}${g.warning ? ' ⚠' : ''}</option>`).join('')}</select>
        <div class="field-error" id="led-pinw"></div>
        <label class="check sub" id="led-al-row"><input type="checkbox" id="led-al"${c.active_low ? ' checked' : ''}> LED leuchtet bei LOW (gegen 3,3 V geschaltet)</label>
        <label for="led-br" style="margin-top:12px">Helligkeit <span id="led-br-v" class="muted">${c.brightness} %</span></label><input id="led-br" type="range" min="1" max="100" value="${c.brightness}">
      </div>
      <div>
        <fieldset class="group"><legend>Signale</legend>
          ${chk('led-own', c.own_telegram, 'Blitz bei jedem Telegramm eines eigenen Zählers')}
          ${chk('led-act', c.activity, 'Schwaches Flackern bei jedem gültigen Funktelegramm (auch fremde Geräte)')}
          ${chk('led-warn', c.warnings, 'Warnmuster: Funkfehler, kein WLAN, Empfang gestoppt, Einrichtung')}
          ${chk('led-hb', c.heartbeat, 'Lebenszeichen: kurzes Glimmen alle 5 s')}</fieldset>
        <fieldset class="group"><legend>Nachtpause</legend>
          <div class="opt">${chk('led-night', c.night_off, 'Aus von')}<span class="fields"><input id="led-nf" class="dep" type="time" value="${esc(c.night_from)}" aria-label="Nachtpause von"><span class="lbl-inline">bis</span><input id="led-nt" class="dep" type="time" value="${esc(c.night_to)}" aria-label="Nachtpause bis"></span></div>
          <p class="hint">Braucht die Uhrzeit per NTP. „Gerät finden“ blinkt auch nachts.</p></fieldset>
      </div>
    </div>
    <div class="actions"><button class="primary">LED-Einstellungen speichern</button><button type="button" id="led-find">Gerät finden (15 s blinken)</button><span id="led-err" class="field-error"></span></div>
    <details style="margin-top:10px"><summary class="small">Bedeutung der Blinkmuster</summary><dl class="kv small">
      <dt>kurzer Blitz</dt><dd>Telegramm eines eigenen Zählers empfangen</dd><dt>schwaches Flackern</dt><dd>gültiges Funktelegramm (optional)</dd>
      <dt>langer Puls alle 4 s</dt><dd>Empfang gestoppt</dd><dt>Doppelblitz alle 3 s</dt><dd>Heim-WLAN seit über 30 s weg</dd>
      <dt>langsam 1 s an / 1 s aus</dt><dd>Einrichtung: Geräte-WLAN (Access Point) wartet</dd><dt>schnell (2× pro s)</dt><dd>Funkchip-Fehler</dd>
      <dt>Dreifachblitz alle 2 s</dt><dd>abgesicherter Modus nach wiederholten Abstürzen</dd><dt>sehr schnell, 15 s</dt><dd>„Gerät finden“</dd></dl></details>`;
  const gp = (n) => gpioList.find((g) => g.gpio === n);
  const sync = () => {
    const v = $('#led-pin').value, custom = v !== 'board' && v !== '-1';
    $('#led-al-row').hidden = !custom;
    const g = custom ? gp(+v) : null;
    $('#led-pinw').textContent = g && g.warning ? g.warning : (v === 'board' && bl < 0 ? 'Dieses Board hat laut Profil keine LED – bitte eigene LED wählen.' : '');
    ['led-nf', 'led-nt'].forEach((id) => { $('#' + id).disabled = !$('#led-night').checked; });
  };
  $('#led-pin').onchange = sync;
  $('#led-night').onchange = sync;
  $('#led-br').oninput = () => { $('#led-br-v').textContent = $('#led-br').value + ' %'; };
  sync();
  const drawState = (x) => {
    if (!$('#led-pill')) return;
    const st = x.state;
    $('#led-pill').innerHTML = st === 'disabled' ? pill('aus', '') : st === 'no_hardware' ? pill('keine LED', 'warn') : st === 'night' ? pill('Nachtpause', '')
      : pill(LED_PATTERN[x.pattern] && x.pattern !== 'idle' ? LED_PATTERN[x.pattern] : `aktiv · GPIO ${x.gpio_active}`, x.pattern === 'idle' ? 'ok' : 'warn');
    $('#led-find').textContent = x.locate_remaining_s ? `Blinkt noch ${x.locate_remaining_s} s – stoppen` : 'Gerät finden (15 s blinken)';
    $('#led-find').dataset.on = x.locate_remaining_s ? '1' : '';
  };
  drawState(l);
  every(2000, async () => { if ($('#led-pill')) drawState(await api('GET', '/led')); });
  $('#led-find').onclick = async () => {
    try { drawState(await api('POST', '/led/action', { action: $('#led-find').dataset.on ? 'stop' : 'locate' }).then(() => api('GET', '/led'))); } catch (e) { toast('Fehler: ' + e.message); }
  };
  $('#led-form').onsubmit = async (e) => {
    e.preventDefault();
    const v = $('#led-pin').value;
    const body = { enabled: $('#led-en').checked, gpio: v === 'board' ? 'board' : +v, active_low: $('#led-al').checked, brightness: +$('#led-br').value,
      own_telegram: $('#led-own').checked, activity: $('#led-act').checked, warnings: $('#led-warn').checked, heartbeat: $('#led-hb').checked,
      night_off: $('#led-night').checked, night_from: $('#led-nf').value, night_to: $('#led-nt').value };
    $('#led-err').textContent = '';
    try { await api('PUT', '/led', body); toast('LED-Einstellungen gespeichert.'); } catch (err) { $('#led-err').textContent = err.message; }
  };
}
async function refreshDisplayState() {
  const d = await api('GET', '/display?gpio=0');  // state only, without the 4.6 KB GPIO list
  if (S.route !== 'display' || !$('#dp-state')) return;
  const [t, c] = DISP_STATE[d.state] || [d.state, ''];
  $('#dp-pill').innerHTML = pill(t, c);
  const hw = d.hardware;
  const pn = d.page.name, colon = pn.indexOf(':');
  const pageName = colon > 0 ? ({ meter: 'Zählerstand', consumption: 'Verbrauch', chart: '7-Tage-Diagramm' }[pn.slice(0, colon)] || pn.slice(0, colon)) + ' ' + pn.slice(colon + 1)
    : ({ overview: 'Übersicht', radio: 'Funk', network: 'Netzwerk', system: 'System',
      setup_logo: 'Ersteinrichtung: Logo', setup: 'Ersteinrichtung: WLAN-Name und Passwort', setup_qr: 'Ersteinrichtung: QR-Code' }[pn] || pn);
  $('#dp-state').innerHTML = `<dl class="kv">
    <dt>Hardware</dt><dd>${hw.present ? `${esc(hw.driver.toUpperCase())} ${esc(hw.geometry)} an ${esc(hw.i2c_addr)}` : 'kein Display erkannt'} <span class="small muted">SDA ${esc(hw.sda)} · SCL ${esc(hw.scl)}${hw.rst >= 0 ? ' · RST ' + esc(hw.rst) : ''}</span></dd>
    <dt>Seite</dt><dd>${d.page.count ? `${d.page.index + 1} von ${d.page.count} – ${esc(pageName)}` : '–'}</dd>
    ${d.config.power !== 'always_on' ? `<dt>Noch an</dt><dd>${d.awake_remaining_s ? d.awake_remaining_s + ' s' : '–'}</dd>` : ''}
    ${d.config.night ? `<dt>Nachtmodus</dt><dd>${d.night_active ? pill('aktiv', 'warn') : 'nicht aktiv'}</dd>` : ''}
    ${d.config.button_gpio >= 0 ? `<dt>Taste</dt><dd>${d.button.pressed ? pill('gedrückt', 'ok') : 'nicht gedrückt'} <span class="small muted">${fmtNum(d.button.presses)}× seit Start</span></dd>` : ''}</dl>`;
}

/* ---------- menu ---------- */
const mobile = () => matchMedia('(max-width: 760px)').matches;
function openMenu() { $('#nav').classList.add('open'); $('#backdrop').hidden = false; $('#menu-btn').setAttribute('aria-expanded', 'true'); }
function closeMenu() { $('#nav').classList.remove('open'); $('#backdrop').hidden = true; $('#menu-btn').setAttribute('aria-expanded', 'false'); }
function toggleMenu() {
  if (mobile()) {
    if ($('#nav').classList.contains('open')) closeMenu(); else openMenu();
  } else {
    const c = document.documentElement.classList.toggle('nav-collapsed');
    $('#menu-btn').setAttribute('aria-expanded', String(!c));
    try { localStorage.setItem('ms_nav', c ? 'collapsed' : 'open'); } catch (e) { /* ignore */ }
  }
}

/* ---------- start ---------- */
// Start-up info from the first /status (0.9.2: replaces separate /system and
// /network requests at page load): board name, pills, pending network change.
function applyStartStatus(st) {
  if (S.startInfo || !st) return;
  S.startInfo = true;
  if (st.board_name) { const nb = $('#nav-board'); nb.textContent = st.board_name; nb.title = st.board_name; }
  updateRadioPill(st.scan);
  updateMqttPill(st.mqtt && st.mqtt.state);
  if (st.network && st.network.transaction_state === 'awaiting_confirmation' && S.route !== 'network') {
    toast('Eine Netzwerkänderung wartet auf Bestätigung.', 6000);
    location.hash = '#/network';
  }
}
function start() {
  route();
  connectWs();
  // The dashboard loads /status itself and calls applyStartStatus().
  if (S.route !== 'dashboard') api('GET', '/status').then(applyStartStatus).catch(() => {});
}
$('#live-pill').onclick = () => { if (!S.ws) resumeWs(); };
$('#live-pill').onkeydown = (e) => { if ((e.key === 'Enter' || e.key === ' ') && !S.ws) { e.preventDefault(); resumeWs(); } };
window.addEventListener('hashchange', route);
$('#menu-btn').onclick = toggleMenu;
$('#nav-close').onclick = closeMenu;
$('#backdrop').onclick = closeMenu;
$('#tab-more').onclick = openMenu;
document.addEventListener('keydown', (e) => { if (e.key === 'Escape') closeMenu(); });
document.querySelectorAll('nav a').forEach((a) => a.addEventListener('click', () => { if (mobile()) closeMenu(); }));
const isDark = () => (document.documentElement.dataset.theme || (matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light')) === 'dark';
function themeUi() {
  const d = isDark();
  $('#theme-icon').setAttribute('href', d ? '#i-sun' : '#i-moon');
  $('#theme-btn').title = d ? 'Helles Design' : 'Dunkles Design';
  $('meta[name="theme-color"]').content = d ? '#0b0b0f' : '#ffffff';
}
$('#theme-btn').onclick = () => {
  document.documentElement.dataset.theme = isDark() ? 'light' : 'dark';
  try { localStorage.setItem('ms_theme', document.documentElement.dataset.theme); } catch (e) { /* ignore */ }
  themeUi();
};
matchMedia('(prefers-color-scheme: dark)').addEventListener('change', themeUi);
themeUi();
loadToken();
fetch(API + '/access').then((r) => r.json()).then((a) => { S.access = a.mode || 'token'; S.tokenAuth = a.token_auth !== false; }).catch(() => { S.access = 'token'; })
  .finally(() => { if (S.access === 'open' || S.token) start(); else renderLogin(); });
