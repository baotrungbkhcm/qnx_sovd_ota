// SOVD OTA Console: polls the SOVD gateway and renders the vehicle, its functions,
// update packages and activity. DOM is built with textContent only (and constant
// SVG paths), so data coming from apps cannot inject markup.
'use strict';

const POLL_MS = 500;
const LOG_POLL_MS = 2000;
const GEARS = ['P', 'R', 'N', 'D'];

const APP_INFO = {
  vcu: { icon: 'car', desc: 'Vehicle control · gear, speed, interlocks' },
  adas: { icon: 'shield', desc: 'Driver assistance · emergency brake loop' },
  bms: { icon: 'battery', desc: 'Battery management · state of charge' },
  hvac: { icon: 'thermo', desc: 'Climate control · cabin comfort' },
};
const appInfo = (id) => APP_INFO[id] || { icon: 'chip', desc: 'Vehicle function' };
const appColor = (id) => (APP_INFO[id] ? `c-${id}` : 'c-other');

const ICONS = {
  car: ['M5 17h14', 'M3 13l2.2-5.6A2 2 0 0 1 7.1 6h9.8a2 2 0 0 1 1.9 1.4L21 13v4H3z', 'M7.5 13.5h.01', 'M16.5 13.5h.01', 'M6 17v2', 'M18 17v2'],
  shield: ['M12 3l8 3v6c0 4.5-3.4 8.3-8 9-4.6-.7-8-4.5-8-9V6z', 'M9 12l2 2 4-4'],
  battery: ['M3 7h15a1 1 0 0 1 1 1v8a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1V8a1 1 0 0 1 1-1z', 'M22 11v2', 'M6 10v4', 'M10 10v4'],
  thermo: ['M14 14.8V5a2 2 0 0 0-4 0v9.8a4 4 0 1 0 4 0z', 'M12 15V9'],
  chip: ['M7 7h10v10H7z', 'M10 3v4', 'M14 3v4', 'M10 17v4', 'M14 17v4', 'M3 10h4', 'M3 14h4', 'M17 10h4', 'M17 14h4'],
  gauge: ['M12 14l4-4', 'M3.3 19a10 10 0 1 1 17.4 0'],
  pulse: ['M22 12h-4l-3 9L9 3l-3 9H2'],
  alert: ['M10.3 3.9L1.8 18a2 2 0 0 0 1.7 3h17a2 2 0 0 0 1.7-3L13.7 3.9a2 2 0 0 0-3.4 0z', 'M12 9v4', 'M12 17h.01'],
  package: ['M21 8l-9-5-9 5v8l9 5 9-5z', 'M3 8l9 5 9-5', 'M12 13v8'],
  server: ['M4 4h16v6H4z', 'M4 14h16v6H4z', 'M8 7h.01', 'M8 17h.01'],
  check: ['M22 11.1V12a10 10 0 1 1-5.9-9.1', 'M22 4L12 14l-3-3'],
  rollback: ['M3 4v6h6', 'M3.5 15a9 9 0 1 0 2.1-9.4L3 10'],
  info: ['M12 2a10 10 0 1 0 0 20 10 10 0 0 0 0-20z', 'M12 16v-4', 'M12 8h.01'],
  settings: ['M4 6h9', 'M17 6h3', 'M4 12h3', 'M11 12h9', 'M4 18h11', 'M19 18h1', 'M15 4v4', 'M9 10v4', 'M17 16v4'],
  sun: ['M12 7a5 5 0 1 0 0 10 5 5 0 0 0 0-10z', 'M12 1v2', 'M12 21v2', 'M4.2 4.2l1.4 1.4', 'M18.4 18.4l1.4 1.4', 'M1 12h2', 'M21 12h2', 'M4.2 19.8l1.4-1.4', 'M18.4 5.6l1.4-1.4'],
  moon: ['M21 12.8A9 9 0 1 1 11.2 3a7 7 0 0 0 9.8 9.8z'],
};

const state = {
  apps: [],
  snaps: new Map(),     // app id -> last snapshot
  faults: new Map(),    // app id -> last fault list
  down: new Set(),      // apps whose last poll failed
  updates: new Map(),   // package id -> { app, status, refs }
  updFilter: '',
  cards: new Map(),     // app id -> { root, refs, stats, tiles }
  editing: new Set(),   // "<app>/<signal>" inputs the user is typing in
  host: null,
  lastPoll: null,
};

const $ = (sel) => document.querySelector(sel);

function el(tag, props = {}, ...children) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(props)) {
    if (v === undefined || v === null || v === false) continue;
    if (k === 'class') e.className = v;
    else if (k === 'text') e.textContent = v;
    else if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else e.setAttribute(k, v === true ? '' : v);
  }
  for (const c of children) if (c !== null && c !== undefined && c !== false) e.append(c);
  return e;
}

function icon(name) {
  const NS = 'http://www.w3.org/2000/svg';
  const svg = document.createElementNS(NS, 'svg');
  svg.setAttribute('viewBox', '0 0 24 24');
  svg.setAttribute('class', 'svg-icon');
  svg.setAttribute('aria-hidden', 'true');
  for (const d of ICONS[name] || []) {
    const p = document.createElementNS(NS, 'path');
    p.setAttribute('d', d);
    svg.append(p);
  }
  return svg;
}

function badge(text, kind = '', dot = false) {
  return el('span', { class: `badge ${kind ? `badge-${kind}` : ''}` }, dot ? el('span', { class: 'dot' }) : null, text);
}

/*
 * Tokens are stored per gateway: a link such as ?gateway=https://other.example
 * must never make the dashboard send a token entered for another gateway.
 */
function tokenKey() {
  try {
    return `sovd.token:${new URL(baseUrl()).origin}`;
  } catch (e) {
    return `sovd.token:${baseUrl()}`;
  }
}

function baseUrl() {
  const v = $('#base-url').value.trim().replace(/\/+$/, '');
  return v || window.location.origin;
}

async function api(method, path, body) {
  const opts = { method, headers: {} };
  if (body !== undefined) {
    opts.headers['Content-Type'] = 'application/json';
    opts.body = JSON.stringify(body);
  }
  const token = $('#token').value.trim();
  if (token && method !== 'GET') opts.headers.Authorization = `Bearer ${token}`;
  const res = await fetch(baseUrl() + path, opts);
  const text = await res.text();
  const json = text ? JSON.parse(text) : null;
  if (!res.ok) {
    const msg = json && json.message ? `${json.error_code}: ${json.message}` : `HTTP ${res.status}`;
    const err = new Error(msg);
    err.status = res.status;
    throw err;
  }
  return json;
}

function toast(msg, ok = false) {
  const box = $('#toasts');
  const t = el('div', { class: ok ? 'toast ok' : 'toast', role: ok ? 'status' : 'alert' },
    icon(ok ? 'check' : 'alert'), el('div', { text: msg }));
  box.prepend(t);
  while (box.children.length > 4) box.lastChild.remove();
  setTimeout(() => {
    t.classList.add('leaving');
    setTimeout(() => t.remove(), 260);
  }, ok ? 3500 : 6000);
}

function fmt(v) {
  if (v === null || v === undefined) return '—';
  if (Number.isInteger(v)) return String(v);
  return Math.abs(v) >= 100 ? v.toFixed(1) : v.toFixed(2);
}

function fmtDuration(ms) {
  const s = Math.floor(ms / 1000);
  if (s < 60) return `${s}s`;
  if (s < 3600) return `${Math.floor(s / 60)}m ${s % 60}s`;
  if (s < 86400) return `${Math.floor(s / 3600)}h ${Math.floor((s % 3600) / 60)}m`;
  return `${Math.floor(s / 86400)}d ${Math.floor((s % 86400) / 3600)}h`;
}

const plural = (n, word) => `${n} ${word}${n === 1 ? '' : 's'}`;

const UNIT_SUFFIXES = { m: 'm', kph: 'km/h', us: 'µs', pct: '%', v: 'V', a: 'A', c: '°C', wh: 'Wh' };
const ACRONYMS = { soc: 'State of Charge', ac: 'AC' };
const BOOLEANS = new Set(['brake_request', 'ac_on', 'parked']);
const UNIT_DISPLAY = { C: '°C', us: 'µs' };

// "obstacle_distance_m" -> { name: "Obstacle Distance", unit: "m" }
function signalLabel(id, unitHint) {
  const words = id.split('_');
  let unit = '';
  if (words.length > 1 && UNIT_SUFFIXES[words[words.length - 1]]) unit = UNIT_SUFFIXES[words.pop()];
  const name = words.map((w) => ACRONYMS[w] || w.charAt(0).toUpperCase() + w.slice(1)).join(' ');
  const u = unitHint || unit;
  return { name, unit: UNIT_DISPLAY[u] || u };
}

function signalText(id, v) {
  if (id === 'gear') return GEARS[v] || '?';
  if (BOOLEANS.has(id)) return v ? 'Yes' : 'No';
  return fmt(v);
}

async function writeSignal(app, id, value) {
  const label = `${app.toUpperCase()} · ${signalLabel(id).name}`;
  try {
    await api('PUT', `/sovd/v1/apps/${app}/data/${id}`, { data: value });
    toast(`${label} set to ${value}`, true);
  } catch (e) {
    toast(`${label}: ${e.message}`);
  }
}

async function clearFaults(app) {
  try {
    await api('DELETE', `/sovd/v1/apps/${app}/faults`);
    toast(`${app.toUpperCase()}: faults cleared`, true);
  } catch (e) {
    toast(`${app.toUpperCase()}: ${e.message}`);
  }
}

/* ------------------------------------------------------------------ */
/* Overview                                                            */
/* ------------------------------------------------------------------ */

const KPIS = [
  ['vehicle', 'Vehicle', 'gauge'],
  ['battery', 'Battery', 'battery'],
  ['health', 'Functions', 'pulse'],
  ['faults', 'Active faults', 'alert'],
  ['updates', 'Updates', 'package'],
  ['platform', 'Platform', 'server'],
];
const kpis = {};

function buildOverview() {
  const box = $('#overview');
  for (const [id, title, ic] of KPIS) {
    const refs = {
      value: el('span'),
      unit: el('span', { class: 'kpi-unit' }),
      sub: el('div', { class: 'kpi-sub', text: '—' }),
      bar: el('span'),
    };
    refs.barBox = el('div', { class: 'kpi-bar', hidden: true }, refs.bar);
    refs.root = el('div', { class: 'kpi' },
      el('div', { class: 'kpi-head' }, icon(ic), title),
      el('div', { class: 'kpi-value' }, refs.value, refs.unit),
      refs.sub, refs.barBox);
    refs.value.textContent = '—';
    kpis[id] = refs;
    box.append(refs.root);
  }
}

function setKpi(id, { value, unit = '', sub = '', tone = '', bar = null, barTone = '' }) {
  const k = kpis[id];
  k.value.textContent = value;
  k.unit.textContent = unit;
  k.sub.textContent = sub;
  k.root.className = `kpi ${tone ? `kpi-${tone}` : ''}`;
  k.barBox.hidden = bar === null;
  if (bar !== null) {
    k.bar.style.width = `${Math.max(0, Math.min(100, bar))}%`;
    k.bar.style.background = barTone ? `var(--${barTone})` : '';
  }
}

function sig(app, id) {
  const s = state.snaps.get(app);
  return s && s.signals[id] ? s.signals[id].value : undefined;
}

function renderOverview() {
  const speed = sig('vcu', 'speed_kph');
  if (speed === undefined) {
    setKpi('vehicle', { value: '—', sub: 'vcu not available' });
  } else {
    const gear = GEARS[sig('vcu', 'gear')] || '?';
    const parked = sig('vcu', 'parked') === 1;
    const target = sig('vcu', 'target_speed_kph');
    setKpi('vehicle', {
      value: fmt(Math.round(speed)),
      unit: 'km/h',
      sub: parked ? `Gear ${gear} · parked — safety updates allowed`
        : `Gear ${gear} · ${speed > 0 ? 'driving' : 'standstill'}${target !== undefined ? `, target ${fmt(target)} km/h` : ''}`,
      tone: parked ? 'ok' : 'info',
    });
  }

  const soc = sig('bms', 'soc_pct');
  if (soc === undefined) {
    setKpi('battery', { value: '—', sub: 'bms not available' });
  } else {
    const tone = soc < 20 ? 'bad' : soc < 40 ? 'warn' : 'ok';
    const v = sig('bms', 'pack_voltage_v');
    const a = sig('bms', 'current_a');
    setKpi('battery', {
      value: soc.toFixed(1),
      unit: '%',
      sub: soc < 20 ? 'Below 20 %: bms updates blocked'
        : `${v !== undefined ? `${fmt(v)} V` : ''}${a !== undefined ? ` · ${fmt(a)} A` : ''}`,
      tone,
      bar: soc,
      barTone: tone,
    });
  }

  const total = state.apps.length;
  const down = state.apps.filter((a) => state.down.has(a));
  const trial = state.apps.filter((a) => !state.down.has(a) && isTrial(state.snaps.get(a)));
  const degraded = state.apps.filter((a) => !state.down.has(a) && activeFaults(a) > 0);
  const healthy = total - down.length - degraded.filter((a) => !trial.includes(a)).length;
  setKpi('health', {
    value: `${healthy} / ${total}`,
    unit: 'healthy',
    sub: down.length ? `Not responding: ${down.join(', ')}`
      : trial.length ? `In trial: ${trial.join(', ')}`
        : degraded.length ? `Faults on: ${degraded.join(', ')}` : 'All functions responding',
    tone: down.length ? 'bad' : trial.length ? 'trial' : degraded.length ? 'warn' : 'ok',
  });

  let active = 0;
  let stored = 0;
  for (const a of state.apps) {
    const f = state.faults.get(a) || [];
    active += f.filter((x) => x.status.aggregatedStatus === 'active').length;
    stored += f.length;
  }
  setKpi('faults', {
    value: String(active),
    sub: `${plural(stored, 'stored record')} in fault memory`,
    tone: active ? 'bad' : 'ok',
  });

  const ups = [...state.updates.values()];
  const running = ups.find((u) => u.status && u.status.status === 'inProgress');
  const done = ups.filter((u) => u.status && u.status.phase === 'execute' && u.status.status === 'completed').length;
  const failed = ups.filter((u) => u.status && u.status.status === 'failed').length;
  setKpi('updates', running ? {
    value: running.id,
    sub: running.status.step || 'in progress',
    tone: 'trial',
    bar: running.status.progress || 0,
    barTone: 'trial',
  } : {
    value: String(ups.length),
    unit: 'offered',
    sub: `${done} committed · ${failed} failed or rejected`,
    tone: 'info',
  });

  const h = state.host;
  if (h) {
    setKpi('platform', {
      value: h.os,
      sub: `${h.release} · ${plural(h.cpus, 'CPU')} · up ${fmtDuration(h.uptime * 1000)}`,
      tone: h.qnx ? 'info' : '',
    });
  }
  kpis.updates.value.style.fontSize = running ? '18px' : '';
  kpis.platform.value.style.fontSize = '18px';
  kpis.platform.root.title = h && h.hostname ? `host ${h.hostname}` : '';
}

/* ------------------------------------------------------------------ */
/* Function cards                                                      */
/* ------------------------------------------------------------------ */

function isTrial(snap) {
  return !!snap && (snap.role === 'trial' || (snap.ota && snap.ota.state === 'trial'));
}

function activeFaults(app) {
  return (state.faults.get(app) || []).filter((f) => f.status.aggregatedStatus === 'active').length;
}

function buildSlot(name) {
  const refs = { badge: el('span'), version: el('div', { class: 'slot-version' }) };
  refs.root = el('div', { class: 'slot' },
    el('div', { class: 'slot-top' }, el('span', { class: 'slot-name', text: `Slot ${name}` }), refs.badge),
    refs.version);
  return refs;
}

function buildFact(label) {
  const value = el('div', { class: 'fact-value', text: '—' });
  return { value, root: el('div', { class: 'fact' }, el('div', { class: 'fact-label', text: label }), value) };
}

function buildCard(app) {
  const info = appInfo(app);
  const refs = {
    badges: el('div', { class: 'card-badges' }),
    slotA: buildSlot('A'),
    slotB: buildSlot('B'),
    facts: { pid: buildFact('PID'), uptime: buildFact('Uptime'), period: buildFact('Cycle'), swap: buildFact('Last swap') },
    signals: el('div', { class: 'signals' }),
    ota: el('div', { class: 'ota-line' }),
    event: el('div'),
    faults: el('div'),
    foot: el('span'),
    footErr: el('span', { class: 'err' }),
  };

  let gearRow = null;
  if (app === 'vcu') {
    refs.gearButtons = GEARS.map((g) => el('button', {
      type: 'button', text: g, title: `Select gear ${g}`, 'aria-label': `Gear ${g}`,
      onclick: () => writeSignal(app, 'gear', g),
    }));
    gearRow = el('div', { class: 'gear-row' },
      el('span', { class: 'label', text: 'Gear' }),
      el('div', { class: 'seg', role: 'group', 'aria-label': 'Gear selector' }, ...refs.gearButtons),
      el('span', { class: 'gear-hint', text: 'P is refused while moving' }));
  }

  const root = el('article', { class: 'card' },
    el('div', { class: 'card-head' },
      el('div', { class: `app-icon ${appColor(app)}` }, icon(info.icon)),
      el('div', { class: 'card-title' }, el('h3', { text: app }), el('p', { text: info.desc })),
      refs.badges),
    el('div', { class: 'card-body' },
      el('div', { class: 'slots' }, refs.slotA.root, refs.slotB.root),
      el('div', { class: 'facts' }, ...Object.values(refs.facts).map((f) => f.root)),
      gearRow,
      refs.signals,
      refs.ota,
      refs.event,
      refs.faults),
    el('div', { class: 'card-foot' }, refs.foot, refs.footErr));
  return {
    root, refs, stats: { ok: 0, errors: 0, lastError: '' }, tiles: new Map(), slotVersions: {},
    seq: 0, eventKey: null, eventSeq: 0, commits: null, commitSeq: 0,
  };
}

function renderSlot(card, refs, name, snap) {
  const ota = snap.ota;
  const serving = (snap.proxy && snap.proxy.active_slot) || snap.slot;
  const committed = ota ? ota.active_slot : snap.slot;
  const trial = isTrial(snap);
  let cls = 'slot';
  let b = null;
  let version = 'inactive';
  let versionEmpty = true;

  if (name === committed) {
    version = name === serving ? snap.version
      : card.slotVersions[name] || (ota && ota.active_version !== 'factory' ? ota.active_version : 'factory image');
    versionEmpty = false;
    if (name === serving) {
      cls += ' serving';
      b = badge(snap.frozen ? 'frozen' : 'serving', snap.frozen ? 'warn' : 'ok', true);
    } else {
      cls += ' standby';
      b = badge(trial ? 'frozen standby' : 'standby', 'warn');
    }
  } else if (trial && name === serving) {
    cls += ' trial';
    version = snap.version;
    versionEmpty = false;
    b = badge('trial', 'trial', true);
  } else if (ota && ota.state === 'prepared') {
    cls += ' standby';
    version = ota.package_id || 'prepared';
    versionEmpty = false;
    b = badge('prepared', 'info');
  }
  refs.root.className = cls;
  refs.badge.replaceChildren(...(b ? [b] : []));
  refs.version.textContent = version;
  refs.version.className = `slot-version${versionEmpty ? ' empty-slot' : ''}`;
}

function renderSignals(card, app, snap) {
  for (const [id, s] of Object.entries(snap.signals)) {
    let tile = card.tiles.get(id);
    const label = signalLabel(id, s.unit);
    if (!tile) {
      tile = { value: el('span'), unit: el('span', { class: 'signal-unit', text: id === 'gear' || BOOLEANS.has(id) ? '' : label.unit }) };
      const writable = s.writable && id !== 'gear';
      const root = el('div', { class: `signal${writable ? ' writable' : ''}`, title: label.unit ? `${id} [${label.unit}]` : id },
        el('div', { class: 'signal-label', text: label.name }),
        el('div', { class: 'signal-value' }, tile.value, tile.unit));
      if (writable) {
        const key = `${app}/${id}`;
        const input = el('input', { type: 'number', step: 'any', 'aria-label': `New value for ${label.name}` });
        const submit = () => {
          if (input.value === '') return;
          writeSignal(app, id, Number(input.value));
          input.value = '';
          input.blur();
        };
        input.addEventListener('focus', () => state.editing.add(key));
        input.addEventListener('blur', () => state.editing.delete(key));
        input.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') submit(); });
        root.append(el('div', { class: 'signal-edit' }, input,
          el('button', { type: 'button', class: 'btn btn-sm', text: 'Set', onclick: submit })));
        tile.input = input;
      }
      card.refs.signals.append(root);
      card.tiles.set(id, tile);
    }
    tile.value.textContent = signalText(id, s.value);
    if (tile.input && !state.editing.has(`${app}/${id}`)) tile.input.placeholder = fmt(s.value);
  }
  if (card.refs.gearButtons && snap.signals.gear) {
    card.refs.gearButtons.forEach((b, i) => {
      const on = i === snap.signals.gear.value;
      b.classList.toggle('active', on);
      b.setAttribute('aria-pressed', on ? 'true' : 'false');
    });
  }
}

function renderFaults(card, app, faults) {
  const box = card.refs.faults;
  if (!faults.length) {
    box.replaceChildren();
    return;
  }
  box.replaceChildren(
    el('div', { class: 'faults-head' }, el('b', { text: `Fault memory (${faults.length})` }),
      el('button', { type: 'button', class: 'btn btn-ghost btn-sm', text: 'Clear', onclick: () => clearFaults(app) })),
    ...faults.map((f) => {
      const active = f.status.aggregatedStatus === 'active';
      const label = active ? (f.status.confirmedDTC ? 'active' : 'pending') : 'stored';
      return el('div', { class: 'fault' },
        el('span', {}, el('span', { class: 'fault-code', text: f.code }), el('span', { class: 'fault-name', text: f.fault_name })),
        badge(`${label} ×${f['x-qnx-occurrences']}`, active ? 'bad' : 'warn'));
    }));
}

const ROLLBACK_CODES = new Set(['OTA-0011', 'OTA-0020', 'OTA-0021', 'OTA-0022', 'OTA-0023', 'OTA-0024', 'OTA-0025', 'SEC-0001']);
const eventIcon = (code) => (ROLLBACK_CODES.has(code) ? 'rollback' : code === 'OTA-0026' || code === 'OTA-0027' ? 'info' : 'alert');

function otaItem(label, value) {
  return el('span', {}, `${label} `, el('b', { text: value }));
}

function renderCard(app, snap, faults) {
  const card = state.cards.get(app);
  const { refs } = card;
  card.stats.ok += 1;
  card.stats.lastError = '';

  const active = faults.filter((f) => f.status.aggregatedStatus === 'active').length;
  const trial = isTrial(snap);
  refs.badges.replaceChildren(
    badge(snap.criticality, snap.criticality === 'safety' ? 'info' : ''),
    trial ? badge('update in trial', 'trial', true)
      : active ? badge(`${plural(active, 'active fault')}`, 'bad', true)
        : badge('healthy', 'ok', true));
  card.root.classList.toggle('in-trial', trial);
  card.root.classList.toggle('degraded', !trial && active > 0);
  card.root.classList.remove('down');

  const serving = (snap.proxy && snap.proxy.active_slot) || snap.slot;
  if (!isTrial(snap)) card.slotVersions[serving] = snap.version;
  renderSlot(card, refs.slotA, 'A', snap);
  renderSlot(card, refs.slotB, 'B', snap);

  const proxy = snap.proxy || {};
  refs.facts.pid.value.textContent = String(snap.pid);
  refs.facts.uptime.value.textContent = fmtDuration(snap.uptime_ms);
  refs.facts.period.value.textContent = `${snap.period_us / 1000} ms`;
  refs.facts.swap.value.textContent = proxy.switch_count ? `${fmt(proxy.last_switch_us)} µs` : '—';

  renderSignals(card, app, snap);

  const ota = snap.ota;
  if (ota) {
    refs.ota.replaceChildren(
      otaItem('Security', `v${ota.security_version}`),
      otaItem('Commits', String(ota.commits)),
      otaItem('Rollbacks', ota.rollbacks ? `${ota.rollbacks} (last ${fmt(ota.last_rollback_us / 1000)} ms)` : '0'),
      otaItem('Restarts', ota.restarts ? `${ota.restarts} (last ${fmt(ota.last_restart_us / 1000)} ms)` : '0'),
      proxy.forwards !== undefined ? otaItem('Proxy', `${proxy.forwards} req · ${proxy.forward_errors} err`) : null);
    const ev = ota.last_event;
    const evKey = ev ? `${ev.code}|${ev.detail}` : null;
    if (evKey !== card.eventKey) { card.eventKey = evKey; card.eventSeq = ++card.seq; }
    if (ota.commits !== card.commits) { card.commits = ota.commits; card.commitSeq = ++card.seq; }
    const showEvent = ev && card.eventSeq > card.commitSeq;
    refs.event.replaceChildren(...(showEvent ? [el('div', { class: 'callout callout-bad' },
      icon(eventIcon(ev.code)),
      el('div', { class: 'callout-text' },
        el('b', { text: `${ev.code} ` }), el('span', { text: ev.name }),
        ev.detail ? el('div', { class: 'callout-detail', text: ev.detail }) : null))] : []));
  } else {
    refs.ota.replaceChildren();
    refs.event.replaceChildren();
  }

  renderFaults(card, app, faults);
  refs.foot.textContent = `${plural(card.stats.ok, 'poll')} · ${plural(card.stats.errors, 'error')}`;
  refs.footErr.textContent = '';
}

function renderDown(app, err) {
  const card = state.cards.get(app);
  card.stats.errors += 1;
  card.stats.lastError = err.message;
  card.root.classList.add('down');
  card.root.classList.remove('degraded', 'in-trial');
  card.refs.badges.replaceChildren(badge('not responding', 'bad', true));
  card.refs.foot.textContent = `${plural(card.stats.ok, 'poll')} · ${plural(card.stats.errors, 'error')}`;
  card.refs.footErr.textContent = err.message;
  card.refs.footErr.title = err.message;
}

/* ------------------------------------------------------------------ */
/* Updates                                                             */
/* ------------------------------------------------------------------ */

function statusBadge(st) {
  if (st.status === 'pending') return badge('available');
  if (st.status === 'inProgress') return badge(st.phase === 'prepare' ? 'preparing' : 'running', 'trial', true);
  if (st.status === 'completed') return st.phase === 'prepare' ? badge('prepared', 'info') : badge('committed', 'ok');
  if (st.status === 'failed') {
    const rolled = (st.step || '').startsWith('rolled back');
    return badge(rolled ? 'rolled back' : st.phase === 'prepare' ? 'rejected' : 'failed', 'bad');
  }
  return badge(st.status || '?');
}

async function updateAction(id, op) {
  try {
    await api('PUT', `/sovd/v1/updates/${id}/${op}`);
    // 202 only means the request was accepted; precondition failures are
    // reported through the package status, so report that instead.
    const st = await api('GET', `/sovd/v1/updates/${id}/status`);
    if (st.status === 'failed') {
      const err = st.error || {};
      toast(`${id}: ${op} failed — ${err.vendor_code || err.error_code || ''}: ${err.message || st.step}`);
    } else if (st.status === 'completed') {
      toast(`${id}: ${st.phase} completed`, true);
    } else {
      toast(`${id}: ${op === 'automated' ? 'install' : op} accepted (${st.step || st.status})`, true);
    }
    pollUpdates();
  } catch (e) {
    toast(`${id}: ${e.message}`);
  }
}

function buildUpdateRow(id, d) {
  const app = (d.updated_components || []).join(', ') || '?';
  const refs = {
    badge: el('span'),
    progress: el('div', { class: 'progress' }),
    bar: el('span'),
    step: el('div', { class: 'step' }),
    error: el('div', { class: 'err-line' }),
  };
  refs.progress.append(refs.bar);
  const btn = (op, label, cls, title) => el('button', {
    type: 'button', class: `btn btn-sm ${cls}`, text: label, title, onclick: () => updateAction(id, op),
  });
  refs.buttons = [
    btn('prepare', 'Prepare', 'btn-ghost', 'Verify the package and install it into the inactive slot'),
    btn('execute', 'Execute', 'btn-ghost', 'Start the prepared version on trial, then commit or roll back'),
    btn('automated', 'Install', 'btn-primary', 'Prepare and execute in one step'),
  ];
  refs.row = el('tr', {},
    el('td', {}, el('div', { class: 'pkg-id', text: id }), el('div', { class: 'pkg-name', text: d.update_name || '' })),
    el('td', {}, el('span', { class: 'app-chip' }, el('span', { class: `mini ${appColor(app)}` }), app)),
    el('td', { text: d['x-qnx-version'] || '?' }),
    el('td', { text: String(d['x-qnx-security-version'] ?? '?') }),
    el('td', {}, el('div', { class: 'status-cell' },
      el('div', { class: 'status-line' }, refs.badge, refs.progress), refs.step, refs.error)),
    el('td', {}, el('div', { class: 'actions' }, ...refs.buttons)));
  return { app, refs };
}

function renderUpdate(u, st) {
  const { refs } = u;
  u.status = st;
  refs.badge.replaceChildren(statusBadge(st));
  refs.bar.style.width = `${st.progress || 0}%`;
  refs.progress.className = `progress ${st.status === 'failed' ? 'p-bad' : st.status === 'completed' ? 'p-ok' : st.status === 'inProgress' ? 'p-run' : ''}`;
  refs.progress.hidden = st.status === 'pending';
  refs.step.textContent = st.status === 'pending' ? 'Ready to install' : st.step || '';
  if (st.error) {
    refs.error.replaceChildren(el('span', { class: 'code', text: st.error.vendor_code || st.error.error_code }), st.error.message);
  } else {
    refs.error.replaceChildren();
  }
  const busy = st.status === 'inProgress';
  for (const b of refs.buttons) b.disabled = busy;
}

function renderUpdateFilter() {
  const apps = [...new Set([...state.updates.values()].map((u) => u.app))].sort();
  if (state.updFilter && !apps.includes(state.updFilter)) state.updFilter = '';
  const chip = (value, label) => el('button', {
    type: 'button',
    class: `chip${state.updFilter === value ? ' active' : ''}`,
    'aria-pressed': state.updFilter === value ? 'true' : 'false',
    text: label,
    onclick: () => { state.updFilter = value; renderUpdateTable(); },
  });
  $('#upd-filter').replaceChildren(chip('', `All (${state.updates.size})`),
    ...apps.map((a) => chip(a, a.toUpperCase())));
}

function renderUpdateTable() {
  renderUpdateFilter();
  const rows = [...state.updates.values()].filter((u) => !state.updFilter || u.app === state.updFilter);
  $('#upd-table tbody').replaceChildren(...rows.map((u) => u.refs.row));
  $('#upd-empty').hidden = state.updates.size > 0;
}

async function pollUpdates() {
  let list;
  try {
    list = await api('GET', '/sovd/v1/updates');
  } catch (e) {
    return;
  }
  const ids = list.items;
  let changed = false;
  for (const id of [...state.updates.keys()]) {
    if (!ids.includes(id)) {
      state.updates.delete(id);
      changed = true;
    }
  }
  await Promise.all(ids.map(async (id) => {
    try {
      let u = state.updates.get(id);
      if (!u) {
        const detail = await api('GET', `/sovd/v1/updates/${id}`);
        if (state.updates.has(id)) return;
        u = { id, ...buildUpdateRow(id, detail) };
        state.updates.set(id, u);
        changed = true;
      }
      renderUpdate(u, await api('GET', `/sovd/v1/updates/${id}/status`));
    } catch (e) {
      /* package removed between list and status */
    }
  }));
  if (changed) {
    const sorted = new Map([...state.updates.entries()].sort(([a], [b]) => a.localeCompare(b)));
    state.updates = sorted;
    renderUpdateTable();
  }
  $('#upd-empty').hidden = ids.length > 0;
  renderOverview();
}

/* ------------------------------------------------------------------ */
/* Apps, host and main poll                                            */
/* ------------------------------------------------------------------ */

async function refreshApps() {
  const list = await api('GET', '/sovd/v1/apps');
  const ids = list.items.map((a) => a.id);
  if (ids.join() === state.apps.join()) return;
  state.apps = ids;
  for (const id of ids) {
    if (!state.cards.has(id)) state.cards.set(id, buildCard(id));
  }
  $('#apps').replaceChildren(...ids.map((id) => state.cards.get(id).root));
  const sel = $('#log-src');
  const current = sel.value;
  sel.replaceChildren(el('option', { value: '', text: 'all' }),
    el('option', { value: 'ota-core', text: 'ota-core' }),
    ...ids.map((id) => el('option', { value: id, text: id.toUpperCase() })));
  sel.value = current === 'ota-core' || ids.includes(current) ? current : '';
}

async function refreshHost() {
  try {
    const get = (id) => api('GET', `/sovd/v1/components/hpc/data/${id}`);
    const [ver, os, rel, cpus, up] = await Promise.all([
      api('GET', '/sovd/version-info'), get('os_name'), get('os_release'), get('num_cpus'), get('uptime_s'),
    ]);
    const hostname = await get('hostname').then((r) => r.data).catch(() => '');
    const vi = ver.sovd_info[0];
    const backend = vi.vendor_info.backend;
    $('#server-info').textContent =
      `ASAM SOVD ${vi.version} · gateway ${vi.vendor_info.version} · ${baseUrl().replace(/^https?:\/\//, '')}`;
    const tag = $('#backend');
    tag.hidden = false;
    tag.textContent = backend === 'qnx' ? 'QNX target' : `${backend} backend`;
    tag.className = `tag${backend === 'qnx' ? ' tag-qnx' : ''}`;
    state.host = {
      os: os.data, release: rel.data, cpus: cpus.data, uptime: up.data,
      hostname, qnx: backend === 'qnx',
    };
    $('#host').textContent = `Component hpc · ${os.data} ${rel.data} · ${plural(cpus.data, 'CPU')}`;
    renderOverview();
  } catch (e) {
    /* reported by the main poll */
  }
}

function setConn(ok) {
  $('#conn').className = `status ${ok ? 'status-ok' : 'status-bad'}`;
  $('#conn-text').textContent = ok ? 'online' : 'offline';
}

async function poll() {
  try {
    await refreshApps();
    setConn(true);
  } catch (e) {
    setConn(false);
    return;
  }
  await Promise.all(state.apps.map(async (app) => {
    try {
      const [snap, faults] = await Promise.all([
        api('GET', `/sovd/v1/apps/${app}/x-qnx-snapshot`),
        api('GET', `/sovd/v1/apps/${app}/faults`),
      ]);
      state.snaps.set(app, snap);
      state.faults.set(app, faults.items);
      state.down.delete(app);
      renderCard(app, snap, faults.items);
    } catch (e) {
      state.down.add(app);
      renderDown(app, e);
    }
  }));
  state.lastPoll = new Date();
  $('#poll-info').textContent = `Refresh every ${POLL_MS / 1000} s · last update ${state.lastPoll.toLocaleTimeString()}`;
  renderOverview();
}

/* ------------------------------------------------------------------ */
/* Logs and audit trail                                                */
/* ------------------------------------------------------------------ */

function logClearedKey() {
  return tokenKey().replace('sovd.token:', 'sovd.logCleared:');
}

function logFromSource(e, src) {
  const set = e.context.attributes.buffer_set;
  if (!src) return true;
  if (src === 'ota-core') return set.startsWith('ota-core');
  return set.startsWith(`ecu-${src}-`) || set.startsWith(`ecu-proxy-${src}`);
}

/* All sources merged, newest first, in a scroll box. */
async function pollLogs() {
  try {
    const sev = $('#log-sev').value;
    const src = $('#log-src').value;
    const res = await api('GET', `/sovd/v1/x-qnx-logs?limit=200&severity=${sev}`);
    state.logNewest = res.items[0] || state.logNewest;
    const cleared = localStorage.getItem(logClearedKey()) || '';
    const items = res.items.filter((e) => e.timestamp > cleared && logFromSource(e, src));
    $('#log-table tbody').replaceChildren(...items.map((e) => el('tr', {},
      el('td', { class: 'muted', text: e.timestamp.replace('T', ' ').replace('Z', '') }),
      el('td', {}, el('span', { class: `sev sev-${e.severity}`, text: e.severity })),
      el('td', { class: 'muted', text: e.context.attributes.buffer_set }),
      el('td', { class: 'wrap', text: e.msg }))));
    $('#log-empty').hidden = items.length > 0;
    $('#log-count').textContent = String(items.length);
  } catch (e) {
    /* reported by the main poll */
  }
}

function clearLogs() {
  if (state.logNewest) localStorage.setItem(logClearedKey(), state.logNewest.timestamp);
  $('#log-table tbody').replaceChildren();
  $('#log-empty').hidden = false;
  $('#log-count').textContent = '0';
}

function auditKey(r) {
  return [r.time, r.event, r.update, r.app, r.result, r.client, r.detail].join('|');
}

function auditClearedKey() {
  return tokenKey().replace('sovd.token:', 'sovd.auditCleared:');
}

/* Records are newest first: keep only those newer than the last "Clear". */
function auditVisible(items) {
  let mark;
  try {
    mark = JSON.parse(localStorage.getItem(auditClearedKey()));
  } catch (e) {
    mark = null;
  }
  if (!mark) return items;
  const idx = items.findIndex((r) => auditKey(r) === mark.key);
  return idx >= 0 ? items.slice(0, idx) : items.filter((r) => r.time > mark.time);
}

async function pollAudit() {
  try {
    const res = await api('GET', '/sovd/v1/x-qnx-audit');
    state.auditNewest = res.items[0] || state.auditNewest;
    const items = auditVisible(res.items);
    $('#audit-table tbody').replaceChildren(...items.map((r) => el('tr', {},
      el('td', { class: 'muted', text: r.time.replace('T', ' ').replace('.000Z', '') }),
      el('td', {}, el('span', { class: `ev ev-${r.event}`, text: r.event })),
      el('td', { class: 'pkg-id', text: r.update }),
      el('td', { text: r.app }),
      el('td', { text: r.result }),
      el('td', { class: 'muted', text: r.client }),
      el('td', { class: 'wrap', text: r.detail }))));
    $('#audit-empty').hidden = items.length > 0;
    $('#audit-count').textContent = String(items.length);
  } catch (e) {
    /* gateway without ota-core */
  }
}

function clearAudit() {
  const r = state.auditNewest;
  if (r) localStorage.setItem(auditClearedKey(), JSON.stringify({ time: r.time, key: auditKey(r) }));
  $('#audit-table tbody').replaceChildren();
  $('#audit-empty').hidden = false;
  $('#audit-count').textContent = '0';
}

/* ------------------------------------------------------------------ */
/* Chrome: theme, settings, tabs                                       */
/* ------------------------------------------------------------------ */

function applyTheme(theme) {
  document.documentElement.dataset.theme = theme;
  $('#theme-toggle').replaceChildren(icon(theme === 'dark' ? 'sun' : 'moon'));
}

function initChrome() {
  const saved = localStorage.getItem('sovd.theme');
  const prefersLight = window.matchMedia && window.matchMedia('(prefers-color-scheme: light)').matches;
  applyTheme(saved || (prefersLight ? 'light' : 'dark'));
  $('#theme-toggle').addEventListener('click', () => {
    const next = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
    localStorage.setItem('sovd.theme', next);
    applyTheme(next);
  });

  const settingsBtn = $('#settings-toggle');
  settingsBtn.append(icon('settings'));
  settingsBtn.addEventListener('click', () => {
    const panel = $('#settings');
    panel.hidden = !panel.hidden;
    settingsBtn.setAttribute('aria-expanded', panel.hidden ? 'false' : 'true');
    if (!panel.hidden) $('#base-url').focus();
  });

  for (const tab of document.querySelectorAll('.tab')) {
    tab.addEventListener('click', () => {
      for (const t of document.querySelectorAll('.tab')) {
        const on = t === tab;
        t.classList.toggle('active', on);
        t.setAttribute('aria-selected', on ? 'true' : 'false');
        $(`#${t.dataset.tab}`).hidden = !on;
      }
    });
  }
}

function loop(fn, ms) {
  const run = async () => {
    await fn();
    setTimeout(run, ms);
  };
  run();
}

function init() {
  initChrome();
  buildOverview();

  const params = new URLSearchParams(window.location.search);
  $('#base-url').value = params.get('gateway') || localStorage.getItem('sovd.base') || '';
  $('#token').value = localStorage.getItem(tokenKey()) || '';
  $('#base-url').addEventListener('change', () => {
    localStorage.setItem('sovd.base', $('#base-url').value.trim());
    $('#token').value = localStorage.getItem(tokenKey()) || '';
    state.apps = [];
    state.snaps.clear();
    state.faults.clear();
    state.auditNewest = null;
    state.logNewest = null;
    refreshHost();
  });
  $('#token').addEventListener('change', () => localStorage.setItem(tokenKey(), $('#token').value.trim()));
  $('#log-src').addEventListener('change', pollLogs);
  $('#log-sev').addEventListener('change', pollLogs);
  $('#audit-clear').addEventListener('click', clearAudit);
  $('#log-clear').addEventListener('click', clearLogs);

  loop(poll, POLL_MS);
  loop(pollUpdates, POLL_MS);
  loop(pollLogs, LOG_POLL_MS);
  loop(pollAudit, LOG_POLL_MS);
  loop(refreshHost, 5000);
}

init();
