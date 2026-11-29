(() => {
  'use strict';

  const D = document, M = Math, $ = (id) => D.getElementById(id), qsa = (s, r = D) => Array.from(r.querySelectorAll(s));
  const txt = (id, s) => { $(id).textContent = s; }, cls = (id, c) => { $(id).className = c; };
  const bdg = (id, s, b) => { txt(id, s); cls(id, 'badge b-' + b); };
  const hide = (id, on) => $(id).classList.toggle('hide', !!on);
  const V = (id) => $(id).value.trim(), C = (id) => $(id).checked, fin = (v) => Number.isFinite(+v);
  const clamp = (v, a, b) => M.max(a, M.min(b, v));
  const intv = (id, a = 0, b = 1e9) => clamp(parseInt($(id).value, 10) || 0, a, b);
  const num = (v, d = 1) => fin(v) ? (+v).toFixed(d) : '--';
  const esc = (s) => String(s ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

  const S = {
    lang: 'zh', lm: 'dim', lk: 0, tel: null, cfg: null, tasks: null, otaS: null,
    cOk: 0, cB: 0, tOk: 0, tB: 0, iOk: 0, iB: 0, oD: 0, fD: 0, fDir: 0,
    es: null, retry: 2000, sT: 0, pT: 0, pB: 0, lastAt: 0, tt: 0, dT: 0,
    ota: { run: 0, pause: 0, abort: 0, ac: null, wake: null },
  };

  /* ---------- i18n (Default: Simplified Chinese 'zh') ---------- */
  const L = (z, e) => S.lang === 'en' ? e : z;
  const LINK_L = [['连接中', 'Connecting'], ['实时', 'Live'], ['轮询', 'Poll'], ['离线', 'Offline']];

  function applyLang() {
    const en = S.lang === 'en';
    D.documentElement.lang = en ? 'en' : 'zh-CN';
    D.title = L('MYNOVA 智能电源', 'MYNOVA SmartPower');
    qsa('[data-i18n]').forEach((el) => {
      if (el.dataset.z === undefined) el.dataset.z = el.textContent;
      el.textContent = en ? el.dataset.i18n : el.dataset.z;
    });
    $('in-cd-min').placeholder = L('分钟', 'Minutes');
    $('b-rssi').title = L('WiFi 信号', 'WiFi RSSI');
    $('btn-lang').title = L('切换中英文', 'Switch ZH/EN');
    $('btn-theme').title = L('切换主题', 'Toggle Theme');
    setLink(S.lm, S.lk);
    txt('btn-ota-pause', S.ota.pause ? L('继续', 'Resume') : L('暂停', 'Pause'));
    if (S.tel) renderTel(S.tel); else renderClock(0, '');
    setPassHints(S.cfg || {});
    if (S.tasks) renderTasks(S.tasks);
    renderOtaRes(S.otaS);
  }

  const ls = (k, v) => { try { return v === undefined ? localStorage.getItem('mynova_' + k) : localStorage.setItem('mynova_' + k, v); } catch {} };
  const setK = (arr, k) => arr.forEach(([id, v]) => { $(id)[k] = v; });

  function initLang() {
    const v = ls('lang');
    if (v === 'en' || v === 'zh') S.lang = v;
    applyLang();
    $('btn-lang').onclick = () => {
      S.lang = S.lang === 'zh' ? 'en' : 'zh';
      ls('lang', S.lang);
      applyLang();
    };
  }

  /* ---------- Pure-JS IEEE CRC32 & SHA-256 ---------- */
  const CT = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let j = 0; j < 8; j++) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
    CT[i] = c >>> 0;
  }
  function crc32Hex(u) {
    let c = 0xffffffff;
    for (let i = 0; i < u.length; i++) c = CT[(c ^ u[i]) & 255] ^ (c >>> 8);
    return ((c ^ 0xffffffff) >>> 0).toString(16).padStart(8, '0');
  }

  const SK = new Uint32Array(64), SH = new Uint32Array(8);
  for (let p = 2, n = 0; n < 64; p++) {
    let ok = 1;
    for (let d = 2; d * d <= p; d++) if (p % d === 0) { ok = 0; break; }
    if (ok) {
      if (n < 8) SH[n] = ((Math.sqrt(p) % 1) * 4294967296) >>> 0;
      SK[n++] = ((Math.cbrt(p) % 1) * 4294967296) >>> 0;
    }
  }
  function sha256Hex(u) {
    const H = new Uint32Array(SH), W = new Uint32Array(64), rr = (x, n) => (x >>> n) | (x << (32 - n));
    const blk = (b, o) => {
      for (let i = 0, j = o; i < 16; i++, j += 4) W[i] = ((b[j] << 24) | (b[j + 1] << 16) | (b[j + 2] << 8) | b[j + 3]) >>> 0;
      for (let i = 16; i < 64; i++) W[i] = (W[i - 16] + (rr(W[i - 15], 7) ^ rr(W[i - 15], 18) ^ (W[i - 15] >>> 3)) + W[i - 7] + (rr(W[i - 2], 17) ^ rr(W[i - 2], 19) ^ (W[i - 2] >>> 10))) >>> 0;
      let [a, b0, c, d, e, f, g, h] = H;
      for (let i = 0; i < 64; i++) {
        const t1 = (h + (rr(e, 6) ^ rr(e, 11) ^ rr(e, 25)) + ((e & f) ^ (~e & g)) + SK[i] + W[i]) >>> 0;
        const t2 = ((rr(a, 2) ^ rr(a, 13) ^ rr(a, 22)) + ((a & b0) ^ (a & c) ^ (b0 & c))) >>> 0;
        h = g; g = f; f = e; e = (d + t1) >>> 0; d = c; c = b0; b0 = a; a = (t1 + t2) >>> 0;
      }
      const v = [a, b0, c, d, e, f, g, h];
      for (let i = 0; i < 8; i++) H[i] = (H[i] + v[i]) >>> 0;
    };
    const len = u.length, rem = len & 63, full = len - rem, tl = rem < 56 ? 64 : 128, tail = new Uint8Array(tl);
    for (let o = 0; o < full; o += 64) blk(u, o);
    tail.set(u.subarray(full)); tail[rem] = 0x80;
    const dv = new DataView(tail.buffer);
    dv.setUint32(tl - 8, M.floor(len / 0x20000000), false);
    dv.setUint32(tl - 4, (len << 3) >>> 0, false);
    for (let o = 0; o < tl; o += 64) blk(tail, o);
    return Array.from(H, (x) => x.toString(16).padStart(8, '0')).join('');
  }

  /* ---------- Utilities & API ---------- */
  const p2 = (n) => String(n ?? 0).padStart(2, '0');
  const fmtDur = (s) => {
    s = M.max(0, M.floor(+s || 0));
    const d = M.floor(s / 86400);
    return (d ? `${d}d ` : '') + `${p2(M.floor((s % 86400) / 3600))}:${p2(M.floor((s % 3600) / 60))}:${p2(s % 60)}`;
  };
  function toast(msg, err = 0) {
    txt('toast', msg); cls('toast', 'toast' + (err ? ' err' : ''));
    clearTimeout(S.tt); S.tt = setTimeout(() => hide('toast', 1), err ? 4200 : 2400);
  }
  const run = (fn) => Promise.resolve().then(fn).catch((e) => toast(e.message, 1));
  function ask(title, body, okText, danger = 0, match = '') {
    return new Promise((res) => {
      const m = $('modal'), inp = $('m-in'), ok = $('m-yes'), no = $('m-no');
      txt('m-title', title); txt('m-body', body);
      ok.textContent = okText || L('确认', 'Confirm');
      ok.className = 'btn ' + (danger ? 'btn-err' : 'btn-pri');
      inp.value = ''; hide('m-in-w', !match);
      if (match) inp.placeholder = L(`输入 ${match} 确认`, `Type ${match}`);
      ok.disabled = !!match; hide('modal', 0);
      const onI = () => { ok.disabled = inp.value.trim().toUpperCase() !== match; };
      const done = (v) => { hide('modal', 1); inp.removeEventListener('input', onI); ok.onclick = no.onclick = m.onclick = null; res(v); };
      if (match) { inp.addEventListener('input', onI); setTimeout(() => inp.focus(), 30); }
      ok.onclick = () => done(true); no.onclick = () => done(false); m.onclick = (e) => { if (e.target === m) done(false); };
    });
  }
  async function req(url, opts = {}, ms = 8000, trackOta = 0) {
    const ac = new AbortController(), t = setTimeout(() => ac.abort(), ms);
    if (trackOta) S.ota.ac = ac;
    const cfg = { signal: ac.signal, cache: 'no-store', ...opts };
    if (cfg.body && typeof cfg.body === 'object' && !(cfg.body instanceof Uint8Array)) {
      cfg.headers = { 'Content-Type': 'application/json', ...(cfg.headers || {}) };
      cfg.body = JSON.stringify(cfg.body);
    }
    try {
      const r = await fetch(url, cfg), tx = await r.text();
      let d = {};
      if (tx) { try { d = JSON.parse(tx); } catch { d = { message: tx }; } }
      return { status: r.status, ok: r.ok, d };
    } finally { clearTimeout(t); if (trackOta && S.ota.ac === ac) S.ota.ac = null; }
  }
  async function api(url, opts, ms) {
    const r = await req(url, opts, ms);
    if (!r.ok) throw new Error(r.d.error || r.d.message || `HTTP ${r.status}`);
    return r.d;
  }
  const post = (u, b = {}, ms) => api(u, { method: 'POST', body: b }, ms);
  const drag = (el, k) => { el.onpointerdown = () => { S[k] = 1; }; el.onpointerup = el.onpointercancel = () => { S[k] = 0; }; };
  async function once(bk, url, fn, n) {
    if (S[bk]) return; S[bk] = 1;
    try { fn(await api(url)); if (n) toast(L('已刷新', 'Refreshed')); }
    catch (e) { toast(e.message, 1); } finally { S[bk] = 0; }
  }

  /* ---------- Theme & Tabs ---------- */
  function initTheme() {
    let cur = ls('theme') || '';
    if (cur !== 'light' && cur !== 'dark') cur = (matchMedia && matchMedia('(prefers-color-scheme: light)').matches) ? 'light' : 'dark';
    D.documentElement.dataset.theme = cur;
    $('btn-theme').onclick = () => {
      const next = D.documentElement.dataset.theme === 'light' ? 'dark' : 'light';
      D.documentElement.dataset.theme = next; ls('theme', next);
    };
  }
  function initTabs() {
    qsa('.tab').forEach((b) => {
      b.onclick = () => {
        const k = b.dataset.tab;
        qsa('.tab').forEach((x) => x.classList.toggle('on', x === b));
        qsa('.pane').forEach((p) => p.classList.toggle('on', p.id === `p-${k}`));
        if ((k === 'disp' || k === 'net' || k === 'tasks') && !S.cOk) loadCfg();
        if (k === 'tasks') {
          S.fDir = 0;
          if (S.tel && fin(S.tel.fanPct)) { const fp = clamp(M.round(+S.tel.fanPct), 0, 100); $('t-fan').value = fp; txt('t-fan-v', `${fp}%`); }
          if (!S.tOk) loadTasks();
        }
        if (k === 'sys') { if (!S.iOk) loadInfo(); if (!S.ota.run) checkOta(); }
      };
    });
    qsa('[data-reload]').forEach((b) => { b.onclick = () => { const k = b.dataset.reload; (k === 'cfg' ? loadCfg : k === 'tasks' ? loadTasks : loadInfo)(1); }; });
  }

  /* ---------- Telemetry & Clock ---------- */
  function setLink(m, i) { S.lm = m; S.lk = i; cls('b-link', 'pill pill-' + m); txt('s-link', L(...LINK_L[i])); }
  function renderSys(y) {
    if (y.fw) txt('i-fw', y.fw);
    if (y.flashMb) txt('i-fl', `${y.flashMb} MB`);
    if (fin(y.heap)) txt('i-hp', `${M.round(+y.heap / 1024)} KB`);
    if (y.ip) txt('i-wi', `${y.ip}${fin(y.rssi) && +y.rssi < 0 ? ` (${y.rssi} dBm)` : ''}`);
    if (fin(y.uptime)) txt('i-up', fmtDur(y.uptime));
    if (y.resetReason) txt('i-rr', y.resetReason);
  }
  function renderClock(sync, str) {
    const ok = !!sync && !!(str && String(str).trim()), v = ok ? String(str).trim() : L('未同步', 'Unsynced');
    txt('t-clock', v); txt('n-clock', v);
    bdg('t-sync-st', ok ? L('已同步', 'Synced') : L('未同步', 'Unsynced'), ok ? 'ok' : 'warn');
  }

  function renderTel(t) {
    if (!t || typeof t !== 'object') return;
    S.tel = t; S.lastAt = Date.now();
    const onl = t.online !== false, pwr = !!t.powerOn;
    hide('al-off', onl);
    const hf = (Number(t.faultWord) || 0) !== 0 || !!(t.faultText && String(t.faultText).trim());
    hide('al-fault', !hf);
    if (hf) {
      const hx = '0x' + (Number(t.faultWord) || 0).toString(16).toUpperCase().padStart(4, '0');
      txt('d-fault-txt', t.faultText ? `${hx} — ${t.faultText}` : `STATUS_WORD ${hx}`);
    }
    bdg('d-pstate', !onl ? L('离线', 'OFFLINE') : (pwr ? L('已开机', 'POWER ON') : L('待机', 'STANDBY')), !onl ? 'warn' : (pwr ? 'ok' : 'dim'));
    txt('d-run', L('运行 ', 'Run ') + fmtDur(t.runSec));
    $('btn-pwr').classList.toggle('on', pwr);
    txt('btn-pwr-lbl', pwr ? L('关闭电源', 'Turn OFF') : L('开启电源', 'Turn ON'));

    const cd = Number(t.countdownSec) || 0;
    hide('d-cd-bar', cd <= 0); if (cd > 0) txt('d-cd-val', fmtDur(cd));

    const ki = num(t.kwhIn, 3), ko = num(t.kwhOut, 3), eff = clamp(Number(t.eff) || 0, 0, 100);
    for (const [id, v] of [
      ['d-win', num(t.win)], ['d-vin', `${num(t.vin)} V`], ['d-iin', `${num(t.iin, 2)} A`],
      ['d-wout', num(t.wout)], ['d-vout', `${num(t.vout, 2)} V`], ['d-iout', `${num(t.iout, 2)} A`],
      ['d-kwh-in', `${ki} kWh`], ['d-kwh-out', `${ko} kWh`], ['d-kwh-i2', ki], ['d-kwh-o2', ko],
      ['d-eff', num(eff)], ['d-rpm', `${Math.round(Number(t.fanRpm) || 0)} RPM`],
    ]) txt(id, v);
    $('d-eff-bar').style.width = `${eff}%`;

    const ts = Array.isArray(t.temp) ? t.temp : [];
    for (let i = 0; i < 3; i++) {
      const v = ts[i], f = fin(v);
      txt(`d-t${i}`, f ? `${(+v).toFixed(1)}°C` : '--°C');
      cls(`d-t${i}`, 'mono' + (f ? (+v >= 75 ? ' t-crit' : +v >= 60 ? ' t-hot' : '') : ''));
    }
    if (fin(t.fanPct)) {
      const fp = clamp(M.round(+t.fanPct), 0, 100);
      txt('d-fan-pct', L(`风扇 ${fp}%`, `Fan ${fp}%`));
      if (!S.fD && !S.fDir) { $('t-fan').value = fp; txt('t-fan-v', `${fp}%`); }
    } else txt('d-fan-pct', '--%');

    renderClock(t.timeSynced, t.timeStr);

    const { display: dp, wifi: w, mqtt: m, sys: y } = t;
    if (dp) {
      const ds = String(dp.state || (dp.on ? 'ACTIVE' : 'SLEEP')).toUpperCase();
      const dm = { ACTIVE: L('亮屏', 'ACTIVE'), DIM: L('变暗', 'DIM'), SCREENSAVER: L('屏保', 'SCREENSAVER'), SLEEP: L('息屏', 'SLEEP') };
      bdg('d-oled-st', dm[ds] || ds, ds === 'ACTIVE' ? 'ok' : ds === 'DIM' ? 'warn' : 'dim');
      $('q-oled-on').checked = !!dp.on;
      if (!S.oD && fin(dp.brightness)) { const bv = M.round(+dp.brightness); $('q-oled-br').value = bv; txt('q-oled-bv', `${bv}%`); }
    }
    if (w) {
      const r = Number(w.rssi);
      if (w.sta && fin(r) && r < 0) {
        txt('s-rssi', `${r} dBm`); cls('b-rssi', 'pill ' + (r >= -67 ? 'pill-ok' : r >= -80 ? 'pill-warn' : 'pill-err'));
        bdg('n-sta-st', `${w.ssid || L('已连接', 'Connected')}${w.ip ? ' · ' + w.ip : ''}`, 'ok');
      } else if (w.ap) { txt('s-rssi', 'AP'); cls('b-rssi', 'pill pill-warn'); bdg('n-sta-st', L('AP 模式', 'AP Mode'), 'warn'); }
      else { txt('s-rssi', '--'); cls('b-rssi', 'pill pill-dim'); bdg('n-sta-st', L('未连接', 'Disconnected'), 'dim'); }
      if (w.ip) txt('i-wi', `${w.ip}${fin(r) && r < 0 ? ` (${r} dBm)` : ''}`);
    }
    if (m) {
      hide('b-mqtt', !m.enabled);
      if (!m.enabled) bdg('n-mqtt-st', L('已禁用', 'Disabled'), 'dim');
      else if (m.connected) { cls('b-mqtt', 'pill pill-ok'); txt('b-mqtt', 'MQTT'); bdg('n-mqtt-st', L('已连接', 'Connected'), 'ok'); }
      else { cls('b-mqtt', 'pill pill-err'); txt('b-mqtt', 'MQTT!'); bdg('n-mqtt-st', L('未连接', 'Disconnected'), 'err'); }
    }
    if (y) renderSys(y);
  }

  /* ---------- SSE + Polling ---------- */
  const stopPoll = () => { if (S.pT) { clearInterval(S.pT); S.pT = 0; } };
  async function pollOnce() {
    if (S.pB || D.hidden || S.ota.run) return;
    S.pB = 1;
    try { renderTel(await api('/api/telemetry', {}, 4500)); setLink('warn', 2); }
    catch { if (Date.now() - S.lastAt > 10000) setLink('err', 3); }
    finally { S.pB = 0; }
  }
  const startPoll = () => { if (!S.pT) { pollOnce(); S.pT = setInterval(pollOnce, 3000); } };
  const closeSSE = () => { if (S.es) { try { S.es.close(); } catch {} S.es = null; } if (S.sT) { clearTimeout(S.sT); S.sT = 0; } };
  function connectSSE() {
    closeSSE(); if (D.hidden || S.ota.run) return;
    if (typeof EventSource === 'undefined') { startPoll(); return; }
    try {
      const es = new EventSource('/api/events'); S.es = es;
      es.onopen = () => { S.retry = 2000; stopPoll(); setLink('ok', 1); };
      es.addEventListener('telemetry', (e) => { S.retry = 2000; stopPoll(); setLink('ok', 1); try { renderTel(JSON.parse(e.data)); } catch {} });
      es.onerror = () => { closeSSE(); startPoll(); const w = S.retry; S.retry = Math.min(15000, Math.round(w * 1.8)); S.sT = setTimeout(connectSSE, w); };
    } catch { startPoll(); }
  }
  D.addEventListener('visibilitychange', () => { if (D.hidden) { closeSSE(); stopPoll(); } else { S.retry = 2000; connectSSE(); } });
  setInterval(() => { if (!D.hidden && !S.ota.run && S.es && S.lastAt && Date.now() - S.lastAt > 15000) { closeSSE(); startPoll(); S.sT = setTimeout(connectSSE, S.retry); } }, 5000);

  /* ---------- Dashboard ---------- */
  function initDash() {
    $('btn-pwr').onclick = () => run(async () => {
      const n = !(S.tel && S.tel.powerOn);
      if (!await ask(n ? L('开启电源？', 'Turn Power ON?') : L('关闭电源？', 'Turn Power OFF?'), n ? L('确认开启 12V 输出？', 'Enable 12V output?') : L('立即切断 12V 输出？', 'Cut 12V output now?'), n ? L('开启', 'ON') : L('关闭', 'OFF'), !n)) return;
      await post('/api/power', { on: n }); toast(n ? L('已开机', 'Power ON') : L('已关机', 'Power OFF'));
    });
    $('btn-clr-fault').onclick = () => run(async () => { await post('/api/faults/clear'); toast(L('故障已清除', 'Cleared')); });
    $('btn-rst-kwh').onclick = () => run(async () => {
      if (!await ask(L('清零电量？', 'Reset kWh?'), L('清空累计电量？', 'Clear kWh?'), L('清零', 'Reset'), 1)) return;
      await post('/api/energy/reset'); toast(L('电量已清零', 'kWh reset'));
    });
    const setCd = (min) => run(async () => {
      const m = clamp(parseInt(min, 10) || 0, 0, 1440);
      await post('/api/countdown', { minutes: m }); toast(m > 0 ? L(`${m} 分钟后关机`, `Off in ${m}m`) : L('已取消', 'Cancelled'));
    });
    qsa('[data-cd]').forEach((b) => { b.onclick = () => { $('in-cd-min').value = b.dataset.cd; setCd(b.dataset.cd); }; });
    $('btn-cd-set').onclick = () => setCd($('in-cd-min').value);
    $('btn-cd-cancel').onclick = () => setCd(0);
    $('q-oled-on').onchange = (e) => run(() => post('/api/display', { on: e.target.checked }));
    const br = $('q-oled-br');
    drag(br, 'oD');
    br.oninput = () => {
      const v = intv('q-oled-br', 0, 100); txt('q-oled-bv', `${v}%`);
      clearTimeout(S.dT); S.dT = setTimeout(() => run(() => post('/api/display', { brightness: v, on: v > 0 })), 220);
    };
  }

  /* ---------- Config ---------- */
  function setPassHints(c) {
    const w = c.wifi || {}, m = c.mqtt || {}, a = c.auth || {};
    for (const [id, has] of [['n-pass', w.hasPassword], ['n-ap-pass', w.hasApPassword], ['m-pass', m.hasPassword], ['a-pass', a.hasPassword]]) {
      const el = $(id);
      if (S.cfg) el.value = '';
      el.placeholder = has ? L('已保存 — 留空不变', 'Saved — blank to keep') : L('留空保持不变', 'Blank to keep');
    }
  }
  function applyCfg(c) {
    if (!c || typeof c !== 'object') return;
    S.cfg = c; S.cOk = 1;
    const d = c.display || {}, w = c.wifi || {}, n = c.ntp || {}, m = c.mqtt || {}, a = c.auth || {}, br = d.brightness ?? 65;
    if (!S.fD && !S.fDir && !S.tel && fin(c.fanTargetPct)) { const fp = clamp(M.round(+c.fanTargetPct), 0, 100); $('t-fan').value = fp; txt('t-fan-v', `${fp}%`); }
    txt('c-br-v', `${br}%`);
    setK([
      ['c-br', br], ['c-dim', d.dimSec ?? 30], ['c-off-on', d.offOnSec ?? 180], ['c-off-stb', d.offStbSec ?? 20],
      ['c-delta', d.loadDeltaW ?? 15], ['c-ns', d.nightStart ?? 23], ['c-ne', d.nightEnd ?? 7],
      ['n-ssid', w.ssid || ''], ['n-ip', w.ip || ''], ['n-gw', w.gateway || ''], ['n-sub', w.subnet || '255.255.255.0'],
      ['n-dns', w.dns || ''], ['n-ap-ssid', w.apSsid || 'MYNOVA'], ['n-ap-off', w.apAutoOffSec ?? 300],
      ['n-ntp', n.server || 'pool.ntp.org'], ['n-tz', n.tzOffsetMin ?? 480],
      ['m-host', m.host || ''], ['m-port', m.port ?? 1883], ['m-user', m.user || ''], ['m-pfx', m.topicPrefix || 'mynova'],
      ['m-int', m.intervalSec ?? 5], ['a-user', a.user || 'admin'],
    ], 'value');
    setK([
      ['c-ac-on', !!c.acAutoOn], ['c-ss', d.screensaver !== false], ['c-wload', d.wakeOnLoad !== false],
      ['c-night', !!d.nightMode], ['n-sta-en', w.staEnabled !== false], ['n-sip-en', !!w.staticIp],
      ['n-ap-en', !!w.apEnabled], ['m-en', !!m.enabled], ['m-ha', m.haDiscovery !== false], ['a-en', !!a.enabled],
    ], 'checked');
    hide('n-sip-box', !w.staticIp);
    const tx = $('n-txp'), tv = Number(w.txPowerDbm ?? 19.5);
    let bo = tx.options[0].value, bd = 1e9;
    for (const o of tx.options) { const df = Math.abs(Number(o.value) - tv); if (df < bd) { bd = df; bo = o.value; } }
    tx.value = bo;
    setPassHints(c);
  }
  const loadCfg = (n = 0) => once('cB', '/api/config', applyCfg, n);
  const saveCfg = (patch) => run(async () => { await post('/api/config', patch); toast(L('已保存', 'Saved')); loadCfg(); });
  const kb = (b) => (b / 1024).toFixed(0);
  const onSub = (id, fn) => { $(id).onsubmit = (e) => { e.preventDefault(); fn(); }; };

  function initForms() {
    $('c-br').oninput = (e) => txt('c-br-v', `${e.target.value}%`);
    onSub('f-disp', () => saveCfg({ display: { brightness: intv('c-br', 0, 100), dimSec: intv('c-dim', 0, 3600), offOnSec: intv('c-off-on', 0, 3600), offStbSec: intv('c-off-stb', 0, 3600), screensaver: C('c-ss'), wakeOnLoad: C('c-wload'), loadDeltaW: parseFloat($('c-delta').value) || 15, nightMode: C('c-night'), nightStart: intv('c-ns', 0, 23), nightEnd: intv('c-ne', 0, 23) } }));
    $('c-ac-on').onchange = (e) => saveCfg({ acAutoOn: e.target.checked });
    $('n-sip-en').onchange = (e) => hide('n-sip-box', !e.target.checked);
    onSub('f-sta', () => {
      const wifi = { staEnabled: C('n-sta-en'), ssid: V('n-ssid'), txPowerDbm: parseFloat($('n-txp').value) || 19.5, staticIp: C('n-sip-en'), ip: V('n-ip'), gateway: V('n-gw'), subnet: V('n-sub'), dns: V('n-dns') };
      if ($('n-pass').value) wifi.password = $('n-pass').value;
      saveCfg({ wifi });
    });
    onSub('f-ap', () => {
      const pw = $('n-ap-pass').value;
      if (pw.length > 0 && pw.length < 8) { toast(L('热点密码 ≥8 位', 'Password ≥8 chars'), 1); return; }
      const wifi = { apEnabled: C('n-ap-en'), apSsid: V('n-ap-ssid'), apAutoOffSec: intv('n-ap-off', 0, 3600) };
      if (pw) wifi.apPassword = pw;
      saveCfg({ wifi });
    });
    qsa('[data-tz]').forEach((b) => { b.onclick = () => { $('n-tz').value = b.dataset.tz; }; });
    onSub('f-ntp', () => saveCfg({ ntp: { server: V('n-ntp') || 'pool.ntp.org', tzOffsetMin: parseInt($('n-tz').value, 10) || 0 } }));
    qsa('[data-sync-time]').forEach((btn) => {
      btn.onclick = () => run(async () => {
        const all = qsa('[data-sync-time]'); all.forEach((b) => { b.disabled = true; });
        try {
          const r = await post('/api/time/sync', {}, 10000);
          if ('timeSynced' in r || 'timeStr' in r) renderClock(r.timeSynced, r.timeStr);
          toast(r.timeSynced && r.timeStr ? L(`已同步: ${r.timeStr}`, `Synced: ${r.timeStr}`) : L('已触发 NTP 校时', 'Time sync requested'));
        } finally { all.forEach((b) => { b.disabled = false; }); }
      });
    });
    onSub('f-mqtt', () => {
      const mqtt = { enabled: C('m-en'), haDiscovery: C('m-ha'), host: V('m-host'), port: intv('m-port', 1, 65535) || 1883, user: V('m-user'), topicPrefix: V('m-pfx') || 'mynova', intervalSec: intv('m-int', 1, 300) || 5 };
      if ($('m-pass').value) mqtt.password = $('m-pass').value;
      saveCfg({ mqtt });
    });
    onSub('f-auth', () => {
      const auth = { enabled: C('a-en'), user: V('a-user') || 'admin' };
      if ($('a-pass').value) auth.password = $('a-pass').value;
      saveCfg({ auth });
    });
    $('btn-scan').onclick = () => run(async () => {
      const btn = $('btn-scan'), box = $('wifi-list');
      btn.disabled = true; btn.textContent = L('扫描中...', 'Scanning...');
      try {
        let r = await api('/api/wifi/scan', {}, 12000);
        for (let i = 0; i < 4 && r.scanning; i++) { await new Promise((x) => setTimeout(x, 1200)); r = await api('/api/wifi/scan', {}, 12000); }
        const nets = Array.isArray(r) ? r : (r.networks || []);
        hide('wifi-list', 0);
        if (!nets.length) box.innerHTML = `<div class="empty">${esc(r.scanning ? L('扫描进行中，请重试', 'Scanning — retry') : L('未发现网络', 'No networks'))}</div>`;
        else {
          nets.sort((a, b) => (b.rssi || -99) - (a.rssi || -99));
          box.innerHTML = nets.map((n) => `<div class="witem" data-ssid="${esc(n.ssid)}"><span>${esc(n.ssid || L('(隐藏)', '(hidden)'))}${n.enc ? ' 🔒' : ''}</span><span class="mono sub">${esc(n.rssi)} dBm</span></div>`).join('');
          qsa('.witem', box).forEach((el) => { el.onclick = () => { $('n-ssid').value = el.dataset.ssid; toast(L('已选 ', 'Selected ') + el.dataset.ssid); }; });
        }
      } finally { btn.disabled = false; btn.textContent = L('扫描 WiFi', 'Scan WiFi'); }
    });
  }

  /* ---------- Tasks & Fan ---------- */
  function fmtDays(m) {
    const ds = S.lang === 'en' ? ['Su', 'Mo', 'Tu', 'We', 'Th', 'Fr', 'Sa'] : ['日', '一', '二', '三', '四', '五', '六'], o = [];
    for (let i = 0; i < 7; i++) if (m & (1 << i)) o.push(ds[i]);
    return o.length ? o.join(S.lang === 'en' ? ',' : '、') : L('无', 'None');
  }
  function renderTasks(data) {
    S.tOk = 1; S.tasks = data;
    const pl = (data && data.period) || [], cl = (data && data.cond) || [], delT = esc(L('删除', 'Delete'));
    const row = (kind, id, en, a, b) => `<div class="titem"><div class="titem-m"><div>${a}</div><div class="sub">${b}</div></div><div class="row"><input class="sw" type="checkbox" data-tt="${kind}" data-id="${esc(id)}" ${en ? 'checked' : ''}><button class="icon-btn" type="button" title="${delT}" data-td="${kind}" data-id="${esc(id)}"><svg class="ic"><use href="#i-trash"/></svg></button></div></div>`;
    $('list-period').innerHTML = !pl.length ? `<div class="empty">${esc(L('暂无定时任务', 'No scheduled tasks'))}</div>` : pl.map((t) => {
      const per = t.taskType === 'period', lbl = per ? L('时段', 'Window') : (t.taskType === 'on' ? L('开机', 'ON') : L('关机', 'OFF'));
      const tm = `${p2(t.startHour)}:${p2(t.startMinute)}` + (per ? `–${p2(t.endHour)}:${p2(t.endMinute)}` : '');
      const rt = t.repeat === 'weekly' ? fmtDays(t.weekDays || 0) : (t.repeat === 'once' ? L('仅一次', 'Once') : L('每天', 'Daily'));
      return row('period', t.id, t.enabled, `<span class="badge b-dim">${esc(lbl)}</span> <b class="mono">${esc(tm)}</b>`, esc(rt));
    }).join('');
    $('list-cond').innerHTML = !cl.length ? `<div class="empty">${esc(L('暂无条件任务', 'No conditional tasks'))}</div>` : cl.map((t) => {
      const src = t.target === 'in' ? L('交流输入', 'AC In') : L('直流输出', 'DC Out'), cur = t.metric === 'current', op = t.op === 'gt' ? '&gt;' : '&lt;';
      return row('cond', t.id, t.enabled, `<b>${esc(src)} ${esc(cur ? L('电流', 'Current') : L('功率', 'Power'))} ${op} <span class="mono">${esc(t.value)}${cur ? 'A' : 'W'}</span></b>`, esc(L(`持续 ${t.minutes} 分钟自动关机`, `Auto-Off after ${t.minutes}m`)));
    }).join('');
    qsa('[data-tt]').forEach((sw) => { sw.onchange = () => run(async () => { try { await post('/api/tasks', { type: sw.dataset.tt, id: Number(sw.dataset.id), enabled: sw.checked }); toast(L('已更新', 'Updated')); } catch (e) { loadTasks(); throw e; } }); });
    qsa('[data-td]').forEach((b) => { b.onclick = () => run(async () => { await api(`/api/tasks?id=${encodeURIComponent(b.dataset.id)}&type=${encodeURIComponent(b.dataset.td)}`, { method: 'DELETE' }); toast(L('已删除', 'Deleted')); loadTasks(); }); });
  }
  const loadTasks = (n = 0) => once('tB', '/api/tasks', renderTasks, n);
  function initTasks() {
    const f = $('t-fan');
    drag(f, 'fD');
    f.oninput = (e) => { S.fDir = 1; txt('t-fan-v', `${e.target.value}%`); };
    $('btn-fan-set').onclick = () => run(async () => { const pct = intv('t-fan', 0, 100); await post('/api/fan', { pct }); S.fDir = 0; toast(L(`风扇 ${pct}%`, `Fan ${pct}%`)); });
    const syncP = () => { hide('pt-et-w', $('pt-type').value !== 'period'); hide('pt-wd-w', $('pt-rep').value !== 'weekly'); };
    $('pt-type').onchange = $('pt-rep').onchange = syncP; syncP();
    onSub('f-period', () => run(async () => {
      const [sh, sm] = ($('pt-st').value || '08:00').split(':').map(Number), [eh, em] = ($('pt-et').value || '22:00').split(':').map(Number), repeat = $('pt-rep').value;
      let weekDays = 0;
      if (repeat === 'weekly') { qsa('#pt-wd-w input:checked').forEach((c) => { weekDays |= parseInt(c.value, 10); }); if (!weekDays) { toast(L('至少选一天', 'Pick ≥1 day'), 1); return; } }
      await post('/api/tasks', { type: 'period', taskType: $('pt-type').value, startHour: sh || 0, startMinute: sm || 0, endHour: eh || 0, endMinute: em || 0, repeat, weekDays, enabled: true });
      toast(L('已添加', 'Added')); loadTasks();
    }));
    onSub('f-cond', () => run(async () => {
      await post('/api/tasks', { type: 'cond', target: $('ct-src').value, metric: $('ct-met').value, op: $('ct-op').value, value: parseFloat($('ct-val').value) || 0, minutes: intv('ct-min', 1, 1440), enabled: true });
      toast(L('已添加', 'Added')); loadTasks();
    }));
  }

  /* ---------- System & Weak-WiFi Resumable Chunked Web OTA ---------- */
  const loadInfo = (n = 0) => once('iB', '/api/info', (d) => {
    S.iOk = 1;
    setK([['i-mfr', d.mfrId || '--'], ['i-mod', d.mfrModel || '--'], ['i-rev', d.mfrRev || '--'], ['i-loc', d.mfrLoc || '--'], ['i-dat', d.mfrDate || '--'], ['i-ser', d.mfrSerial || '--']], 'textContent');
    renderSys(d);
  }, n);
  function renderOtaRes(s) {
    S.otaS = s;
    const show = s && s.active && Number(s.received) > 0 && Number(s.size) > 0 && !S.ota.run;
    hide('ota-resume', !show);
    if (show) {
      const p = M.min(99, M.round((s.received * 100) / s.size));
      txt('ota-res-txt', L(`检测到未完成的固件断点续传: ${p}% (${kb(s.received)}/${kb(s.size)} KB) — 选择同一固件文件将自动续传`, `Unfinished OTA: ${p}% (${kb(s.received)}/${kb(s.size)} KB) — select same .bin to resume`));
    }
  }
  async function checkOta() { try { renderOtaRes(await api('/api/ota/status')); } catch { renderOtaRes(null); } }
  const otaWait = (ms) => new Promise((r) => {
    const t = ms > 0 ? setTimeout(() => { S.ota.wake = null; r(); }, ms) : 0;
    S.ota.wake = () => { if (t) clearTimeout(t); S.ota.wake = null; r(); };
  });

  function initSys() {
    $('btn-ota-clear').onclick = () => run(async () => { await post('/api/ota/abort'); renderOtaRes(null); toast(L('已清除断点', 'Cleared')); });
    $('btn-ota-pause').onclick = () => {
      if (!S.ota.run) return;
      S.ota.pause = !S.ota.pause;
      txt('btn-ota-pause', S.ota.pause ? L('继续', 'Resume') : L('暂停', 'Pause'));
      if (S.ota.pause) txt('ota-st', L('已暂停', 'Paused'));
      if (S.ota.wake) S.ota.wake();
    };
    $('btn-ota-abort').onclick = async () => {
      if (!S.ota.run) return;
      S.ota.abort = 1; S.ota.pause = 0;
      if (S.ota.ac) { try { S.ota.ac.abort(); } catch {} }
      if (S.ota.wake) S.ota.wake();
      try { await post('/api/ota/abort'); } catch {}
    };

    $('btn-ota').onclick = async () => {
      const fi = $('ota-file'), file = fi.files && fi.files[0];
      if (!file) { toast(L('请选择 .bin', 'Select .bin'), 1); return; }
      if (file.size < 4096) { toast(L('文件 < 4KB', 'File < 4KB'), 1); return; }
      if (!file.name.toLowerCase().endsWith('.bin') && !await ask(L('非 .bin 文件', 'Non-.bin'), file.name, L('上传', 'Upload'), 1)) return;
      const bytes = new Uint8Array(await file.arrayBuffer());
      if (bytes[0] !== 0xe9) { toast(L('无效固件 (非 0xE9)', 'Invalid .bin (!=0xE9)'), 1); return; }
      if (!await ask(L('确认 OTA 升级？', 'Flash OTA?'), `${file.name} (${(file.size / 1024).toFixed(1)} KB)`, L('开始升级', 'Flash'))) return;

      const btn = $('btn-ota'), bar = $('ota-bar'), len = bytes.length, totK = kb(len), pct = (x) => M.round((x * 100) / len);
      const o = S.ota = { run: 1, pause: 0, abort: 0, ac: null, wake: null };
      closeSSE(); stopPoll();
      btn.disabled = fi.disabled = true;
      hide('ota-resume', 1); hide('ota-prog', 0); hide('ota-ctl', 0);
      txt('btn-ota-pause', L('暂停', 'Pause')); txt('ota-pct', '0%'); bar.style.width = '0%'; txt('ota-meta', `0 / ${totK} KB · -- KB/s`);

      const doneUI = (keep) => { o.run = o.pause = 0; o.ac = o.wake = null; btn.disabled = fi.disabled = false; hide('ota-ctl', 1); if (!keep) hide('ota-prog', 1); if (!D.hidden) { S.retry = 2000; connectSSE(); } };
      const fatalErr = (m) => { const er = new Error(m); er.fatal = 1; return er; };
      const prog = (off, spd) => { const p = M.min(100, M.floor((off * 100) / len)); txt('ota-pct', `${p}%`); bar.style.width = `${p}%`; txt('ota-meta', `${kb(off)} / ${totK} KB · ${spd > 0 ? spd.toFixed(1) : '--'} KB/s`); };

      try {
        txt('ota-st', L('正在计算 SHA-256...', 'Computing SHA-256...'));
        await new Promise((r) => setTimeout(r, 20));
        const sha = sha256Hex(bytes), rssi = S.tel && S.tel.wifi && S.tel.wifi.sta ? Number(S.tel.wifi.rssi) : NaN;
        const want = (fin(rssi) && rssi < -78) ? 8192 : 16384;
        const beg = await post('/api/ota/begin', { size: len, sha256: sha, chunkSize: want }, 12000);
        let off = clamp(Number(beg.received) || 0, 0, len);
        const cs = clamp(Number(beg.chunkSize) || want, 4096, 32768), tStart = Date.now(), bk = [1000, 2000, 4000, 6000];
        if (beg.resumed && off > 0) toast(L(`从 ${pct(off)}% 续传`, `Resuming ${pct(off)}%`));
        let sent = 0, ema = 0, rs = 0; prog(off, 0);

        while (off < len) {
          if (o.abort) break;
          if (o.pause) { txt('ota-st', L('已暂停', 'Paused')); await otaWait(0); continue; }
          const end = M.min(len, off + cs), ch = bytes.subarray(off, end), crc = crc32Hex(ch);
          let okC = 0, syn = 0, lErr = '';
          for (let a = 0; a <= 8; a++) {
            if (o.abort || o.pause) break;
            if (a > 0) { txt('ota-st', L(`弱网重试 ${a}/8...`, `Retry ${a}/8...`)); await otaWait(bk[M.min(a - 1, 3)]); if (o.abort || o.pause) break; }
            else txt('ota-st', L(`上传中 (${cs >> 10} KB/块)...`, `Uploading (${cs >> 10}KB)...`));
            const t0 = Date.now();
            try {
              const r = await req(`/api/ota/chunk?offset=${off}&crc32=${crc}`, { method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body: ch }, 12000, 1);
              if (r.ok) {
                if (!r.d.duplicate) { const inst = (ch.length / 1024) / M.max(0.02, (Date.now() - t0) / 1000); ema = ema > 0 ? ema * 0.7 + inst * 0.3 : inst; sent += ch.length; }
                off = fin(r.d.received) ? +r.d.received : end; rs = 0;
                prog(off, ema || (sent / 1024 / M.max(0.1, (Date.now() - tStart) / 1000))); okC = 1; break;
              }
              if (r.status === 409 && fin(r.d.expected)) { off = clamp(+r.d.expected, 0, len); prog(off, ema); syn = 1; if (++rs > 8) throw fatalErr('Resync'); break; }
              if (r.status === 401 || r.status === 403 || (r.status === 400 && r.d.error && !/crc/i.test(r.d.error))) throw fatalErr(r.d.error || `HTTP ${r.status}`);
              lErr = r.d.error || r.d.message || `HTTP ${r.status}`;
            } catch (e) {
              if (o.abort) break;
              if (e && e.fatal) throw e;
              lErr = (e && e.name === 'AbortError') ? 'Timeout' : (e ? e.message : 'Network');
            }
          }
          if (o.abort) break;
          if (o.pause || syn) continue;
          if (!okC) {
            txt('ota-st', L(`弱网中断，断点已保留 (${pct(off)}%)`, `Saved (${pct(off)}%)`) + (lErr ? ` [${lErr}]` : ''));
            toast(lErr || 'Network', 1); doneUI(1); checkOta(); return;
          }
        }
        if (o.abort) { doneUI(0); renderOtaRes(null); toast(L('已取消 OTA', 'OTA aborted')); return; }
        hide('ota-ctl', 1); txt('ota-pct', '100%'); bar.style.width = '100%';
        txt('ota-st', L('正在校验 Flash SHA-256...', 'Verifying Flash SHA-256...'));
        await post('/api/ota/finish', {}, 25000);
        const doneMsg = L('校验通过，设备重启中...', 'Verified! Rebooting...');
        txt('ota-st', doneMsg); toast(doneMsg);
        o.run = 0; setTimeout(() => location.reload(), 10000);
      } catch (e) { txt('ota-st', L('OTA 失败: ', 'OTA failed: ') + e.message); toast(e.message, 1); doneUI(1); checkOta(); }
    };

    $('btn-reboot').onclick = () => run(async () => {
      if (!await ask(L('重启设备？', 'Reboot?'), L('控制器将重启。', 'Controller will restart.'), L('重启', 'Reboot'))) return;
      await post('/api/reboot'); toast(L('重启中...', 'Rebooting...'));
    });
    $('btn-freset').onclick = () => run(async () => {
      if (!await ask(L('恢复出厂设置？', 'Factory Reset?'), L('清空全部配置与电量。', 'Erase all settings & kWh.'), L('继续', 'Continue'), 1)) return;
      if (!await ask(L('确认清空？', 'Confirm Reset'), L('不可撤销，重启进 SoftAP。', 'Reboots to SoftAP.'), L('清空重启', 'Erase'), 1, 'RESET')) return;
      await post('/api/factory-reset'); toast(L('正在恢复出厂...', 'Resetting...'));
    });
  }

  initTheme(); initLang(); initTabs(); initDash(); initForms(); initTasks(); initSys(); connectSSE();
})();
