(() => {
  'use strict';

  const D = document, M = Math, $ = (id) => D.getElementById(id), qsa = (s, r = D) => Array.from(r.querySelectorAll(s));
  const txt = (id, s) => { $(id).textContent = s; }, cls = (id, c) => { $(id).className = c; };
  const bdg = (id, s, b) => { txt(id, s); cls(id, 'badge b-' + b); };
  const hide = (id, on) => $(id).classList.toggle('hide', !!on);
  const V = (id) => $(id).value.trim(), C = (id) => $(id).checked, fin = (v) => Number.isFinite(+v), isA = Array.isArray;
  const clamp = (v, a, b) => M.max(a, M.min(b, v));
  const pi = (v) => parseInt(v, 10) || 0, pf = (v) => parseFloat(v) || 0;
  const intv = (id, a = 0, b = 1e9) => clamp(pi($(id).value), a, b);
  const fltv = (id, a = 0, b = 1e9) => clamp(pf($(id).value), a, b);
  const num = (v, d = 1) => fin(v) ? (+v).toFixed(d) : '--';
  const str = (s) => String(s ?? '');
  const esc = (s) => str(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
  const wait = (ms) => new Promise((r) => setTimeout(r, ms));

  const S = {
    lang: 'zh', tab: 'dash', lm: 'dim', lk: 0, host: '', tel: null, cfg: null, tasks: null, logs: null, crash: null, otaS: null, scan: null,
    cOk: 0, cB: 0, tOk: 0, tB: 0, iOk: 0, iB: 0, lOk: 0, lB: 0, crOk: 0, crB: 0, conOk: 0, conB: 0, conCur: -1, conText: '', conT: 0, conGen: 0, conAc: null,
    oD: 0, fD: 0, fDir: 0,
    es: null, retry: 2000, sT: 0, pT: 0, pB: 0, lastAt: 0, tt: 0, dT: 0,
    ota: { run: 0, pause: 0, abort: 0, ac: null, wake: null },
  };

  /* ---------- i18n (Default: Simplified Chinese 'zh') ---------- */
  const L = (z, e) => S.lang === 'en' ? e : z;
  const LINK_L = [['连接中', 'Connecting'], ['实时', 'Live'], ['轮询', 'Poll'], ['离线', 'Offline']];
  const EVT_T = {
    BOOT: '启动|BOOT|dim', POWER_ON: '开机|ON|ok', POWER_OFF: '关机|OFF|dim',
    SAFETY_TRIP: '跳闸|TRIP|err', SAFETY_UNLATCH: '解锁|UNLATCH|ok',
    FAULT: '故障|FAULT|err', MESH_ROAM: '漫游|ROAM|warn', OTA: 'OTA|OTA|warn',
  };
  const EVT_S = {
    Button: '按键', Schedule: '定时', Countdown: '倒计时', ArmCutoff: 'Arm断电',
    ACAuto: '来电', Boot: '启动', FanStall: '风扇停转', System: '系统',
  };

  function syncIdentity(host, fw) {
    const h = str(host || S.host).trim();
    if (h) S.host = h;
    txt('b-host', S.host || 'MYNOVA');
    if (fw) txt('b-fw', `v${fw}`);
    D.title = S.host ? `${S.host} · ${L('智能电源', 'SmartPower')}` : L('MYNOVA 智能电源', 'MYNOVA SmartPower');
  }

  function applyLang() {
    const en = S.lang === 'en';
    D.documentElement.lang = en ? 'en' : 'zh-CN';
    syncIdentity(S.host);
    qsa('[data-i18n]').forEach((el) => {
      if (el.dataset.z === undefined) el.dataset.z = el.textContent;
      el.textContent = en ? el.dataset.i18n : el.dataset.z;
    });
    $('in-cd-min').placeholder = L('分钟', 'Min');
    $('b-rssi').title = L('WiFi 信号', 'RSSI');
    $('btn-lang').title = L('切换中英文', 'ZH/EN');
    $('btn-theme').title = L('切换主题', 'Theme');
    setLink(S.lm, S.lk);
    txt('btn-ota-pause', S.ota.pause ? L('继续', 'Resume') : L('暂停', 'Pause'));
    if (S.tel) renderTel(S.tel);
    else {
      renderClock(0, ''); renderArm('off', 0);
      setT([
        ['d-pstate', L('待机', 'STANDBY')], ['d-run', L('运行 00:00:00', 'Run 00:00:00')],
        ['btn-pwr-lbl', L('开启电源', 'Turn ON')], ['d-oled-st', L('亮屏', 'ACTIVE')],
        ['n-sta-st', L('未连接', 'Disconnected')], ['n-mqtt-st', L('已禁用', 'Disabled')],
      ]);
    }
    setPassHints(S.cfg || {});
    if (S.tasks) renderTasks(S.tasks);
    if (S.logs) renderLog(S.logs);
    if (S.crash) renderCrash(S.crash);
    if (!S.conOk) txt('con-box', L('点击“刷新”读取设备运行日志...', 'Click Refresh to load device console log...'));
    else if (!S.conText) txt('con-box', L('(暂无运行日志)', '(No console output yet)'));
    if (S.scan) renderScan(S.scan.nets, S.scan.scanning);
    renderOtaRes(S.otaS);
  }

  const ls = (k, v) => { try { return v === undefined ? localStorage.getItem('mynova_' + k) : localStorage.setItem('mynova_' + k, v); } catch {} };
  const setK = (arr, k) => arr.forEach(([id, v]) => { $(id)[k] = v; });
  const setT = (arr) => setK(arr, 'textContent');

  function initLang() {
    const v = ls('lang');
    if (v === 'en' || v === 'zh') S.lang = v;
    applyLang();
    $('btn-lang').onclick = () => { S.lang = S.lang === 'zh' ? 'en' : 'zh'; ls('lang', S.lang); applyLang(); };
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
      if (n < 8) SH[n] = ((M.sqrt(p) % 1) * 4294967296) >>> 0;
      SK[n++] = ((M.cbrt(p) % 1) * 4294967296) >>> 0;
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
  const p2 = (n) => str(n ?? 0).padStart(2, '0');
  const fmtDur = (s) => {
    s = M.max(0, M.floor(+s || 0));
    const d = M.floor(s / 86400);
    return (d ? `${d}d ` : '') + `${p2(M.floor((s % 86400) / 3600))}:${p2(M.floor((s % 3600) / 60))}:${p2(s % 60)}`;
  };
  function toast(msg, err = 0, ms = 0) {
    txt('toast', msg); cls('toast', 'toast' + (err ? ' err' : ''));
    clearTimeout(S.tt); S.tt = setTimeout(() => hide('toast', 1), ms || (err ? 4200 : 2400));
  }
  const run = (fn) => Promise.resolve().then(fn).catch((e) => toast(e.message, 1));
  function ask(title, body, okText, danger = 0, match = '') {
    return new Promise((res) => {
      const m = $('modal'), inp = $('m-in'), ok = $('m-yes'), no = $('m-no');
      txt('m-title', title); txt('m-body', body);
      ok.textContent = okText || L('确认', 'Confirm');
      ok.className = 'btn ' + (danger ? 'btn-err' : 'btn-pri');
      inp.value = ''; hide('m-in-w', !match);
      if (match) inp.placeholder = L(`输入 ${match}`, `Type ${match}`);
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
  async function api(url, opts, ms, trackOta = 0) {
    const r = await req(url, opts, ms, trackOta);
    if (!r.ok) throw new Error(r.d.error || r.d.message || `HTTP ${r.status}`);
    return r.d;
  }
  const post = (u, b = {}, ms, tr = 0) => api(u, { method: 'POST', body: b }, ms, tr);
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
        S.tab = k;
        qsa('.tab').forEach((x) => x.classList.toggle('on', x === b));
        qsa('.pane').forEach((p) => p.classList.toggle('on', p.id === `p-${k}`));
        if ((k === 'disp' || k === 'net' || k === 'tasks') && !S.cOk) loadCfg();
        if (k === 'tasks') { S.fDir = 0; if (!S.tOk) loadTasks(); }
        if (k === 'sys') { if (!S.iOk) loadInfo(); if (!S.lOk) loadLog(); loadConsole(S.conOk ? 0 : 1); if (!S.crOk) loadCrash(); if (!S.ota.run) checkOta(); }
        syncConTimer();
      };
    });
    qsa('[data-reload]').forEach((b) => { b.onclick = () => { const k = b.dataset.reload; (k === 'cfg' ? loadCfg : k === 'tasks' ? loadTasks : loadInfo)(1); }; });
  }

  /* ---------- Telemetry & Clock ---------- */
  function setLink(m, i) { S.lm = m; S.lk = i; cls('b-link', 'pill pill-' + m); txt('s-link', L(...LINK_L[i])); }
  function renderSys(y) {
    if (y.fw) { txt('i-fw', y.fw); syncIdentity(y.hostname, y.fw); }
    else if (y.hostname) syncIdentity(y.hostname);
    if (y.flashMb) txt('i-fl', `${y.flashMb} MB`);
    if (fin(y.heap)) txt('i-hp', `${M.round(+y.heap / 1024)} KB`);
    if (y.ip) txt('i-wi', `${y.ip}${fin(y.rssi) && +y.rssi < 0 ? ` (${y.rssi} dBm)` : ''}`);
    if (fin(y.uptime)) txt('i-up', fmtDur(y.uptime));
    if (y.resetReason) txt('i-rr', y.resetReason);
    if ('hasRescue' in y) { const hr = !!y.hasRescue; hide('btn-rescue', !hr); $('btn-rescue').disabled = !hr; }
  }
  function renderClock(sync, s) {
    const t = str(s).trim(), ok = !!sync && !!t, v = ok ? t : L('未同步', 'Unsynced');
    txt('t-clock', v); txt('n-clock', v);
    bdg('t-sync-st', ok ? L('已同步', 'Synced') : L('未同步', 'Unsynced'), ok ? 'ok' : 'warn');
  }
  function renderArm(st, rem) {
    const s = str(st || 'off').toLowerCase(), r = M.max(0, M.floor(+rem || 0));
    const m = { off: [L('未激活', 'Off'), 'dim'], idle: [L('待机等待', 'Idle'), 'dim'], armed: [L('已武装', 'Armed'), 'ok'], counting: [L(`倒计时 ${r}s`, `${r}s`), 'warn'] };
    const [lb, c] = m[s] || m.off;
    bdg('d-arm-st', lb, c); bdg('t-arm-st', lb, c);
  }

  function renderTel(t) {
    if (!t || typeof t !== 'object') return;
    S.tel = t; S.lastAt = Date.now();
    const onl = t.online !== false, pwr = !!t.powerOn, sl = !!t.safetyLatched;
    hide('al-off', onl); hide('al-latch', !sl);
    if (sl) txt('d-latch-txt', `${str(t.safetyTripReason).trim() || L('软保护跳闸', 'Tripped')} — ${L('需解锁后才可开机', 'Unlatch to turn ON')}`);
    const fw = +t.faultWord || 0, ft = str(t.faultText).trim(), hf = fw !== 0 || (!!ft && ft !== 'OK');
    hide('al-fault', !hf);
    if (hf) {
      const hx = '0x' + fw.toString(16).toUpperCase().padStart(4, '0');
      txt('d-fault-txt', ft ? `${hx} — ${ft}` : `STATUS_WORD ${hx}`);
    }
    bdg('d-pstate', sl ? L('安全锁存', 'LATCHED') : (!onl ? L('离线', 'OFFLINE') : (pwr ? L('已开机', 'ON') : L('待机', 'STANDBY'))), sl ? 'err' : (!onl ? 'warn' : (pwr ? 'ok' : 'dim')));
    txt('d-run', L('运行 ', 'Run ') + fmtDur(t.runSec));
    $('btn-pwr').classList.toggle('on', pwr);
    txt('btn-pwr-lbl', pwr ? L('关闭电源', 'Turn OFF') : L('开启电源', 'Turn ON'));

    const cd = +t.countdownSec || 0;
    hide('d-cd-bar', cd <= 0); if (cd > 0) txt('d-cd-val', fmtDur(cd));

    const ki = num(t.kwhIn, 3), ko = num(t.kwhOut, 3), eff = clamp(+t.eff || 0, 0, 100);
    const rp = +t.ratedPowerW || 0, lp = rp > 0 ? clamp(((+t.wout || 0) * 100) / rp, 0, 100) : 0;
    const pr = S.cfg && fin(S.cfg.electricityPrice) ? +S.cfg.electricityPrice : 0;
    const sc = fin(t.sessionCost) ? (+t.sessionCost).toFixed(2) : (((+t.sessionWh || 0) / 1000) * pr).toFixed(2);
    const tc = fin(t.totalCost) ? (+t.totalCost).toFixed(2) : ((+t.kwhIn || 0) * pr).toFixed(2);
    setT([
      ['d-win', num(t.win)], ['d-vin', `${num(t.vin)} V`], ['d-iin', `${num(t.iin, 2)} A`],
      ['d-wout', num(t.wout)], ['d-vout', `${num(t.vout, 2)} V`], ['d-iout', `${num(t.iout, 2)} A`],
      ['d-kwh-in', `${ki} kWh`], ['d-kwh-out', `${ko} kWh`], ['d-kwh-i2', ki], ['d-kwh-o2', ko],
      ['d-eff', num(eff)], ['d-rpm', `${M.round(+t.fanRpm || 0)} RPM`],
      ['d-rated', rp > 0 ? `${rp}W${fin(t.ratedCurrentA) && +t.ratedCurrentA > 0 ? `/${num(t.ratedCurrentA, 0)}A` : ''}` : '-- W'],
      ['t-rated-auto', rp > 0 ? L(`识别 ${rp}W`, `Auto ${rp}W`) : '-- W'],
      ['d-load-pct', rp > 0 ? `${lp.toFixed(1)}%` : '--%'],
      ['d-swh', num(t.sessionWh, 1)], ['d-sah', num(t.sessionAh, 2)],
      ['d-pkw', `${num(t.peakW, 1)}W`], ['d-pka', `${num(t.peakA, 2)}A`],
      ['d-maxt', fin(t.maxTempC) && +t.maxTempC > 0 ? `${(+t.maxTempC).toFixed(1)}°C` : '--°C'],
      ['d-cost', sc], ['d-tcost', L(`总 ${tc}`, `Tot ${tc}`)],
    ]);
    $('d-eff-bar').style.width = `${eff}%`;
    $('d-load-bar').style.width = `${lp}%`;
    renderArm(t.armState, t.armCutoffRemainSec);

    const ts = isA(t.temp) ? t.temp : [];
    for (let i = 0; i < 3; i++) {
      const v = ts[i], f = fin(v);
      txt(`d-t${i}`, f ? `${(+v).toFixed(1)}°C` : '--°C');
      cls(`d-t${i}`, 'mono' + (f ? (+v >= 75 ? ' t-crit' : +v >= 60 ? ' t-hot' : '') : ''));
    }
    const fv = (+t.appliedFanPct > 0) ? +t.appliedFanPct : ((+t.fanPct > 0) ? +t.fanPct : 0);
    const fp = clamp(M.round(fv), 0, 100);
    txt('d-fan-pct', fp > 0 ? L(`风扇 ${fp}%`, `Fan ${fp}%`) : L('风扇 自动', 'Fan Auto'));
    if (!S.cOk && !S.fD && !S.fDir) { $('t-fan').value = fp; txt('t-fan-v', `${fp}%`); }

    renderClock(t.timeSynced, t.timeStr);

    const { display: dp, wifi: w, mqtt: m, sys: y } = t;
    if (dp) {
      const ds = str(dp.state || (dp.on ? 'ACTIVE' : 'SLEEP')).toUpperCase();
      const dm = { ACTIVE: L('亮屏', 'ACTIVE'), DIM: L('变暗', 'DIM'), SCREENSAVER: L('屏保', 'SCREENSAVER'), SLEEP: L('息屏', 'SLEEP') };
      bdg('d-oled-st', dm[ds] || ds, ds === 'ACTIVE' ? 'ok' : ds === 'DIM' ? 'warn' : 'dim');
      $('q-oled-on').checked = !!dp.on;
      if (!S.oD && fin(dp.brightness)) { const bv = M.round(+dp.brightness); $('q-oled-br').value = bv; txt('q-oled-bv', `${bv}%`); }
    }
    if (w) {
      if (w.hostname) syncIdentity(w.hostname);
      const r = +w.rssi, hr = fin(r) && r < 0;
      if (w.sta) {
        txt('s-rssi', hr ? `${r} dBm` : 'WiFi');
        cls('b-rssi', 'pill ' + (!hr ? 'pill-ok' : (r >= -67 ? 'pill-ok' : r >= -80 ? 'pill-warn' : 'pill-err')));
        bdg('n-sta-st', `${w.ssid || L('已连接', 'Connected')}${w.ip ? ' · ' + w.ip : ''}`, 'ok');
        const mi = [w.bssid, w.channel ? `Ch${w.channel}` : '', hr ? `${r} dBm` : ''].filter(Boolean).join(' · ');
        txt('n-mesh-cur', mi); hide('n-mesh-cur', !mi);
      } else if (w.ap) {
        txt('s-rssi', L('热点', 'AP')); cls('b-rssi', 'pill pill-warn'); bdg('n-sta-st', L('热点配网模式 (AP)', 'Hotspot Mode (AP)'), 'warn'); hide('n-mesh-cur', 1);
      } else {
        txt('s-rssi', '--'); cls('b-rssi', 'pill pill-dim'); bdg('n-sta-st', L('未连接', 'Disconnected'), 'dim'); hide('n-mesh-cur', 1);
      }
      if (w.ip) txt('i-wi', `${w.ip}${hr ? ` (${r} dBm${w.channel ? ` · Ch${w.channel}` : ''})` : ''}`);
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
      es.onerror = () => { closeSSE(); startPoll(); const w = S.retry; S.retry = M.min(15000, M.round(w * 1.8)); S.sT = setTimeout(connectSSE, w); };
    } catch { startPoll(); }
  }
  D.addEventListener('visibilitychange', () => { if (D.hidden) { closeSSE(); stopPoll(); } else { S.retry = 2000; connectSSE(); } syncConTimer(); });
  setInterval(() => { if (!D.hidden && !S.ota.run && S.es && S.lastAt && Date.now() - S.lastAt > 15000) { closeSSE(); startPoll(); S.sT = setTimeout(connectSSE, S.retry); } }, 5000);

  /* ---------- Dashboard ---------- */
  function initDash() {
    $('btn-unlatch').onclick = () => run(async () => { await post('/api/safety/unlatch'); toast(L('已解除锁存', 'Unlatched')); });
    $('btn-pwr').onclick = () => run(async () => {
      const n = !(S.tel && S.tel.powerOn);
      if (n && S.tel && S.tel.safetyLatched) { toast(L('请先解除安全锁存', 'Unlatch first'), 1); return; }
      if (!await ask(n ? L('开启电源？', 'Power ON?') : L('关闭电源？', 'Power OFF?'), n ? L('开启 12V 输出？', 'Enable 12V?') : L('切断 12V 输出？', 'Cut 12V?'), n ? L('开启', 'ON') : L('关闭', 'OFF'), !n)) return;
      await post('/api/power', { on: n }); toast(n ? L('已开机', 'ON') : L('已关机', 'OFF'));
    });
    $('btn-clr-fault').onclick = () => run(async () => { await post('/api/faults/clear'); toast(L('已清除', 'Cleared')); });
    $('btn-rst-kwh').onclick = () => run(async () => {
      if (!await ask(L('清零电量？', 'Reset kWh?'), L('清空累计电量？', 'Clear kWh?'), L('清零', 'Reset'), 1)) return;
      await post('/api/energy/reset'); toast(L('已清零', 'Reset'));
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

  /* ---------- Config & Mesh ---------- */
  function setPassHints(c) {
    const w = c.wifi || {}, m = c.mqtt || {}, a = c.auth || {};
    for (const [id, has] of [['n-pass', w.hasPassword], ['n-ap-pass', w.hasApPassword], ['m-pass', m.hasPassword], ['a-pass', a.hasPassword]]) {
      const el = $(id);
      if (S.cfg) el.value = '';
      el.placeholder = has ? L('已保存 — 留空不变', 'Saved — blank') : L('留空不变', 'Blank');
    }
  }
  const syncFanUi = () => {
    const m = $('fn-mode').value, cv = m === 'curve';
    hide('fn-crv-w', !cv); hide('fn-man-w', m !== 'manual'); hide('btn-fan-set', m !== 'manual');
    qsa('#fn-crv-w input').forEach((el) => { el.disabled = !cv; });
  };
  const syncMeshUi = () => { hide('n-bl-hint', !C('n-bl-en')); };

  function applyCfg(c) {
    if (!c || typeof c !== 'object') return;
    S.cfg = c; S.cOk = 1;
    const d = c.display || {}, w = c.wifi || {}, n = c.ntp || {}, m = c.mqtt || {}, a = c.auth || {};
    const sf = c.safety || {}, ac = c.armCutoff || {}, fn = c.fan || {}, br = d.brightness ?? 65;
    const ct = isA(fn.curveT) ? fn.curveT : [35, 50, 65], cp = isA(fn.curveP) ? fn.curveP : [30, 60, 90];
    const mp = clamp(M.round(+(fn.manualPct ?? c.fanTargetPct ?? 40)), 0, 100);
    txt('c-br-v', `${br}%`);
    if (!S.fD && !S.fDir) { $('t-fan').value = mp; txt('t-fan-v', `${mp}%`); }
    setK([
      ['c-br', br], ['c-lang', d.lang === 'en' ? 'en' : 'zh'], ['c-dim', d.dimSec ?? 30], ['c-off-on', d.offOnSec ?? 180], ['c-off-stb', d.offStbSec ?? 20],
      ['c-delta', d.loadDeltaW ?? 15], ['c-ns', d.nightStart ?? 23], ['c-ne', d.nightEnd ?? 7],
      ['c-price', fin(c.electricityPrice) ? (+c.electricityPrice).toFixed(2) : '0.60'],
      ['sf-ocp', sf.ocpA ?? 0], ['sf-opp', sf.oppW ?? 0], ['sf-otp', sf.otpC ?? 75], ['sf-uvp', sf.uvpVinV ?? 0], ['sf-blk', sf.blankingSec ?? 4],
      ['arm-w', ac.armW ?? 40], ['arm-cut', ac.cutoffW ?? 15], ['arm-min', ac.holdMin ?? 5],
      ['fn-mode', str(fn.mode || 'auto').toLowerCase()], ['fn-ovr', fn.ratedPowerOverrideW ?? 0], ['fn-ka', fn.keepAliveSec ?? 4],
      ['fn-t0', ct[0] ?? 35], ['fn-t1', ct[1] ?? 50], ['fn-t2', ct[2] ?? 65],
      ['fn-p0', cp[0] ?? 30], ['fn-p1', cp[1] ?? 60], ['fn-p2', cp[2] ?? 90],
      ['n-ssid', w.ssid || ''], ['n-host', w.hostname || ''], ['n-rth', w.roamThresholdDbm ?? -75], ['n-rhys', w.roamHysteresisDb ?? 8],
      ['n-rcd', w.roamCooldownSec ?? 180], ['n-bssid', w.lockedBssid || ''],
      ['n-ip', w.ip || ''], ['n-gw', w.gateway || ''], ['n-sub', w.subnet || '255.255.255.0'],
      ['n-dns', w.dns || ''], ['n-ap-ssid', w.apSsid || ''], ['n-ap-off', w.apAutoOffSec ?? 300],
      ['n-ntp', n.server || 'pool.ntp.org'], ['n-tz', n.tzOffsetMin ?? 480],
      ['m-host', m.host || ''], ['m-port', m.port ?? 1883], ['m-user', m.user || ''], ['m-pfx', m.topicPrefix || 'mynova'],
      ['m-int', m.intervalSec ?? 5], ['a-user', a.user || 'admin'],
    ], 'value');
    setK([
      ['c-ac-on', !!c.acAutoOn], ['c-ss', d.screensaver !== false], ['c-wload', d.wakeOnLoad !== false],
      ['c-night', !!d.nightMode], ['sf-en', sf.enabled !== false], ['sf-fan', sf.fanStallCutoff !== false],
      ['sf-lat', sf.latchEnabled !== false], ['arm-en', !!ac.enabled],
      ['n-sta-en', w.staEnabled !== false], ['n-roam-en', w.roamEnabled !== false], ['n-bl-en', !!w.bssidLock],
      ['n-sip-en', !!w.staticIp], ['n-ap-en', !!w.apEnabled], ['m-en', !!m.enabled], ['m-ha', m.haDiscovery !== false], ['a-en', !!a.enabled],
    ], 'checked');
    hide('n-sip-box', !w.staticIp);
    syncFanUi(); syncMeshUi();
    const tx = $('n-txp'), tv = +(w.txPowerDbm ?? 19.5);
    let bo = tx.options[0].value, bd = 1e9;
    for (const o of tx.options) { const df = M.abs(+o.value - tv); if (df < bd) { bd = df; bo = o.value; } }
    tx.value = bo;
    if (w.hostname) syncIdentity(w.hostname);
    setPassHints(c);
  }
  const loadCfg = (n = 0) => once('cB', '/api/config', applyCfg, n);
  const saveCfg = (patch) => run(async () => { await post('/api/config', patch); toast(L('已保存', 'Saved')); loadCfg(); });
  const kb = (b) => (b / 1024).toFixed(0);
  const onSub = (id, fn) => { $(id).onsubmit = (e) => { e.preventDefault(); fn(); }; };

  function renderScan(nets, scanning) {
    S.scan = { nets, scanning };
    const box = $('wifi-list');
    hide('wifi-list', 0);
    if (!nets.length) { box.innerHTML = `<div class="empty">${esc(scanning ? L('扫描中，请重试', 'Scanning') : L('无网络', 'Empty'))}</div>`; return; }
    const lkT = esc(L('锁定此节点', 'Lock Node'));
    box.innerHTML = nets.map((n, i) => `<div class="witem" data-wi="${i}"><span><b>${esc(n.ssid || L('(隐藏)', '(hidden)'))}</b>${n.enc ? ' 🔒' : ''} <span class="mono sub">· Ch${esc(n.channel || '?')}${n.bssid ? ' · ' + esc(n.bssid) : ''} · ${esc(n.rssi)} dBm</span></span>${n.bssid ? `<button class="btn btn-xs wlock" type="button" data-wl="${i}">${lkT}</button>` : ''}</div>`).join('');
    qsa('.witem', box).forEach((el) => { el.onclick = () => { const n = nets[+el.dataset.wi]; if (n) { $('n-ssid').value = n.ssid || ''; $('n-sta-en').checked = true; toast(n.ssid || 'SSID'); } }; });
    qsa('.wlock', box).forEach((b) => {
      b.onclick = (e) => {
        e.stopPropagation();
        const n = nets[+b.dataset.wl];
        if (!n) return;
        $('n-ssid').value = n.ssid || '';
        $('n-sta-en').checked = true;
        $('n-bssid').value = str(n.bssid).toUpperCase();
        $('n-bl-en').checked = true;
        syncMeshUi();
        toast(L(`锁定 ${n.bssid}（请保存）`, `Lock ${n.bssid} (save)`));
      };
    });
  }

  function initForms() {
    $('c-br').oninput = (e) => txt('c-br-v', `${e.target.value}%`);
    onSub('f-disp', () => saveCfg({ display: { brightness: intv('c-br', 0, 100), lang: $('c-lang').value === 'en' ? 'en' : 'zh', dimSec: intv('c-dim', 0, 3600), offOnSec: intv('c-off-on', 0, 3600), offStbSec: intv('c-off-stb', 0, 3600), screensaver: C('c-ss'), wakeOnLoad: C('c-wload'), loadDeltaW: fltv('c-delta', 1, 2000) || 15, nightMode: C('c-night'), nightStart: intv('c-ns', 0, 23), nightEnd: intv('c-ne', 0, 23) } }));
    $('c-ac-on').onchange = (e) => saveCfg({ acAutoOn: e.target.checked });
    $('btn-price-save').onclick = () => saveCfg({ electricityPrice: fltv('c-price', 0, 100) });

    onSub('f-safe', () => saveCfg({ safety: { enabled: C('sf-en'), ocpA: fltv('sf-ocp', 0, 200), oppW: fltv('sf-opp', 0, 3000), otpC: fltv('sf-otp', 0, 110), uvpVinV: fltv('sf-uvp', 0, 220), fanStallCutoff: C('sf-fan'), blankingSec: intv('sf-blk', 1, 15), latchEnabled: C('sf-lat') } }));
    onSub('f-arm', () => {
      const armW = fltv('arm-w', 5, 2000), cutoffW = fltv('arm-cut', 1, 1000);
      if (cutoffW >= armW) { toast(L('回落须小于武装', 'Cutoff < Arm'), 1); return; }
      saveCfg({ armCutoff: { enabled: C('arm-en'), armW, cutoffW, holdMin: intv('arm-min', 1, 1440) } });
    });
    $('fn-mode').onchange = syncFanUi; syncFanUi();
    onSub('f-fan', () => {
      const m = $('fn-mode').value;
      const fan = { mode: m, keepAliveSec: intv('fn-ka', 0, 30), ratedPowerOverrideW: intv('fn-ovr', 0, 5000) };
      if (m === 'manual') fan.manualPct = intv('t-fan', 0, 100);
      if (m === 'curve') {
        const t0 = intv('fn-t0', 20, 93), t1 = intv('fn-t1', 20, 94), t2 = intv('fn-t2', 20, 95);
        if (!(t0 < t1 && t1 < t2)) { toast(L('须满足 T1 < T2 < T3', 'Need T1<T2<T3'), 1); return; }
        fan.curveT = [t0, t1, t2];
        fan.curveP = [intv('fn-p0', 0, 100), intv('fn-p1', 0, 100), intv('fn-p2', 0, 100)];
      }
      S.fDir = 0;
      saveCfg({ fan });
    });

    $('n-sip-en').onchange = (e) => hide('n-sip-box', !e.target.checked);
    $('n-bl-en').onchange = syncMeshUi;
    onSub('f-sta', () => {
      const bl = C('n-bl-en'), bssid = V('n-bssid').toUpperCase(), ssid = V('n-ssid');
      if (bl && !/^([0-9A-F]{2}:){5}[0-9A-F]{2}$/.test(bssid)) { toast(L('MAC 格式无效', 'Invalid MAC'), 1); return; }
      let staEn = C('n-sta-en');
      if (!staEn && ssid && !(S.cfg && S.cfg.wifi && S.cfg.wifi.ssid)) { staEn = true; $('n-sta-en').checked = true; }
      const wifi = { staEnabled: staEn, ssid, hostname: V('n-host'), txPowerDbm: pf($('n-txp').value) || 19.5, roamEnabled: C('n-roam-en'), roamThresholdDbm: intv('n-rth', -90, -50), roamHysteresisDb: intv('n-rhys', 3, 25), roamCooldownSec: intv('n-rcd', 30, 3600), bssidLock: bl, lockedBssid: bl ? bssid : '', staticIp: C('n-sip-en'), ip: V('n-ip'), gateway: V('n-gw'), subnet: V('n-sub'), dns: V('n-dns') };
      if ($('n-pass').value) wifi.password = $('n-pass').value;
      saveCfg({ wifi });
    });
    onSub('f-ap', () => {
      const pw = $('n-ap-pass').value;
      if (pw.length > 0 && pw.length < 8) { toast(L('密码 ≥8 位', 'Pass ≥8 chars'), 1); return; }
      const wifi = { apEnabled: C('n-ap-en'), apSsid: V('n-ap-ssid'), apAutoOffSec: intv('n-ap-off', 0, 3600) };
      if (pw) wifi.apPassword = pw;
      saveCfg({ wifi });
    });
    qsa('[data-tz]').forEach((b) => { b.onclick = () => { $('n-tz').value = b.dataset.tz; }; });
    onSub('f-ntp', () => saveCfg({ ntp: { server: V('n-ntp') || 'pool.ntp.org', tzOffsetMin: pi($('n-tz').value) } }));
    qsa('[data-sync-time]').forEach((btn) => {
      btn.onclick = () => run(async () => {
        const all = qsa('[data-sync-time]'); all.forEach((b) => { b.disabled = true; });
        try {
          const r = await post('/api/time/sync', {}, 10000);
          if ('timeSynced' in r || 'timeStr' in r) renderClock(r.timeSynced, r.timeStr);
          toast(r.timeSynced && r.timeStr ? `${L('已同步: ', 'Synced: ')}${r.timeStr}` : L('已请求校时', 'Requested'));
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
      const btn = $('btn-scan');
      btn.disabled = true; btn.textContent = L('扫描中...', 'Scanning...');
      try {
        let r = await api('/api/wifi/scan', {}, 12000);
        for (let i = 0; i < 4 && r.scanning; i++) { await wait(1200); r = await api('/api/wifi/scan', {}, 12000); }
        const nets = (isA(r) ? r : (r.networks || [])).slice().sort((a, b) => (b.rssi || -99) - (a.rssi || -99));
        renderScan(nets, !!r.scanning);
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
      return row('cond', t.id, t.enabled, `<b>${esc(src)} ${esc(cur ? L('电流', 'Current') : L('功率', 'Power'))} ${op} <span class="mono">${esc(t.value)}${cur ? 'A' : 'W'}</span></b>`, esc(L(`持续 ${t.minutes} 分钟自动关机`, `Auto-Off ${t.minutes}m`)));
    }).join('');
    qsa('[data-tt]').forEach((sw) => { sw.onchange = () => run(async () => { try { await post('/api/tasks', { type: sw.dataset.tt, id: +sw.dataset.id, enabled: sw.checked }); toast(L('已更新', 'Updated')); } catch (e) { loadTasks(); throw e; } }); });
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
      if (repeat === 'weekly') { qsa('#pt-wd-w input:checked').forEach((c) => { weekDays |= pi(c.value); }); if (!weekDays) { toast(L('至少选一天', 'Pick ≥1 day'), 1); return; } }
      await post('/api/tasks', { type: 'period', taskType: $('pt-type').value, startHour: sh || 0, startMinute: sm || 0, endHour: eh || 0, endMinute: em || 0, repeat, weekDays, enabled: true });
      toast(L('已添加', 'Added')); loadTasks();
    }));
    onSub('f-cond', () => run(async () => {
      await post('/api/tasks', { type: 'cond', target: $('ct-src').value, metric: $('ct-met').value, op: $('ct-op').value, value: pf($('ct-val').value), minutes: intv('ct-min', 1, 1440), enabled: true });
      toast(L('已添加', 'Added')); loadTasks();
    }));
  }

  /* ---------- Event Log, Backup & Resumable Web OTA ---------- */
  function renderLog(d) {
    S.lOk = 1; S.logs = d;
    const list = (d && isA(d.entries)) ? d.entries : [];
    $('log-list').innerHTML = !list.length ? `<div class="empty">${esc(L('暂无事件日志', 'No logs'))}</div>` : list.map((e) => {
      const tk = str(e.type).toUpperCase(), [zh, en, bc] = EVT_T[tk] ? EVT_T[tk].split('|') : [tk, tk, 'dim'];
      const s0 = e.source || 'System', src = S.lang === 'en' ? s0 : (EVT_S[s0] || s0.replace(/^Soft/, '软'));
      const ts = str(e.timeStr).trim(), tm = ts || (L('运行 ', 'Up ') + fmtDur(e.uptimeSec));
      return `<div class="litem"><div class="row wrap-m"><span class="badge b-${bc}">${esc(L(zh, en))}</span><b>${esc(src)}</b><span>${esc(e.detail || '')}</span></div><span class="mono sub">#${esc(e.seq)} · ${esc(tm)}</span></div>`;
    }).join('');
  }
  const loadLog = (n = 0) => once('lB', '/api/log', renderLog, n);

  async function copyText(s) {
    if (!s) { toast(L('暂无内容可复制', 'Nothing to copy'), 1); return; }
    try {
      if (navigator.clipboard && navigator.clipboard.writeText) { await navigator.clipboard.writeText(s); toast(L('已复制到剪贴板', 'Copied')); return; }
    } catch {}
    const ta = D.createElement('textarea');
    let ok = false;
    try {
      ta.value = s; ta.readOnly = true; ta.style.cssText = 'position:fixed;left:-9999px;top:0'; D.body.appendChild(ta);
      ta.select(); ta.setSelectionRange(0, s.length);
      ok = !!(D.execCommand && D.execCommand('copy'));
    } catch {} finally { ta.remove(); }
    toast(ok ? L('已复制到剪贴板', 'Copied') : L('复制失败，请手动选中复制', 'Copy failed'), ok ? 0 : 1);
  }
  function abortCon() { if (S.conAc) { try { S.conAc.abort(); } catch {} S.conAc = null; } }
  function stopConTimer() { if (S.conT) { clearInterval(S.conT); S.conT = 0; } abortCon(); }
  function syncConTimer() {
    stopConTimer();
    const cb = $('con-auto');
    if (cb && cb.checked && S.tab === 'sys' && !D.hidden && !S.ota.run) {
      S.conT = setInterval(() => loadConsole(0), 2000);
    }
  }
  async function loadConsole(full = 0, notify = 0) {
    if (S.ota.run) return;
    if (S.conB) { if (!full && !notify) return; abortCon(); }
    const gen = ++S.conGen, ac = new AbortController(), tm = setTimeout(() => ac.abort(), 6000);
    S.conB = 1; S.conAc = ac;
    try {
      const url = (!full && S.conCur >= 0) ? `/api/console?since=${S.conCur}` : '/api/console';
      const r = await fetch(url, { cache: 'no-store', signal: ac.signal });
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      const text = await r.text();
      if (gen !== S.conGen) return;
      const curH = r.headers.get('X-Console-Cursor'), trunc = r.headers.get('X-Console-Truncated') === '1';
      const box = $('con-box'), atBottom = !S.conOk || full || (box.scrollHeight - box.scrollTop - box.clientHeight < 28);
      if (full || S.conCur < 0 || trunc) S.conText = text;
      else if (text) S.conText = (S.conText + text).slice(-24576);
      if (curH !== null && fin(curH)) S.conCur = +curH;
      S.conOk = 1;
      txt('con-box', S.conText || L('(暂无运行日志)', '(No console output yet)'));
      txt('con-meta', `${(S.conText.length / 1024).toFixed(1)} KB`);
      if (atBottom) box.scrollTop = box.scrollHeight;
      if (notify) toast(L('已刷新', 'Refreshed'));
    } catch (e) { if (notify && gen === S.conGen) toast(e && e.name === 'AbortError' ? L('请求超时', 'Timeout') : e.message, 1); }
    finally { clearTimeout(tm); if (S.conAc === ac) S.conAc = null; if (gen === S.conGen) S.conB = 0; }
  }
  function fmtCrashText(d) {
    if (!d || !d.hasCrash) return '';
    const bt = isA(d.backtrace) ? d.backtrace.join(' ') : '';
    return [`Host: ${S.host || 'mynova'}  FW: ${$('i-fw').textContent || '--'}`, d.valid ? `Task: ${d.task || '--'}  PC: ${d.pc || '--'}  Cause: ${d.excCause ?? '--'}  Vaddr: ${d.excVaddr || '--'}` : `CoreDump: invalid (${kb(d.size || 0)} KB)`, d.elfSha256 ? `ELF SHA256: ${d.elfSha256}` : '', d.reason ? `Reason: ${d.reason}` : '', bt ? `Backtrace: ${bt}${d.corrupted ? ' (corrupted)' : ''}` : ''].filter(Boolean).join('\n');
  }
  function renderCrash(d) {
    S.crOk = 1; S.crash = d;
    const has = !!(d && d.hasCrash);
    hide('cr-empty', has); hide('cr-body', !has);
    hide('btn-cr-cpy', !has); hide('btn-cr-dl', !(has && +d.size > 0)); hide('btn-cr-clr', !has);
    if (!has) { bdg('cr-st', L('无记录', 'None'), 'dim'); return; }
    bdg('cr-st', d.valid ? L('检测到崩溃', 'Crash Found') : L('数据损坏', 'Invalid'), d.valid ? 'err' : 'warn');
    setT([
      ['cr-task', d.valid ? `${d.task || '--'} @ ${d.pc || '--'}` : '--'],
      ['cr-cause', d.valid ? `Cause ${d.excCause ?? '--'} · ${kb(d.size || 0)} KB` : `${kb(d.size || 0)} KB`],
      ['cr-sha', (d.valid && d.elfSha256) ? d.elfSha256 : '--'],
    ]);
    hide('cr-reason', !d.reason); if (d.reason) txt('cr-reason', d.reason);
    const bt = d.valid && isA(d.backtrace) && d.backtrace.length ? `Backtrace: ${d.backtrace.join(' ')}${d.corrupted ? ' (corrupted)' : ''}` : L('(无 Backtrace 地址)', '(No backtrace)');
    txt('cr-bt', bt);
  }
  const loadCrash = (n = 0) => once('crB', '/api/crash', renderCrash, n);

  const loadInfo = (n = 0) => once('iB', '/api/info', (d) => {
    S.iOk = 1;
    setT([['i-mfr', d.mfrId || '--'], ['i-mod', d.mfrModel || '--'], ['i-rev', d.mfrRev || '--'], ['i-loc', d.mfrLoc || '--'], ['i-dat', d.mfrDate || '--'], ['i-ser', d.mfrSerial || '--']]);
    renderSys(d);
  }, n);
  function renderOtaRes(s) {
    S.otaS = s;
    const show = s && s.active && +s.received > 0 && +s.size > 0 && !S.ota.run;
    hide('ota-resume', !show);
    if (show) {
      const p = M.min(99, M.round((s.received * 100) / s.size));
      txt('ota-res-txt', L(`未完成断点: ${p}% (${kb(s.received)}/${kb(s.size)} KB) — 选同文件自动续传`, `Unfinished OTA: ${p}% (${kb(s.received)}/${kb(s.size)} KB) — pick same .bin`));
    }
  }
  async function checkOta() { try { renderOtaRes(await api('/api/ota/status')); } catch { renderOtaRes(null); } }
  const otaWait = (ms) => new Promise((r) => {
    const t = ms > 0 ? setTimeout(() => { S.ota.wake = null; r(); }, ms) : 0;
    S.ota.wake = () => { if (t) clearTimeout(t); S.ota.wake = null; r(); };
  });

  function initSys() {
    $('btn-log-ref').onclick = () => loadLog(1);
    $('btn-log-clr').onclick = () => run(async () => {
      if (!await ask(L('清空日志？', 'Clear log?'), L('清空全部事件记录？', 'Clear all entries?'), L('清空', 'Clear'), 1)) return;
      await api('/api/log', { method: 'DELETE' }); renderLog({ entries: [] }); toast(L('已清空', 'Cleared'));
    });

    $('con-auto').onchange = () => { if (C('con-auto')) loadConsole(0); syncConTimer(); };
    $('btn-con-ref').onclick = () => loadConsole(1, 1);
    $('btn-con-cpy').onclick = () => copyText(S.conText);
    $('btn-con-dl').onclick = () => run(async () => {
      const r = await fetch('/api/console?download=1', { cache: 'no-store' });
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      const u = URL.createObjectURL(await r.blob()), a = D.createElement('a');
      a.href = u; a.download = `${S.host || 'mynova'}-console.log`; D.body.appendChild(a); a.click(); a.remove();
      setTimeout(() => URL.revokeObjectURL(u), 1000);
      toast(L('已下载日志', 'Downloaded'));
    });
    $('btn-con-clr').onclick = () => run(async () => {
      abortCon(); ++S.conGen; S.conB = 0;
      await api('/api/console', { method: 'DELETE' });
      S.conText = ''; S.conCur = -1; S.conOk = 1;
      txt('con-box', L('(暂无运行日志)', '(No console output yet)')); txt('con-meta', '0.0 KB');
      loadConsole(1); toast(L('已清空运行日志', 'Console cleared'));
    });

    $('btn-cr-ref').onclick = () => loadCrash(1);
    $('btn-cr-cpy').onclick = () => copyText(fmtCrashText(S.crash));
    $('btn-cr-dl').onclick = () => run(async () => {
      const r = await fetch('/api/crash/download', { cache: 'no-store' });
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      const u = URL.createObjectURL(await r.blob()), a = D.createElement('a');
      a.href = u; a.download = `${S.host || 'mynova'}-coredump.bin`; D.body.appendChild(a); a.click(); a.remove();
      setTimeout(() => URL.revokeObjectURL(u), 1000);
      toast(L('已下载崩溃文件', 'Downloaded'));
    });
    $('btn-cr-clr').onclick = () => run(async () => {
      if (!await ask(L('清除崩溃记录？', 'Erase CoreDump?'), L('将擦除 Flash 中保存的崩溃现场。', 'Erase stored flash coredump.'), L('清除', 'Erase'), 1)) return;
      await api('/api/crash', { method: 'DELETE' }); renderCrash({ hasCrash: false }); toast(L('已清除', 'Erased'));
    });

    $('btn-cfg-exp').onclick = () => run(async () => {
      const r = await fetch('/api/config/export', { cache: 'no-store' });
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      const u = URL.createObjectURL(await r.blob()), a = D.createElement('a');
      a.href = u; a.download = `${S.host || 'mynova'}-config.json`; D.body.appendChild(a); a.click(); a.remove();
      setTimeout(() => URL.revokeObjectURL(u), 1000);
      toast(L('已导出', 'Exported'));
    });
    $('btn-cfg-imp').onclick = () => run(async () => {
      const fi = $('cfg-imp-file'), f = fi.files && fi.files[0];
      if (!f) { toast(L('请选择 .json', 'Select .json'), 1); return; }
      let obj;
      try { obj = JSON.parse(await f.text()); } catch { toast(L('JSON 无效', 'Invalid JSON'), 1); return; }
      if (!obj || typeof obj !== 'object' || (!obj.config && !obj.tasks)) { toast(L('缺少 config/tasks', 'Missing config/tasks'), 1); return; }
      if (!await ask(L('导入配置？', 'Import JSON?'), f.name, L('导入', 'Import'), 1)) return;
      const body = {};
      if (obj.schema !== undefined) body.schema = obj.schema;
      if (obj.config) body.config = obj.config;
      if (obj.tasks) body.tasks = obj.tasks;
      await post('/api/config/import', body, 12000);
      fi.value = ''; toast(L('导入成功', 'Imported')); loadCfg(); loadTasks();
    });

    $('btn-ota-clear').onclick = () => run(async () => { await post('/api/ota/abort'); renderOtaRes(null); toast(L('已清除', 'Cleared')); });
    $('btn-ota-pause').onclick = () => {
      if (!S.ota.run) return;
      S.ota.pause = !S.ota.pause;
      txt('btn-ota-pause', S.ota.pause ? L('继续', 'Resume') : L('暂停', 'Pause'));
      if (S.ota.pause) txt('ota-st', L('已暂停', 'Paused'));
      if (S.ota.wake) S.ota.wake();
    };
    $('btn-ota-abort').onclick = () => {
      if (!S.ota.run) return;
      S.ota.abort = 1; S.ota.pause = 0;
      $('btn-ota-abort').disabled = true;
      if (S.ota.ac) { try { S.ota.ac.abort(); } catch {} }
      if (S.ota.wake) S.ota.wake();
    };

    $('btn-ota').onclick = async () => {
      const fi = $('ota-file'), file = fi.files && fi.files[0];
      if (!file) { toast(L('请选择 .bin', 'Select .bin'), 1); return; }
      if (file.size < 4096) { toast(L('文件 < 4KB', 'File < 4KB'), 1); return; }
      if (!file.name.toLowerCase().endsWith('.bin') && !await ask(L('非 .bin 文件', 'Non-.bin'), file.name, L('上传', 'Upload'), 1)) return;
      const bytes = new Uint8Array(await file.arrayBuffer());
      if (bytes[0] !== 0xe9) { toast(L('无效固件 (!=0xE9)', 'Invalid .bin'), 1); return; }
      if (bytes[0x20] !== 0x32 || bytes[0x21] !== 0x54 || bytes[0x22] !== 0xcd || bytes[0x23] !== 0xab) {
        toast(L('检测到 factory.bin 整包镜像，网页 OTA 请选择 *_ota.bin！', 'factory.bin detected; please select *_ota.bin for Web OTA!'), 1);
        return;
      }
      const pwrOn = !!(S.tel && S.tel.powerOn);
      const otaBody = `${file.name} (${(file.size / 1024).toFixed(1)} KB)` + (pwrOn ? L('\n警告：12V 正在输出，OTA 完成重启前将安全切断 12V 输出！', '\nWarning: 12V is ON; OTA will safely shut off 12V before reboot!') : '');
      if (!await ask(L('确认 OTA 升级？', 'Flash OTA?'), otaBody, L('升级', 'Flash'), pwrOn ? 1 : 0)) return;

      const btn = $('btn-ota'), abBtn = $('btn-ota-abort'), bar = $('ota-bar'), len = bytes.length, totK = kb(len), pct = (x) => M.round((x * 100) / len);
      const o = S.ota = { run: 1, pause: 0, abort: 0, ac: null, wake: null };
      closeSSE(); stopPoll(); stopConTimer();
      btn.disabled = fi.disabled = true; abBtn.disabled = false;
      hide('ota-resume', 1); hide('ota-prog', 0); hide('ota-ctl', 0);
      txt('btn-ota-pause', L('暂停', 'Pause')); txt('ota-pct', '0%'); bar.style.width = '0%'; txt('ota-meta', `0 / ${totK} KB · -- KB/s`);

      const doneUI = (keep) => { o.run = o.pause = 0; o.ac = o.wake = null; btn.disabled = fi.disabled = abBtn.disabled = false; hide('ota-ctl', 1); if (!keep) hide('ota-prog', 1); if (!D.hidden) { S.retry = 2000; connectSSE(); syncConTimer(); } };
      const finishAbort = async () => {
        txt('ota-st', L('取消中...', 'Aborting...'));
        let ok = 1;
        try { await post('/api/ota/abort'); } catch { ok = 0; }
        doneUI(0);
        if (ok) { renderOtaRes(null); toast(L('已取消', 'Aborted')); }
        else { toast(L('取消同步失败', 'Abort sync failed'), 1); checkOta(); }
      };
      const fatalErr = (m) => { const er = new Error(m); er.fatal = 1; return er; };
      const prog = (off, spd) => { const p = M.min(100, M.floor((off * 100) / len)); txt('ota-pct', `${p}%`); bar.style.width = `${p}%`; txt('ota-meta', `${kb(off)} / ${totK} KB · ${spd > 0 ? spd.toFixed(1) : '--'} KB/s`); };

      try {
        txt('ota-st', L('计算 SHA-256...', 'SHA-256...'));
        await wait(20);
        const sha = sha256Hex(bytes), rssi = S.tel && S.tel.wifi && S.tel.wifi.sta ? +S.tel.wifi.rssi : NaN;
        const want = (fin(rssi) && rssi < -78) ? 8192 : 16384;
        if (o.abort) { await finishAbort(); return; }
        const beg = await post('/api/ota/begin', { size: len, sha256: sha, chunkSize: want }, 12000, 1);
        if (o.abort) { await finishAbort(); return; }
        let off = clamp(+beg.received || 0, 0, len);
        const cs = clamp(+beg.chunkSize || want, 4096, 32768), tStart = Date.now(), bk = [1000, 2000, 4000, 6000];
        if (beg.resumed && off > 0) toast(L(`从 ${pct(off)}% 续传`, `Resume ${pct(off)}%`));
        let sent = 0, ema = 0, rs = 0; prog(off, 0);

        while (off < len) {
          if (o.abort) break;
          if (o.pause) { txt('ota-st', L('已暂停', 'Paused')); await otaWait(0); continue; }
          const end = M.min(len, off + cs), ch = bytes.subarray(off, end), crc = crc32Hex(ch);
          let okC = 0, syn = 0, lErr = '';
          for (let a = 0; a <= 8; a++) {
            if (o.abort || o.pause) break;
            if (a > 0) { txt('ota-st', L(`重试 ${a}/8...`, `Retry ${a}/8...`)); await otaWait(bk[M.min(a - 1, 3)]); if (o.abort || o.pause) break; }
            else txt('ota-st', L(`上传中 (${cs >> 10}KB)...`, `Uploading (${cs >> 10}KB)...`));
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
            txt('ota-st', L(`中断，断点已留 (${pct(off)}%)`, `Saved (${pct(off)}%)`) + (lErr ? ` [${lErr}]` : ''));
            toast(lErr || 'Network', 1); doneUI(1); checkOta(); return;
          }
        }
        if (o.abort) { await finishAbort(); return; }
        hide('ota-ctl', 1); txt('ota-pct', '100%'); bar.style.width = '100%';
        txt('ota-st', L('校验 Flash SHA-256...', 'Verifying SHA-256...'));
        await post('/api/ota/finish', {}, 25000);
        const doneMsg = L('校验通过，重启中...', 'Verified! Rebooting...');
        txt('ota-st', doneMsg); toast(doneMsg);
        o.run = 0; setTimeout(() => location.reload(), 10000);
      } catch (e) {
        if (o.abort) { await finishAbort(); return; }
        txt('ota-st', L('OTA 失败: ', 'OTA failed: ') + e.message); toast(e.message, 1); doneUI(1); checkOta();
      }
    };

    $('btn-reboot').onclick = () => run(async () => {
      const pwrOn = !!(S.tel && S.tel.powerOn);
      const body = pwrOn ? L('将先安全切断 12V 输出再重启。', 'Safely cuts 12V before reboot.') : L('控制器将重启。', 'Restart now.');
      if (!await ask(L('重启设备？', 'Reboot?'), body, L('重启', 'Reboot'), pwrOn ? 1 : 0)) return;
      await post('/api/reboot'); toast(L('重启中...', 'Rebooting...'));
    });
    $('btn-rescue').onclick = () => run(async () => {
      const pwrOn = !!(S.tel && S.tel.powerOn), rUrl = 'http:' + '//192.168.4.1';
      const body = L(`${pwrOn ? '警告：当前带载，' : '如果当前带载，'}12V 输出将被安全关闭。\n设备将重启进入不死救援热点 MYNOVA-Rescue（密码 MyNova123，地址 ${rUrl}），用于刷写主固件或切换 ota_0/ota_1 槽位。`,
        `${pwrOn ? 'Warning: 12V is ON and ' : '12V output '}will be safely shut off${pwrOn ? '' : ' if active'}.\nDevice will reboot into MYNOVA-Rescue (pass MyNova123, ${rUrl}) to flash firmware or switch ota_0/ota_1 slots.`);
      if (!await ask(L('进入不死救援模式？', 'Enter Boot Rescue?'), body, L('进入救援', 'Boot Rescue'), 1)) return;
      await post('/api/system/rescue');
      toast(L(`正在进入救援模式，请连接 MYNOVA-Rescue 访问 ${rUrl}`, `Entering Rescue: join MYNOVA-Rescue & open ${rUrl}`), 0, 10000);
    });
    $('btn-freset').onclick = () => run(async () => {
      if (!await ask(L('恢复出厂？', 'Factory Reset?'), L('清空全部配置与电量。', 'Erase all settings.'), L('继续', 'Continue'), 1)) return;
      if (!await ask(L('确认清空？', 'Confirm'), L('重启进 SoftAP。', 'Reboots to SoftAP.'), L('清空', 'Erase'), 1, 'RESET')) return;
      await post('/api/factory-reset'); toast(L('恢复出厂中...', 'Resetting...'));
    });
  }

  initTheme(); initLang(); initTabs(); initDash(); initForms(); initTasks(); initSys(); connectSSE();
})();
