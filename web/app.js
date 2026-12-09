'use strict';

const $ = id => document.getElementById(id);
const keys = [...document.querySelectorAll('[data-command]')];
const bands = ['160 m', '80 m', '60 m', '40 m', '30 m', '20 m', '17 m', '15 m', '12 m', '10 m', '6 m', '4 m'];
const models = { '13K': { name: '1.3K-FA', watts: 1300 }, '15K': { name: '1.5K-FA', watts: 1500 }, '20K': { name: '2K-FA', watts: 2000 } };
const warnings = { M: 'AMPLIFIER ALARM', A: 'NO ANTENNA SELECTED', S: 'ANTENNA SWR', B: 'INVALID BAND', P: 'POWER LIMIT', O: 'OVERHEATING', Y: 'ATU UNAVAILABLE', W: 'TUNING / NO POWER', K: 'ATU BYPASSED', R: 'REMOTE POWER HELD', T: 'COMBINER OVERHEATING', C: 'COMBINER FAULT' };
const alarms = { S: 'SWR LIMIT', A: 'AMPLIFIER PROTECTION', D: 'INPUT OVERDRIVE', H: 'EXCESS TEMPERATURE', C: 'COMBINER FAULT' };
const menuKeys = ['cat', 'set', 'left', 'right', 'l-down', 'l-up', 'c-down', 'c-up'];
const unavailableKeys = ['cat', 'l-down', 'l-up', 'c-down', 'c-up'];
let displayView = 0;
let panelNotice = '';
let accessToken = '';
let csrfToken = '';
let snapshot = null;
let busy = false;
let authenticated = false;
let lastReceived = 0;
let messageUntil = 0;
let errorMessage = '';
let lastScreen = '';
let screenWasVisible = false;

function message(text, error = false, hold = false) {
  errorMessage = error ? text : '';
  $('connection').title = text;
  if (hold) messageUntil = performance.now() + 5000;
}
function headers(extra = {}) {
  return accessToken ? { ...extra, Authorization: `Bearer ${accessToken}` } : extra;
}
async function api(path, options = {}) {
  const response = await fetch(path, { ...options, headers: headers(options.headers), cache: 'no-store', signal: AbortSignal.timeout(4500) });
  const data = await response.json();
  if (response.status === 401) {
    authenticated = false;
    csrfToken = '';
    $('login').hidden = false;
    throw new Error(data.error || 'Server access token required');
  }
  if (response.status === 403 && path === '/api/command') csrfToken = '';
  if (!response.ok) throw new Error(data.error || data.message || `HTTP ${response.status}`);
  return data;
}
function text(id, value) { $(id).textContent = value; }
function renderScreen(screenText, attributes) {
  const signature = JSON.stringify([screenText, attributes]);
  if (signature === lastScreen) return;
  lastScreen = signature;
  const masks = typeof attributes === 'string' && /^[0-9a-f]{80}$/i.test(attributes)
    ? attributes.match(/../g).map(value => parseInt(value, 16)) : [];
  const fragment = document.createDocumentFragment();
  screenText.split('\n').forEach((line, row) => {
    Array.from(line).forEach((character, column) => {
      const cell = document.createElement('span');
      cell.textContent = character;
      if ((masks[column] || 0) & (1 << row)) cell.className = 'lcd-selected';
      fragment.append(cell);
    });
  });
  $('screen-text').setAttribute('aria-label', `Experimental LCD text: ${screenText}`);
  $('screen-text').replaceChildren(fragment);
}
function led(id, active, label) {
  $(id).classList.toggle('active', active);
  $(id).setAttribute('aria-label', `${label} ${active ? 'on' : 'off'}`);
}
function controls() {
  const live = authenticated && snapshot?.connected && performance.now() - lastReceived < 2500;
  for (const key of keys) {
    const on = key.dataset.command === 'on';
    key.disabled = unavailableKeys.includes(key.dataset.command) || busy || !authenticated || (on ? !snapshot?.powerOnSupported : !live);
  }
}
function render() {
  const receivedAge = lastReceived ? performance.now() - lastReceived : Infinity;
  const live = Boolean(authenticated && snapshot?.connected && receivedAge < 2500);
  const s = snapshot?.status;
  const demo = Boolean(snapshot?.simulated);
  const model = Object.prototype.hasOwnProperty.call(models, s?.model) ? models[s.model] : null;
  text('header-model', model ? `${model.name} / REMOTE FRONT PANEL` : 'REMOTE FRONT PANEL');
  text('lcd-model', model ? `EXPERT ${model.name}` : 'EXPERT');
  text('panel-model', model ? `Expert ${model.name.replace('-', ' - ')}` : 'Expert');
  text('panel-frequency', s?.model === '20K' ? '1.8 - 50 MHz\u00a0\u00a0 Solid State' : 'Solid State');
  $('faceplate').setAttribute('aria-label', model ? `SPE Expert ${model.name} remote controls` : 'SPE Expert remote controls');
  document.title = model ? `Expert Remote | ${model.name}` : 'Expert Remote';
  text('telemetry-temp-label', model?.name === '2K-FA' ? 'TEMP UPPER / LOWER / COMBINER' : 'TEMPERATURE');
  $('connection').classList.toggle('live', live);
  $('connection').classList.toggle('demo', demo);
  $('connection').lastChild.textContent = `${demo ? 'SIMULATOR / ' : ''}${live ? 'ONLINE' : 'OFFLINE'}`;
  $('lcd').classList.toggle('offline', !live);
  const op = live && s.operating;
  const tx = live && s.transmitting;
  const alarm = live && s.alarm !== 'N';
  const warning = live && s.warning !== 'N';
  const issue = alarm ? (alarms[s.alarm] || `ALARM ${s.alarm}`) : warning ? (warnings[s.warning] || `WARNING ${s.warning}`) : '';
  const tuning = live && snapshot?.tuningActive === true;
  led('led-on', live, 'Power'); led('led-operate', op, 'Operate'); led('led-tx', tx, 'Transmit');
  led('led-alarm', alarm || warning, 'Warning or alarm');
  led('led-tune', tuning, 'Inferred TUNE screen activity'); led('led-set', false, 'Setup');
  $('led-tune').title = 'LCD reports WAIT FOR POWER or TUNING; STORING DATA ends tuning and restores the main display';
  $('led-set').setAttribute('aria-label', 'Setup state not reported by public protocol');
  const mode = !live ? (s ? 'LINK LOST / OFF' : 'NO LIVE STATUS') : alarm ? 'ALARM' : tx ? 'TRANSMITTING' : op ? 'Operate' : 'Standby';
  text('lcd-mode', issue ? `${mode} / ${issue}` : mode);
  const visibleError = errorMessage && performance.now() < messageUntil ? errorMessage : snapshot?.error;
  const hasScreen = typeof snapshot?.lcdText === 'string' && snapshot.lcdText.length > 0;
  if (screenWasVisible && !hasScreen) panelNotice = '';
  screenWasVisible = hasScreen;
  const tunePower = live && snapshot?.tuningMonitoring && hasScreen ? snapshot.lcdText.match(/RTX[^\n]*?([0-9]+\.[0-9]+)\s+W\s+pep/i) : null;
  const tuneSwr = live && snapshot?.tuningMonitoring && hasScreen ? snapshot.lcdText.match(/SWR\s+ANT:\s*([0-9]+\.[0-9]+|--\.--) /i) : null;
  const tuneMeters = Boolean(tunePower && tuneSwr && !visibleError);
  const screen = hasScreen && live && !visibleError && !tuneMeters;
  const context = !screen && Boolean(visibleError || (live && panelNotice));
  const showTune = tuneMeters && !context;
  const meters = live && Boolean(model) && !screen && !context && !showTune && (op || displayView > 0);
  $('logo-view').hidden = screen || meters || context || showTune;
  $('meter-view').hidden = !meters;
  $('tune-view').hidden = !showTune;
  $('context-view').hidden = !context;
  $('screen-view').hidden = !screen;
  $('lcd-mode').hidden = screen || showTune;
  if (showTune) {
    text('tune-watts', `${tunePower[1]} W pep`);
    text('tune-swr', tuneSwr[1]);
    $('tune-power').value = Number(tunePower[1]);
    $('tune-power').setAttribute('aria-valuetext', `${tunePower[1]} watts PEP`);
  }
  if (screen) renderScreen(snapshot.lcdText, snapshot.lcdAttributes);
  const values = {
    'value-input': live ? s.input : '--',
    'value-band': live ? (bands[s.band] ?? '?') : '--',
    'value-antenna': live && s.antenna ? s.antenna : '--',
    'value-cat': '--',
    'value-power': live ? ({ H: 'MAX', M: 'MID', L: 'LOW' }[s.powerLevel] ?? '?') : '--',
    'value-ratio': live && tx && s.swrAntenna > 0 ? s.swrAntenna.toFixed(2) : '--.--',
    'value-temperature': live ? `${s.temperature}\u00b0${snapshot.temperatureUnit}` : '--',
    'telemetry-atu': live ? ({ a: 'ENABLED', b: 'BYPASS', t: 'TUNABLE' }[s.atu] ?? '?') : '--',
    'telemetry-forward': live ? `${s.forwardWatts} W` : '-- W',
    'telemetry-temps': live ? (s.model === '20K' ? `${s.temperature} / ${s.temperatureLower} / ${s.temperatureCombiner}` : `${s.temperature}`) + `\u00b0${snapshot.temperatureUnit}` : '--',
    'telemetry-supply': live ? `${s.volts.toFixed(1)} V / ${s.amps.toFixed(1)} A` : '-- V / -- A',
    'telemetry-age': snapshot?.ageMs >= 0 ? `${((snapshot.ageMs + receivedAge) / 1000).toFixed(1)} s${live ? '' : ' / STALE'}` : '--'
  };
  for (const [id, value] of Object.entries(values)) text(id, value);
  if (meters) {
    const secondary = displayView === 2;
    const a = secondary ? s.swrAtu : s.forwardWatts;
    const b = secondary ? s.volts : s.amps;
    text('meter-label-1', secondary ? 'SWR ATU' : 'OUTPUT'); text('meter-value-1', secondary ? a.toFixed(2) : `${a} W`);
    text('meter-label-2', secondary ? 'SUPPLY' : 'CURRENT'); text('meter-value-2', `${b.toFixed(1)} ${secondary ? 'V' : 'A'}`);
    $('meter-1').max = secondary ? 5 : model.watts; $('meter-1').value = a;
    $('meter-2').max = secondary ? 60 : 100; $('meter-2').value = b;
    $('meter-1').setAttribute('aria-label', secondary ? 'ATU SWR' : 'Output power');
    $('meter-2').setAttribute('aria-label', secondary ? 'Supply voltage' : 'Supply current');
  }
  if (context) {
    const tuneNotice = panelNotice === 'TUNE';
    text('context-title', issue || (visibleError ? 'CONTROL / LINK ERROR' : tuneNotice ? 'TUNE KEY SENT' : 'MENU NOT MIRRORED'));
    text('context-detail', visibleError || (tuneNotice ? 'Tuning state is not reported' : panelNotice ? `${panelNotice} key sent; menu not mirrored` : 'Check amplifier / protection status'));
    text('context-raw', issue ? `WARNING: ${s.warning} / ALARM: ${s.alarm}` : visibleError ? 'Check connection / command outcome' : tuneNotice ? 'Check amplifier display / DISPLAY returns' : 'Use KTerm for full setup screens');
  }
  controls();
}
async function poll() {
  try {
    if (!csrfToken) {
      const session = await api('/api/session');
      csrfToken = session.csrfToken;
      authenticated = true;
      $('login').hidden = true;
    }
    snapshot = await api('/api/status');
    lastReceived = performance.now();
    render();
  } catch (error) {
    authenticated = false;
    csrfToken = '';
    message(error.message, true, true);
    render();
  } finally {
    window.setTimeout(poll, authenticated && snapshot?.tuningMonitoring ? 100 : 500);
  }
}
for (const key of keys) {
  key.addEventListener('click', async () => {
    if (busy || key.disabled || unavailableKeys.includes(key.dataset.command)) return;
    const name = key.dataset.command;
    busy = true; controls();
    try {
      const result = await api('/api/command', { method: 'POST', headers: { 'Content-Type': 'text/plain', 'X-Expert-CSRF': csrfToken }, body: name });
      if (name === 'display') { displayView = (displayView + 1) % 3; panelNotice = ''; }
      else if (menuKeys.includes(name)) panelNotice = name.toUpperCase();
      else panelNotice = '';
      const feedback = name === 'tune'
        ? `${result.message}. WAIT FOR POWER means waiting for a tone; TUNING means work in progress. STORING DATA ends tuning and restores the main display, even while transmitting. This application does not key the transceiver.`
        : menuKeys.includes(name) ? `${result.message}. ${name.toUpperCase()} key sent; setup screens and menu selection are not returned by STATUS. Use KTerm or the amplifier display to supervise menus.` : result.message;
      message(feedback, false, true);
      snapshot = await api('/api/status'); lastReceived = performance.now();
    } catch (error) {
      message(`${error.message}. Commands are never retried automatically.`, true, true);
    } finally { busy = false; render(); }
  });
}
$('login-form').addEventListener('submit', event => {
  event.preventDefault(); accessToken = $('access-token').value; $('access-token').value = ''; csrfToken = '';
  message('Connecting with access token...');
});
controls();
window.setInterval(render, 500);
poll();
