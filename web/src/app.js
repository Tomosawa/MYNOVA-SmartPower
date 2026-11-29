(() => {
  'use strict';

  const $ = (id) => document.getElementById(id);
  const qs = (sel, root = document) => root.querySelector(sel);
  const qsa = (sel, root = document) => Array.from(root.querySelectorAll(sel));

  const state = {
    tel: null,
    cfg: null,
    cfgLoaded: false,
    cfgBusy: false,
    tasksLoaded: false,
    tasksBusy: false,
    infoLoaded: false,
    infoBusy: false,
    oledDragging: false,
    fanDragging: false,
    fanDirty: false,
    es: null,
    sseRetryMs: 2000,
    sseTimer: null,
    pollTimer: null,
    pollBusy: false,
    lastTelAt: 0,
    toastTimer: null,
    dispTimer: null,
  };

  /* ---------- Utilities ---------- */
  const esc = (s) => String(s ?? '').replace(/[&<>"']/g, (c) => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
  }[c]));

  const num = (v, d = 1) => Number.isFinite(+v) ? (+v).toFixed(d) : '--';

  function fmtDur(sec) {
    sec = Math.max(0, Math.floor(+sec || 0));
    const d = Math.floor(sec / 86400);
    const h = Math.floor((sec % 86400) / 3600);
    const m = Math.floor((sec % 3600) / 60);
    const s = sec % 60;
    const p = (n) => String(n).padStart(2, '0');
    return (d ? `${d}d ` : '') + `${p(h)}:${p(m)}:${p(s)}`;
  }

  function toast(msg, isErr = false) {
    const el = $('toast');
    el.textContent = msg;
    el.className = 'toast' + (isErr ? ' err' : '');
    clearTimeout(state.toastTimer);
    state.toastTimer = setTimeout(() => el.classList.add('hide'), isErr ? 4000 : 2400);
  }

  function askModal({ title, body, okText = 'Confirm', danger = false, match = '' }) {
    return new Promise((resolve) => {
      const m = $('modal'), inpW = $('m-in-w'), inp = $('m-in'), ok = $('m-yes'), no = $('m-no');
      $('m-title').textContent = title;
      $('m-body').textContent = body;
      ok.textContent = okText;
      ok.className = 'btn ' + (danger ? 'btn-err' : 'btn-pri');
      inp.value = '';
      if (match) {
        inpW.classList.remove('hide');
        inp.placeholder = `Type ${match} to confirm`;
        ok.disabled = true;
      } else {
        inpW.classList.add('hide');
        ok.disabled = false;
      }
      m.classList.remove('hide');

      const onInp = () => { ok.disabled = inp.value.trim().toUpperCase() !== match; };
      const done = (val) => {
        m.classList.add('hide');
        inp.removeEventListener('input', onInp);
        ok.onclick = null;
        no.onclick = null;
        m.onclick = null;
        resolve(val);
      };
      if (match) {
        inp.addEventListener('input', onInp);
        setTimeout(() => inp.focus(), 30);
      }
      ok.onclick = () => done(true);
      no.onclick = () => done(false);
      m.onclick = (e) => { if (e.target === m) done(false); };
    });
  }

  async function api(url, opts = {}, timeoutMs = 8000) {
    const ac = new AbortController();
    const t = setTimeout(() => ac.abort(), timeoutMs);
    const cfg = { signal: ac.signal, cache: 'no-store', ...opts };
    if (cfg.body && typeof cfg.body === 'object' && !(cfg.body instanceof FormData)) {
      cfg.headers = { 'Content-Type': 'application/json', ...(cfg.headers || {}) };
      cfg.body = JSON.stringify(cfg.body);
    }
    try {
      const res = await fetch(url, cfg);
      const txt = await res.text();
      let data = null;
      if (txt) {
        try { data = JSON.parse(txt); } catch { data = { message: txt }; }
      }
      if (!res.ok) {
        throw new Error((data && (data.error || data.message)) || `HTTP ${res.status}`);
      }
      return data ?? { ok: true };
    } finally {
      clearTimeout(t);
    }
  }

  /* ---------- Theme & Navigation ---------- */
  function initTheme() {
    try {
      const saved = localStorage.getItem('mynova_theme');
      if (saved === 'light' || saved === 'dark') document.documentElement.dataset.theme = saved;
    } catch {}
    $('btn-theme').onclick = () => {
      const cur = document.documentElement.dataset.theme;
      const sysLight = window.matchMedia && window.matchMedia('(prefers-color-scheme: light)').matches;
      const isLight = cur ? cur === 'light' : sysLight;
      const next = isLight ? 'dark' : 'light';
      document.documentElement.dataset.theme = next;
      try { localStorage.setItem('mynova_theme', next); } catch {}
    };
  }

  function initTabs() {
    qsa('.tab').forEach((btn) => {
      btn.onclick = () => {
        const tab = btn.dataset.tab;
        qsa('.tab').forEach((b) => b.classList.toggle('on', b === btn));
        qsa('.pane').forEach((p) => p.classList.toggle('on', p.id === `p-${tab}`));
        if ((tab === 'disp' || tab === 'net' || tab === 'tasks') && !state.cfgLoaded) loadConfig();
        if (tab === 'tasks') {
          state.fanDirty = false;
          if (state.tel && Number.isFinite(+state.tel.fanPct)) {
            const fp = Math.max(0, Math.min(100, Math.round(+state.tel.fanPct)));
            $('t-fan').value = fp;
            $('t-fan-v').textContent = `${fp}%`;
          }
          if (!state.tasksLoaded) loadTasks();
        }
        if (tab === 'sys' && !state.infoLoaded) loadInfo();
      };
    });
    qsa('[data-reload]').forEach((b) => {
      b.onclick = () => {
        const k = b.dataset.reload;
        if (k === 'cfg') loadConfig(true);
        else if (k === 'tasks') loadTasks(true);
        else if (k === 'info') loadInfo(true);
      };
    });
  }

  /* ---------- Live Telemetry Rendering ---------- */
  function setLinkBadge(mode, text) {
    const el = $('b-link');
    el.className = 'pill ' + (mode === 'ok' ? 'pill-ok' : mode === 'warn' ? 'pill-warn' : 'pill-err');
    $('s-link').textContent = text;
  }

  function renderTelemetry(t) {
    if (!t || typeof t !== 'object') return;
    state.tel = t;
    state.lastTelAt = Date.now();

    const online = t.online !== false;
    const pwr = !!t.powerOn;

    $('al-off').classList.toggle('hide', online);
    const hasFault = (Number(t.faultWord) || 0) !== 0 || !!(t.faultText && String(t.faultText).trim());
    $('al-fault').classList.toggle('hide', !hasFault);
    if (hasFault) {
      const hex = '0x' + (Number(t.faultWord) || 0).toString(16).toUpperCase().padStart(4, '0');
      $('d-fault-txt').textContent = t.faultText ? `${hex} — ${t.faultText}` : `STATUS_WORD ${hex}`;
    }

    const ps = $('d-pstate');
    ps.textContent = !online ? 'OFFLINE' : (pwr ? 'POWER ON' : 'STANDBY');
    ps.className = 'badge ' + (!online ? 'b-warn' : (pwr ? 'b-ok' : 'b-dim'));
    $('d-run').textContent = `Run ${fmtDur(t.runSec)}`;

    const pbtn = $('btn-pwr');
    pbtn.classList.toggle('on', pwr);
    $('btn-pwr-lbl').textContent = pwr ? 'Turn OFF' : 'Turn ON';

    const cd = Number(t.countdownSec) || 0;
    $('d-cd-bar').classList.toggle('hide', cd <= 0);
    if (cd > 0) $('d-cd-val').textContent = fmtDur(cd);

    $('d-win').textContent = num(t.win, 1);
    $('d-vin').textContent = `${num(t.vin, 1)} V`;
    $('d-iin').textContent = `${num(t.iin, 2)} A`;
    $('d-wout').textContent = num(t.wout, 1);
    $('d-vout').textContent = `${num(t.vout, 2)} V`;
    $('d-iout').textContent = `${num(t.iout, 2)} A`;

    const ki = num(t.kwhIn, 3), ko = num(t.kwhOut, 3);
    $('d-kwh-in').textContent = `${ki} kWh`;
    $('d-kwh-out').textContent = `${ko} kWh`;
    $('d-kwh-i2').textContent = ki;
    $('d-kwh-o2').textContent = ko;

    const eff = Math.max(0, Math.min(100, Number(t.eff) || 0));
    $('d-eff').textContent = num(eff, 1);
    $('d-eff-bar').style.width = `${eff}%`;

    const temps = Array.isArray(t.temp) ? t.temp : [];
    for (let i = 0; i < 3; i++) {
      const el = $(`d-t${i}`);
      const v = temps[i];
      if (Number.isFinite(+v)) {
        el.textContent = `${(+v).toFixed(1)}°C`;
        el.className = 'mono' + (+v >= 75 ? ' t-crit' : +v >= 60 ? ' t-hot' : '');
      } else {
        el.textContent = '--°C';
        el.className = 'mono';
      }
    }
    $('d-rpm').textContent = `${Math.round(Number(t.fanRpm) || 0)} RPM`;
    if (Number.isFinite(+t.fanPct)) {
      const fp = Math.max(0, Math.min(100, Math.round(+t.fanPct)));
      $('d-fan-pct').textContent = `Fan ${fp}%`;
      if (!state.fanDragging && !state.fanDirty) {
        $('t-fan').value = fp;
        $('t-fan-v').textContent = `${fp}%`;
      }
    } else {
      $('d-fan-pct').textContent = '--%';
    }

    if (t.display) {
      const ds = String(t.display.state || (t.display.on ? 'ACTIVE' : 'SLEEP')).toUpperCase();
      const dst = $('d-oled-st');
      dst.textContent = ds;
      dst.className = 'badge ' + (ds === 'ACTIVE' ? 'b-ok' : ds === 'DIM' ? 'b-warn' : 'b-dim');
      $('q-oled-on').checked = !!t.display.on;
      if (!state.oledDragging && Number.isFinite(+t.display.brightness)) {
        const bv = Math.round(+t.display.brightness);
        $('q-oled-br').value = bv;
        $('q-oled-bv').textContent = `${bv}%`;
      }
    }

    if (t.wifi) {
      const rssi = Number(t.wifi.rssi);
      const rb = $('b-rssi');
      const ns = $('n-sta-st');
      if (t.wifi.sta && Number.isFinite(rssi) && rssi < 0) {
        $('s-rssi').textContent = `${rssi} dBm`;
        rb.className = 'pill ' + (rssi >= -67 ? 'pill-ok' : rssi >= -80 ? 'pill-warn' : 'pill-err');
        ns.textContent = `${t.wifi.ssid || 'Connected'}${t.wifi.ip ? ' · ' + t.wifi.ip : ''}`;
        ns.className = 'badge b-ok';
      } else if (t.wifi.ap) {
        $('s-rssi').textContent = 'AP';
        rb.className = 'pill pill-warn';
        ns.textContent = 'AP Mode';
        ns.className = 'badge b-warn';
      } else {
        $('s-rssi').textContent = '--';
        rb.className = 'pill pill-dim';
        ns.textContent = 'Disconnected';
        ns.className = 'badge b-dim';
      }
      if (t.wifi.ip) $('i-wi').textContent = `${t.wifi.ip}${Number.isFinite(rssi) && rssi < 0 ? ` (${rssi} dBm)` : ''}`;
    }

    if (t.mqtt) {
      const bm = $('b-mqtt'), nm = $('n-mqtt-st');
      bm.classList.toggle('hide', !t.mqtt.enabled);
      if (!t.mqtt.enabled) {
        nm.textContent = 'Disabled';
        nm.className = 'badge b-dim';
      } else if (t.mqtt.connected) {
        bm.className = 'pill pill-ok';
        bm.textContent = 'MQTT';
        nm.textContent = 'Connected';
        nm.className = 'badge b-ok';
      } else {
        bm.className = 'pill pill-err';
        bm.textContent = 'MQTT!';
        nm.textContent = 'Disconnected';
        nm.className = 'badge b-err';
      }
    }

    if (t.sys) {
      if (t.sys.fw) $('i-fw').textContent = t.sys.fw;
      if (t.sys.flashMb) $('i-fl').textContent = `${t.sys.flashMb} MB`;
      if (Number.isFinite(+t.sys.heap)) $('i-hp').textContent = `${Math.round(+t.sys.heap / 1024)} KB`;
      if (Number.isFinite(+t.sys.uptime)) $('i-up').textContent = fmtDur(t.sys.uptime);
      if (t.sys.resetReason) $('i-rr').textContent = t.sys.resetReason;
    }
  }

  /* ---------- Weak-WiFi Resilient SSE + Fallback Polling ---------- */
  function stopPoll() {
    if (state.pollTimer) { clearInterval(state.pollTimer); state.pollTimer = null; }
  }

  async function pollOnce() {
    if (state.pollBusy || document.hidden) return;
    state.pollBusy = true;
    try {
      const data = await api('/api/telemetry', {}, 4500);
      renderTelemetry(data);
      setLinkBadge('warn', 'Poll');
    } catch {
      if (Date.now() - state.lastTelAt > 10000) setLinkBadge('err', 'Offline');
    } finally {
      state.pollBusy = false;
    }
  }

  function startPoll() {
    if (state.pollTimer) return;
    pollOnce();
    state.pollTimer = setInterval(pollOnce, 3000);
  }

  function closeSSE() {
    if (state.es) {
      try { state.es.close(); } catch {}
      state.es = null;
    }
    if (state.sseTimer) { clearTimeout(state.sseTimer); state.sseTimer = null; }
  }

  function connectSSE() {
    closeSSE();
    if (document.hidden) return;
    if (typeof EventSource === 'undefined') {
      startPoll();
      return;
    }
    try {
      const es = new EventSource('/api/events');
      state.es = es;
      es.onopen = () => {
        state.sseRetryMs = 2000;
        stopPoll();
        setLinkBadge('ok', 'Live');
      };
      es.addEventListener('telemetry', (e) => {
        state.sseRetryMs = 2000;
        stopPoll();
        setLinkBadge('ok', 'Live');
        try { renderTelemetry(JSON.parse(e.data)); } catch {}
      });
      es.onerror = () => {
        closeSSE();
        startPoll();
        const wait = state.sseRetryMs;
        state.sseRetryMs = Math.min(15000, Math.round(state.sseRetryMs * 1.8));
        state.sseTimer = setTimeout(connectSSE, wait);
      };
    } catch {
      startPoll();
    }
  }

  document.addEventListener('visibilitychange', () => {
    if (document.hidden) {
      closeSSE();
      stopPoll();
    } else {
      state.sseRetryMs = 2000;
      connectSSE();
    }
  });

  setInterval(() => {
    if (document.hidden) return;
    if (state.es && state.lastTelAt && Date.now() - state.lastTelAt > 15000) {
      closeSSE();
      startPoll();
      state.sseTimer = setTimeout(connectSSE, state.sseRetryMs);
    }
  }, 5000);

  /* ---------- Dashboard Actions ---------- */
  function initDashboard() {
    $('btn-pwr').onclick = async () => {
      const cur = !!(state.tel && state.tel.powerOn);
      const next = !cur;
      const ok = await askModal({
        title: next ? 'Turn Power ON?' : 'Turn Power OFF?',
        body: next
          ? 'Enable DC 12V power output on the PSU?'
          : 'Cut DC 12V power output immediately? Connected loads will shut down.',
        okText: next ? 'Turn ON' : 'Turn OFF',
        danger: !next,
      });
      if (!ok) return;
      try {
        await api('/api/power', { method: 'POST', body: { on: next } });
        toast(next ? 'Power ON command sent' : 'Power OFF command sent');
      } catch (e) { toast(e.message, true); }
    };

    $('btn-clr-fault').onclick = async () => {
      try {
        await api('/api/faults/clear', { method: 'POST', body: {} });
        toast('PSU faults cleared');
      } catch (e) { toast(e.message, true); }
    };

    $('btn-rst-kwh').onclick = async () => {
      const ok = await askModal({
        title: 'Reset Energy Counters?',
        body: 'Clear accumulated AC Input & DC Output kWh totals to zero?',
        okText: 'Reset',
        danger: true,
      });
      if (!ok) return;
      try {
        await api('/api/energy/reset', { method: 'POST', body: {} });
        toast('Energy counters reset');
      } catch (e) { toast(e.message, true); }
    };

    async function setCountdown(min) {
      const m = Math.max(0, Math.min(1440, parseInt(min, 10) || 0));
      try {
        await api('/api/countdown', { method: 'POST', body: { minutes: m } });
        toast(m > 0 ? `Auto-off set for ${m} min` : 'Countdown cancelled');
      } catch (e) { toast(e.message, true); }
    }

    qsa('[data-cd]').forEach((b) => {
      b.onclick = () => {
        $('in-cd-min').value = b.dataset.cd;
        setCountdown(b.dataset.cd);
      };
    });
    $('btn-cd-set').onclick = () => setCountdown($('in-cd-min').value);
    $('btn-cd-cancel').onclick = () => setCountdown(0);

    $('q-oled-on').onchange = async (e) => {
      try {
        await api('/api/display', { method: 'POST', body: { on: e.target.checked } });
      } catch (err) { toast(err.message, true); }
    };

    const br = $('q-oled-br');
    br.onpointerdown = () => { state.oledDragging = true; };
    const endDrag = () => { state.oledDragging = false; };
    br.onpointerup = endDrag;
    br.onpointercancel = endDrag;
    br.oninput = () => {
      const v = parseInt(br.value, 10) || 0;
      $('q-oled-bv').textContent = `${v}%`;
      clearTimeout(state.dispTimer);
      state.dispTimer = setTimeout(async () => {
        try { await api('/api/display', { method: 'POST', body: { brightness: v, on: v > 0 } }); }
        catch (err) { toast(err.message, true); }
      }, 220);
    };
  }

  /* ---------- Config (Display, AC Auto-On, Network, MQTT, Auth) ---------- */
  function setPassHint(el, rawVal) {
    el.value = '';
    const isSet = rawVal === true || (typeof rawVal === 'string' && rawVal.length > 0);
    el.placeholder = isSet ? 'Saved — leave blank to keep' : 'Leave blank to keep existing';
  }

  function applyConfig(c) {
    if (!c || typeof c !== 'object') return;
    state.cfg = c;
    state.cfgLoaded = true;

    $('c-ac-on').checked = !!c.acAutoOn;
    if (!state.fanDragging && !state.fanDirty && !state.tel && Number.isFinite(+c.fanTargetPct)) {
      const fp = Math.max(0, Math.min(100, Math.round(+c.fanTargetPct)));
      $('t-fan').value = fp;
      $('t-fan-v').textContent = `${fp}%`;
    }

    const d = c.display || {};
    const br = d.brightness ?? 65;
    $('c-br').value = br;
    $('c-br-v').textContent = `${br}%`;
    $('c-dim').value = d.dimSec ?? 30;
    $('c-off-on').value = d.offOnSec ?? 180;
    $('c-off-stb').value = d.offStbSec ?? 20;
    $('c-ss').checked = d.screensaver !== false;
    $('c-wload').checked = d.wakeOnLoad !== false;
    $('c-delta').value = d.loadDeltaW ?? 15;
    $('c-night').checked = !!d.nightMode;
    $('c-ns').value = d.nightStart ?? 23;
    $('c-ne').value = d.nightEnd ?? 7;

    const w = c.wifi || {};
    $('n-sta-en').checked = w.staEnabled !== false;
    $('n-ssid').value = w.ssid || '';
    setPassHint($('n-pass'), w.hasPassword ?? w.password);
    const txSel = $('n-txp');
    const txVal = Number(w.txPowerDbm ?? 19.5);
    let bestOpt = txSel.options[0].value, bestDiff = Infinity;
    for (const o of txSel.options) {
      const d = Math.abs(Number(o.value) - txVal);
      if (d < bestDiff) { bestDiff = d; bestOpt = o.value; }
    }
    txSel.value = bestOpt;
    $('n-sip-en').checked = !!w.staticIp;
    $('n-sip-box').classList.toggle('hide', !w.staticIp);
    $('n-ip').value = w.ip || '';
    $('n-gw').value = w.gateway || '';
    $('n-sub').value = w.subnet || '255.255.255.0';
    $('n-dns').value = w.dns || '';
    $('n-ap-en').checked = !!w.apEnabled;
    $('n-ap-ssid').value = w.apSsid || 'MYNOVA';
    setPassHint($('n-ap-pass'), w.hasApPassword ?? w.apPassword);
    $('n-ap-off').value = w.apAutoOffSec ?? 300;

    const n = c.ntp || {};
    $('n-ntp').value = n.server || 'pool.ntp.org';
    $('n-tz').value = n.tzOffsetMin ?? 480;

    const m = c.mqtt || {};
    $('m-en').checked = !!m.enabled;
    $('m-ha').checked = m.haDiscovery !== false;
    $('m-host').value = m.host || '';
    $('m-port').value = m.port ?? 1883;
    $('m-user').value = m.user || '';
    setPassHint($('m-pass'), m.hasPassword ?? m.password);
    $('m-pfx').value = m.topicPrefix || 'mynova';
    $('m-int').value = m.intervalSec ?? 5;

    const a = c.auth || {};
    $('a-en').checked = !!a.enabled;
    $('a-user').value = a.user || 'admin';
    setPassHint($('a-pass'), a.hasPassword ?? a.password);
  }

  async function loadConfig(notify = false) {
    if (state.cfgBusy) return;
    state.cfgBusy = true;
    try {
      const c = await api('/api/config');
      applyConfig(c);
      if (notify) toast('Settings loaded');
    } catch (e) { toast(`Config load failed: ${e.message}`, true); }
    finally { state.cfgBusy = false; }
  }

  async function saveConfig(patch, msg) {
    try {
      await api('/api/config', { method: 'POST', body: patch });
      toast(msg);
      loadConfig();
    } catch (e) { toast(e.message, true); }
  }

  function initConfigForms() {
    $('c-br').oninput = (e) => { $('c-br-v').textContent = `${e.target.value}%`; };

    $('f-disp').onsubmit = (e) => {
      e.preventDefault();
      saveConfig({
        display: {
          brightness: parseInt($('c-br').value, 10) || 0,
          dimSec: Math.max(0, Math.min(3600, parseInt($('c-dim').value, 10) || 0)),
          offOnSec: Math.max(0, Math.min(3600, parseInt($('c-off-on').value, 10) || 0)),
          offStbSec: Math.max(0, Math.min(3600, parseInt($('c-off-stb').value, 10) || 0)),
          screensaver: $('c-ss').checked,
          wakeOnLoad: $('c-wload').checked,
          loadDeltaW: parseFloat($('c-delta').value) || 15,
          nightMode: $('c-night').checked,
          nightStart: parseInt($('c-ns').value, 10) || 0,
          nightEnd: parseInt($('c-ne').value, 10) || 0,
        },
      }, 'Display settings saved');
    };

    $('c-ac-on').onchange = (e) => saveConfig({ acAutoOn: e.target.checked }, 'AC Auto Power-On updated');

    $('n-sip-en').onchange = (e) => $('n-sip-box').classList.toggle('hide', !e.target.checked);

    $('f-sta').onsubmit = (e) => {
      e.preventDefault();
      const wifi = {
        staEnabled: $('n-sta-en').checked,
        ssid: $('n-ssid').value.trim(),
        txPowerDbm: parseFloat($('n-txp').value) || 19.5,
        staticIp: $('n-sip-en').checked,
        ip: $('n-ip').value.trim(),
        gateway: $('n-gw').value.trim(),
        subnet: $('n-sub').value.trim(),
        dns: $('n-dns').value.trim(),
      };
      const pw = $('n-pass').value;
      if (pw !== '') wifi.password = pw;
      saveConfig({ wifi }, 'WiFi STA settings saved');
    };

    $('f-ap').onsubmit = (e) => {
      e.preventDefault();
      const pw = $('n-ap-pass').value;
      if (pw.length > 0 && pw.length < 8) {
        toast('AP password must be at least 8 characters', true);
        return;
      }
      const wifi = {
        apEnabled: $('n-ap-en').checked,
        apSsid: $('n-ap-ssid').value.trim(),
        apAutoOffSec: Math.max(0, Math.min(3600, parseInt($('n-ap-off').value, 10) || 0)),
      };
      if (pw !== '') wifi.apPassword = pw;
      saveConfig({ wifi }, 'SoftAP settings saved');
    };

    qsa('[data-tz]').forEach((b) => { b.onclick = () => { $('n-tz').value = b.dataset.tz; }; });
    $('f-ntp').onsubmit = (e) => {
      e.preventDefault();
      saveConfig({
        ntp: {
          server: $('n-ntp').value.trim() || 'pool.ntp.org',
          tzOffsetMin: parseInt($('n-tz').value, 10) || 0,
        },
      }, 'NTP settings saved');
    };

    $('f-mqtt').onsubmit = (e) => {
      e.preventDefault();
      const mqtt = {
        enabled: $('m-en').checked,
        haDiscovery: $('m-ha').checked,
        host: $('m-host').value.trim(),
        port: parseInt($('m-port').value, 10) || 1883,
        user: $('m-user').value.trim(),
        topicPrefix: $('m-pfx').value.trim() || 'mynova',
        intervalSec: Math.max(1, Math.min(300, parseInt($('m-int').value, 10) || 5)),
      };
      const pw = $('m-pass').value;
      if (pw !== '') mqtt.password = pw;
      saveConfig({ mqtt }, 'MQTT / HA config saved');
    };

    $('f-auth').onsubmit = (e) => {
      e.preventDefault();
      const auth = {
        enabled: $('a-en').checked,
        user: $('a-user').value.trim() || 'admin',
      };
      const pw = $('a-pass').value;
      if (pw !== '') auth.password = pw;
      saveConfig({ auth }, 'Web auth settings saved');
    };

    $('btn-scan').onclick = async () => {
      const btn = $('btn-scan'), box = $('wifi-list');
      btn.disabled = true;
      btn.textContent = 'Scanning...';
      try {
        let res = await api('/api/wifi/scan', {}, 12000);
        for (let i = 0; i < 4 && res && res.scanning; i++) {
          await new Promise((r) => setTimeout(r, 1200));
          res = await api('/api/wifi/scan', {}, 12000);
        }
        const nets = Array.isArray(res) ? res : (res.networks || []);
        box.classList.remove('hide');
        if (!nets.length) {
          box.innerHTML = `<div class="empty">${res && res.scanning ? 'Scan still in progress — try again' : 'No networks found'}</div>`;
        } else {
          nets.sort((a, b) => (b.rssi || -99) - (a.rssi || -99));
          box.innerHTML = nets.map((n) => (
            `<div class="witem" data-ssid="${esc(n.ssid)}"><span>${esc(n.ssid || '(hidden)')}${n.enc ? ' 🔒' : ''}</span><span class="mono sub">${esc(n.rssi)} dBm</span></div>`
          )).join('');
          qsa('.witem', box).forEach((el) => {
            el.onclick = () => {
              $('n-ssid').value = el.dataset.ssid;
              toast(`Selected ${el.dataset.ssid}`);
            };
          });
        }
      } catch (e) {
        toast(`WiFi scan failed: ${e.message}`, true);
      } finally {
        btn.disabled = false;
        btn.textContent = 'Scan WiFi';
      }
    };
  }

  /* ---------- Tasks & Fan ---------- */
  const DAYS = ['Su', 'Mo', 'Tu', 'We', 'Th', 'Fr', 'Sa'];
  const p2 = (n) => String(n ?? 0).padStart(2, '0');

  function fmtDays(mask) {
    const out = [];
    for (let i = 0; i < 7; i++) if (mask & (1 << i)) out.push(DAYS[i]);
    return out.length ? out.join(',') : 'None';
  }

  function renderTasks(data) {
    state.tasksLoaded = true;
    const pList = (data && (data.period || data.periodTasks)) || [];
    const cList = (data && (data.cond || data.conditionTasks)) || [];

    const pEl = $('list-period');
    if (!pList.length) {
      pEl.innerHTML = '<div class="empty">No scheduled tasks</div>';
    } else {
      pEl.innerHTML = pList.map((t) => {
        const tp = t.taskType ?? t.type;
        const isPer = tp === 'period' || tp === 0;
        const isOn = tp === 'on' || tp === 1;
        const lbl = isPer ? 'Window' : (isOn ? 'Power ON' : 'Power OFF');
        const tm = `${p2(t.startHour)}:${p2(t.startMinute)}` + (isPer ? ` – ${p2(t.endHour)}:${p2(t.endMinute)}` : '');
        const rep = t.repeat ?? t.repeatType;
        const repTxt = (rep === 'weekly' || rep === 2) ? fmtDays(t.weekDays || 0)
          : ((rep === 'once' || rep === 0) ? 'Once' : 'Daily');
        return `<div class="titem">
          <div class="titem-m">
            <div><span class="badge b-dim">${lbl}</span> <b class="mono">${esc(tm)}</b></div>
            <div class="sub">${esc(repTxt)}</div>
          </div>
          <div class="row">
            <input class="sw" type="checkbox" data-t-tog="period" data-id="${esc(t.id)}" ${t.enabled ? 'checked' : ''}>
            <button class="icon-btn" type="button" title="Delete" data-t-del="period" data-id="${esc(t.id)}"><svg class="ic"><use href="#i-trash"/></svg></button>
          </div>
        </div>`;
      }).join('');
    }

    const cEl = $('list-cond');
    if (!cList.length) {
      cEl.innerHTML = '<div class="empty">No conditional tasks</div>';
    } else {
      cEl.innerHTML = cList.map((t) => {
        const src = (t.target === 'in' || t.conditionType === 0) ? 'AC Input' : 'DC Output';
        const isCur = t.metric === 'current' || t.conditionQuantity === 0;
        const op = (t.op === 'gt' || t.compareType === 0) ? '>' : '<';
        const val = t.value ?? t.conditionValue ?? 0;
        const mins = t.minutes ?? t.conditionMinutes ?? 1;
        return `<div class="titem">
          <div class="titem-m">
            <div><b>${src} ${isCur ? 'Current' : 'Power'} ${op} <span class="mono">${esc(val)}${isCur ? 'A' : 'W'}</span></b></div>
            <div class="sub">Auto-Off after ${esc(mins)} min</div>
          </div>
          <div class="row">
            <input class="sw" type="checkbox" data-t-tog="cond" data-id="${esc(t.id)}" ${t.enabled ? 'checked' : ''}>
            <button class="icon-btn" type="button" title="Delete" data-t-del="cond" data-id="${esc(t.id)}"><svg class="ic"><use href="#i-trash"/></svg></button>
          </div>
        </div>`;
      }).join('');
    }

    qsa('[data-t-tog]').forEach((sw) => {
      sw.onchange = async () => {
        try {
          await api('/api/tasks', {
            method: 'POST',
            body: { type: sw.dataset.tTog, id: Number(sw.dataset.id), enabled: sw.checked },
          });
          toast('Task updated');
        } catch (e) { toast(e.message, true); loadTasks(); }
      };
    });
    qsa('[data-t-del]').forEach((btn) => {
      btn.onclick = async () => {
        try {
          await api(`/api/tasks?id=${encodeURIComponent(btn.dataset.id)}&type=${encodeURIComponent(btn.dataset.tDel)}`, { method: 'DELETE' });
          toast('Task deleted');
          loadTasks();
        } catch (e) { toast(e.message, true); }
      };
    });
  }

  async function loadTasks(notify = false) {
    if (state.tasksBusy) return;
    state.tasksBusy = true;
    try {
      const data = await api('/api/tasks');
      renderTasks(data);
      if (notify) toast('Tasks refreshed');
    } catch (e) { toast(`Tasks load failed: ${e.message}`, true); }
    finally { state.tasksBusy = false; }
  }

  function initTasks() {
    const fanEl = $('t-fan');
    fanEl.onpointerdown = () => { state.fanDragging = true; };
    const endFanDrag = () => { state.fanDragging = false; };
    fanEl.onpointerup = endFanDrag;
    fanEl.onpointercancel = endFanDrag;
    fanEl.oninput = (e) => {
      state.fanDirty = true;
      $('t-fan-v').textContent = `${e.target.value}%`;
    };
    $('btn-fan-set').onclick = async () => {
      const pct = parseInt(fanEl.value, 10) || 0;
      try {
        await api('/api/fan', { method: 'POST', body: { pct } });
        state.fanDirty = false;
        toast(`Fan target set to ${pct}%`);
      } catch (e) { toast(e.message, true); }
    };

    const syncPeriodUI = () => {
      $('pt-et-w').classList.toggle('hide', $('pt-type').value !== 'period');
      $('pt-wd-w').classList.toggle('hide', $('pt-rep').value !== 'weekly');
    };
    $('pt-type').onchange = syncPeriodUI;
    $('pt-rep').onchange = syncPeriodUI;
    syncPeriodUI();

    $('f-period').onsubmit = async (e) => {
      e.preventDefault();
      const [sh, sm] = ($('pt-st').value || '08:00').split(':').map(Number);
      const [eh, em] = ($('pt-et').value || '22:00').split(':').map(Number);
      const repeat = $('pt-rep').value;
      let weekDays = 0;
      if (repeat === 'weekly') {
        qsa('#pt-wd-w input:checked').forEach((c) => { weekDays |= parseInt(c.value, 10); });
        if (!weekDays) { toast('Select at least one weekday', true); return; }
      }
      try {
        await api('/api/tasks', {
          method: 'POST',
          body: {
            type: 'period',
            taskType: $('pt-type').value,
            startHour: sh || 0, startMinute: sm || 0,
            endHour: eh || 0, endMinute: em || 0,
            repeat, weekDays, enabled: true,
          },
        });
        toast('Period task added');
        loadTasks();
      } catch (err) { toast(err.message, true); }
    };

    $('f-cond').onsubmit = async (e) => {
      e.preventDefault();
      try {
        await api('/api/tasks', {
          method: 'POST',
          body: {
            type: 'cond',
            target: $('ct-src').value,
            metric: $('ct-met').value,
            op: $('ct-op').value,
            value: parseFloat($('ct-val').value) || 0,
            minutes: Math.max(1, parseInt($('ct-min').value, 10) || 1),
            enabled: true,
          },
        });
        toast('Conditional task added');
        loadTasks();
      } catch (err) { toast(err.message, true); }
    };
  }

  /* ---------- System & Web OTA ---------- */
  async function loadInfo(notify = false) {
    if (state.infoBusy) return;
    state.infoBusy = true;
    try {
      const d = await api('/api/info');
      state.infoLoaded = true;
      $('i-mfr').textContent = d.mfrId || '--';
      $('i-mod').textContent = d.mfrModel || '--';
      $('i-rev').textContent = d.mfrRev || '--';
      $('i-loc').textContent = d.mfrLoc || '--';
      $('i-dat').textContent = d.mfrDate || '--';
      $('i-ser').textContent = d.mfrSerial || '--';
      if (d.fw) $('i-fw').textContent = d.fw;
      if (d.flashMb) $('i-fl').textContent = `${d.flashMb} MB`;
      if (Number.isFinite(+d.heap)) $('i-hp').textContent = `${Math.round(+d.heap / 1024)} KB`;
      if (d.ip) $('i-wi').textContent = `${d.ip}${Number.isFinite(+d.rssi) && +d.rssi < 0 ? ` (${d.rssi} dBm)` : ''}`;
      if (Number.isFinite(+d.uptime)) $('i-up').textContent = fmtDur(d.uptime);
      if (d.resetReason) $('i-rr').textContent = d.resetReason;
      if (notify) toast('System info refreshed');
    } catch (e) { toast(`Info load failed: ${e.message}`, true); }
    finally { state.infoBusy = false; }
  }

  function initSystem() {
    $('btn-ota').onclick = async () => {
      const file = $('ota-file').files && $('ota-file').files[0];
      if (!file) { toast('Select a firmware .bin file first', true); return; }
      if (!file.name.toLowerCase().endsWith('.bin')) {
        const go = await askModal({ title: 'Non-.bin File Selected', body: `Upload "${file.name}" anyway?`, okText: 'Upload', danger: true });
        if (!go) return;
      }
      const ok = await askModal({
        title: 'Flash Firmware via OTA?',
        body: `Upload ${file.name} (${(file.size / 1024).toFixed(1)} KB) and reboot the device?`,
        okText: 'Flash Now',
      });
      if (!ok) return;

      const btn = $('btn-ota'), box = $('ota-prog'), st = $('ota-st'), pctEl = $('ota-pct'), bar = $('ota-bar');
      btn.disabled = true;
      box.classList.remove('hide');
      st.textContent = 'Uploading firmware...';
      pctEl.textContent = '0%';
      bar.style.width = '0%';

      const fd = new FormData();
      fd.append('firmware', file, file.name);

      const xhr = new XMLHttpRequest();
      xhr.open('POST', '/api/ota', true);
      xhr.timeout = 180000;
      xhr.upload.onprogress = (ev) => {
        if (ev.lengthComputable && ev.total > 0) {
          const p = Math.min(100, Math.round((ev.loaded / ev.total) * 100));
          pctEl.textContent = `${p}%`;
          bar.style.width = `${p}%`;
          st.textContent = p < 100
            ? `Uploading ${(ev.loaded / 1024).toFixed(0)} / ${(ev.total / 1024).toFixed(0)} KB...`
            : 'Verifying & writing flash...';
        }
      };
      xhr.onload = () => {
        if (xhr.status >= 200 && xhr.status < 300) {
          pctEl.textContent = '100%';
          bar.style.width = '100%';
          st.textContent = 'OTA complete! Device is rebooting — reloading in 10s...';
          toast('Firmware updated! Rebooting...');
          setTimeout(() => location.reload(), 10000);
        } else {
          st.textContent = `OTA failed (HTTP ${xhr.status}): ${xhr.responseText || 'error'}`;
          toast('OTA update failed', true);
          btn.disabled = false;
        }
      };
      xhr.onerror = xhr.ontimeout = () => {
        st.textContent = 'Upload interrupted — check WiFi connection.';
        toast('OTA upload interrupted', true);
        btn.disabled = false;
      };
      xhr.send(fd);
    };

    $('btn-reboot').onclick = async () => {
      const ok = await askModal({
        title: 'Reboot Device?',
        body: 'The ESP32-S3 controller will restart. Reconnection takes a few seconds.',
        okText: 'Reboot',
      });
      if (!ok) return;
      try {
        await api('/api/reboot', { method: 'POST', body: {} });
        toast('Rebooting device...');
      } catch (e) { toast(e.message, true); }
    };

    $('btn-freset').onclick = async () => {
      const step1 = await askModal({
        title: 'Factory Reset?',
        body: 'This will erase ALL WiFi credentials, MQTT settings, display preferences, schedules, and kWh counters.',
        okText: 'Continue',
        danger: true,
      });
      if (!step1) return;
      const step2 = await askModal({
        title: 'Confirm Factory Reset',
        body: 'This action cannot be undone. Device will reboot into SoftAP setup mode.',
        okText: 'Erase & Reboot',
        danger: true,
        match: 'RESET',
      });
      if (!step2) return;
      try {
        await api('/api/factory-reset', { method: 'POST', body: {} });
        toast('Factory reset triggered — rebooting...');
      } catch (e) { toast(e.message, true); }
    };
  }

  /* ---------- Boot ---------- */
  initTheme();
  initTabs();
  initDashboard();
  initConfigForms();
  initTasks();
  initSystem();
  connectSSE();
})();
