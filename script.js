/*
 * AquaWatch dashboard client.
 * Talks to the Express backend. Live ESP32 data and simulated data are
 * always clearly distinguished via the `source` field.
 */

'use strict';

const $ = (id) => document.getElementById(id);
const CIRCUMFERENCE = 2 * Math.PI * 52;
const charts = {};
let chartReady = false;
let eventStream = null;

async function api(path, options = {}) {
  const response = await fetch(path, {
    cache: 'no-store',
    headers: options.body ? { 'Content-Type': 'application/json' } : {},
    ...options
  });
  let data;
  try { data = await response.json(); } catch (error) { data = {}; }
  if (!response.ok || data.ok === false) {
    throw new Error(data.error || `HTTP ${response.status}`);
  }
  return data;
}

function formatTime(value) {
  if (!value) return '—';
  return new Date(value).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' });
}

function formatDuration(seconds) {
  if (!seconds && seconds !== 0) return '—';
  const hours = Math.floor(seconds / 3600);
  const minutes = Math.floor((seconds % 3600) / 60);
  return hours ? `${hours}h ${minutes}m` : `${minutes}m`;
}

// ------------------------------------------------------------------
// Threshold sound alerts — two clearly different dog barks:
//   50%: short, bright "woof woof"
//   90%: deep, urgent "WOOF... WOOF... WOOF" with a low growl
// Sounds are synthesised with Web Audio — no audio files are needed.
// ------------------------------------------------------------------
const SoundAlerts = (() => {
  let ctx = null;
  let enabled = localStorage.getItem('aquawatch.sound') === 'on';
  let lastPct = null;
  let midArmed = false;
  let highArmed = false;

  function context() {
    if (!ctx) {
      const AudioContextClass = window.AudioContext || window.webkitAudioContext;
      if (!AudioContextClass) return null;
      ctx = new AudioContextClass();
    }
    if (ctx.state === 'suspended') ctx.resume();
    return ctx;
  }

  function noiseBurst(at, duration) {
    const length = Math.floor(ctx.sampleRate * duration);
    const buffer = ctx.createBuffer(1, length, ctx.sampleRate);
    const data = buffer.getChannelData(0);
    for (let i = 0; i < length; i++) data[i] = (Math.random() * 2 - 1) * (1 - i / length);
    const source = ctx.createBufferSource();
    source.buffer = buffer;
    return source;
  }

  function bark(at, options = {}) {
    const {
      startFreq = 240, endFreq = 95, duration = 0.19,
      volume = 0.3, noiseCutoff = 1100, noiseAmount = 0.14
    } = options;
    const osc = ctx.createOscillator();
    const gain = ctx.createGain();
    osc.type = 'sawtooth';
    osc.frequency.setValueAtTime(startFreq, at);
    osc.frequency.exponentialRampToValueAtTime(endFreq, at + duration * 0.85);
    gain.gain.setValueAtTime(0.0001, at);
    gain.gain.exponentialRampToValueAtTime(volume, at + 0.02);
    gain.gain.exponentialRampToValueAtTime(0.0001, at + duration);
    osc.connect(gain).connect(ctx.destination);

    const noise = noiseBurst(at, duration);
    const filter = ctx.createBiquadFilter();
    filter.type = 'lowpass';
    filter.frequency.value = noiseCutoff;
    const noiseGain = ctx.createGain();
    noiseGain.gain.setValueAtTime(noiseAmount, at);
    noiseGain.gain.exponentialRampToValueAtTime(0.0001, at + duration);
    noise.connect(filter).connect(noiseGain).connect(ctx.destination);

    osc.start(at);
    osc.stop(at + duration + 0.01);
    noise.start(at);
    noise.stop(at + duration + 0.01);
  }

  function growl(at, duration) {
    const osc = ctx.createOscillator();
    const filter = ctx.createBiquadFilter();
    const gain = ctx.createGain();
    osc.type = 'square';
    osc.frequency.setValueAtTime(78, at);
    osc.frequency.linearRampToValueAtTime(62, at + duration);
    filter.type = 'lowpass';
    filter.frequency.value = 320;
    gain.gain.setValueAtTime(0.0001, at);
    gain.gain.exponentialRampToValueAtTime(0.12, at + 0.1);
    gain.gain.setValueAtTime(0.1, at + duration - 0.12);
    gain.gain.exponentialRampToValueAtTime(0.0001, at + duration);
    osc.connect(filter).connect(gain).connect(ctx.destination);
    osc.start(at);
    osc.stop(at + duration);
  }

  function playHalfBark() {
    const audio = context();
    if (!audio || !enabled) return;
    bark(audio.currentTime);
    bark(audio.currentTime + 0.3);
  }

  function playHighBark() {
    const audio = context();
    if (!audio || !enabled) return;
    const at = audio.currentTime;
    growl(at, 1.35);
    [0, 0.45, 0.9].forEach((offset) => {
      bark(at + offset, {
        startFreq: 155, endFreq: 60, duration: 0.32,
        volume: 0.34, noiseCutoff: 580, noiseAmount: 0.2
      });
    });
  }

  function observe(pct) {
    if (!Number.isFinite(pct)) return;
    if (lastPct === null) {
      // First reading establishes a baseline — no surprise sound on page load.
      lastPct = pct;
      midArmed = pct < 50;
      highArmed = pct < 90;
      return;
    }
    if (pct >= 50 && midArmed) { playHalfBark(); midArmed = false; }
    if (pct >= 90 && highArmed) { playHighBark(); highArmed = false; }
    if (pct < 48) midArmed = true;   // hysteresis re-arms after the level drops
    if (pct < 88) highArmed = true;
    lastPct = pct;
  }

  function renderButton() {
    const button = $('soundToggle');
    if (!button) return;
    button.textContent = enabled ? 'Sound on' : 'Sound off';
    button.classList.toggle('is-on', enabled);
    button.setAttribute('aria-pressed', String(enabled));
  }

  function setEnabled(value) {
    enabled = Boolean(value);
    localStorage.setItem('aquawatch.sound', enabled ? 'on' : 'off');
    if (enabled) context();  // AudioContext must start from a user gesture
    renderButton();
  }

  const button = $('soundToggle');
  if (button) button.addEventListener('click', () => setEnabled(!enabled));
  renderButton();

  return { observe, setEnabled, get enabled() { return enabled; } };
})();

// ------------------------------------------------------------------
// Charts (Chart.js when installed, lightweight canvas fallback otherwise)
// ------------------------------------------------------------------
async function ensureChart() {
  if (window.Chart) { chartReady = true; return; }
  try {
    await new Promise((resolve, reject) => {
      const script = document.createElement('script');
      script.src = '/vendor/chart.umd.js';
      script.onload = resolve;
      script.onerror = reject;
      document.head.appendChild(script);
    });
    chartReady = Boolean(window.Chart);
  } catch (error) {
    chartReady = false;
  }
}

function fallbackDraw(canvas, values, kind) {
  const ctx = canvas.getContext('2d');
  const rect = canvas.getBoundingClientRect();
  if (!rect.width || !rect.height) return;
  const dpr = window.devicePixelRatio || 1;
  canvas.width = Math.round(rect.width * dpr);
  canvas.height = Math.round(rect.height * dpr);
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, rect.width, rect.height);

  const pad = { l: 38, r: 12, t: 12, b: 24 };
  const width = rect.width - pad.l - pad.r;
  const height = rect.height - pad.t - pad.b;
  const max = kind === 'line' ? 100 : Math.max(1, ...values) * 1.15;

  ctx.font = '10px system-ui, sans-serif';
  ctx.textBaseline = 'middle';
  ctx.textAlign = 'right';
  for (let i = 0; i <= 4; i++) {
    const y = pad.t + height * (i / 4);
    ctx.strokeStyle = '#dbeafe';
    ctx.beginPath(); ctx.moveTo(pad.l, y); ctx.lineTo(pad.l + width, y); ctx.stroke();
    ctx.fillStyle = '#64748b';
    ctx.fillText(String(Math.round(max * (1 - i / 4))), pad.l - 7, y);
  }

  if (!values.length) return;
  const step = values.length > 1 ? width / (values.length - 1) : 0;
  const point = (value, index) => ({
    x: pad.l + (kind === 'line' ? step * index : width * (index + 0.5) / values.length),
    y: pad.t + height * (1 - (value || 0) / max)
  });

  if (kind === 'line') {
    ctx.beginPath();
    values.forEach((value, index) => {
      const p = point(value, index);
      if (index === 0) ctx.moveTo(p.x, p.y); else ctx.lineTo(p.x, p.y);
    });
    ctx.strokeStyle = '#2563eb'; ctx.lineWidth = 2; ctx.stroke();
  } else {
    const barWidth = Math.max(2, width / values.length * 0.7);
    values.forEach((value, index) => {
      const p = point(value, index);
      ctx.fillStyle = '#3b82f6';
      ctx.fillRect(p.x - barWidth / 2, p.y, barWidth, pad.t + height - p.y);
    });
  }
}

function drawChart(id, labels, values, kind) {
  const canvas = $(id);
  if (!canvas) return;
  if (charts[id]) { charts[id].destroy(); delete charts[id]; }

  if (chartReady && window.Chart) {
    charts[id] = new window.Chart(canvas.getContext('2d'), {
      type: kind,
      data: {
        labels,
        datasets: [{
          label: kind === 'line' ? 'Level %' : 'Litres',
          data: values,
          borderColor: '#2563eb',
          backgroundColor: kind === 'line' ? 'rgba(37,99,235,.12)' : 'rgba(59,130,246,.75)',
          fill: kind === 'line',
          tension: kind === 'line' ? 0.3 : 0,
          pointRadius: 0,
          borderRadius: kind === 'bar' ? 5 : 0
        }]
      },
      options: {
        responsive: true,
        maintainAspectRatio: false,
        animation: false,
        plugins: { legend: { display: false } },
        scales: {
          y: {
            beginAtZero: true,
            suggestedMax: kind === 'line' ? 100 : undefined,
            grid: { color: '#e8f0fb' }
          },
          x: { grid: { display: false }, ticks: { maxTicksLimit: 8 } }
        }
      }
    });
  } else {
    fallbackDraw(canvas, values, kind);
  }
}

// ------------------------------------------------------------------
// Rendering
// ------------------------------------------------------------------
function renderSnapshot(snapshot) {
  const reading = snapshot.reading;
  const pct = reading && Number.isFinite(reading.level_pct) ? reading.level_pct : null;
  SoundAlerts.observe(pct);
  const status = reading ? reading.status : 'NO_DATA';
  const statusLabel = status.replace(/_/g, ' ');

  $('lastUpdated').textContent = formatTime(snapshot.serverTime);
  $('statusBadge').textContent = statusLabel;
  $('statusBadge').dataset.status = status;
  $('levelState').textContent = statusLabel.toLowerCase();

  const gauge = $('gaugeProgress');
  gauge.style.strokeDasharray = `${CIRCUMFERENCE * (pct || 0) / 100} ${CIRCUMFERENCE}`;
  gauge.style.stroke = status === 'NORMAL' ? '#2563eb'
    : (status === 'LOW' || status === 'HIGH') ? '#d97706' : '#dc2626';
  $('levelPct').textContent = pct === null ? '--' : pct.toFixed(1);
  $('tankWater').style.height = `${pct || 0}%`;
  $('tankShell').dataset.status = status;

  const num = (value, digits = 1, suffix = '') => Number.isFinite(value) ? `${Number(value).toFixed(digits)}${suffix}` : '—';
  $('levelCm').textContent = num(reading?.level_cm, 1, ' cm');
  $('distanceCm').textContent = num(reading?.distance_cm, 1, ' cm');
  $('volumeL').textContent = num(reading?.volume_l, 0, ' L');
  $('capacityL').textContent = num(reading?.capacity_l, 0, ' L');

  const source = snapshot.source;
  const badge = $('sourceBadge');
  badge.textContent = source === 'esp32' ? 'LIVE · ESP32'
    : source === 'simulated' ? 'SIMULATED DATA' : 'NO DATA';
  badge.className = `source-badge source-badge--${source === 'esp32' ? 'esp' : source === 'simulated' ? 'sim' : 'unknown'}`;
  $('simNotice').hidden = source !== 'simulated';
  $('dataSource').textContent = source === 'esp32' ? 'Real ESP32 sensor' : source === 'simulated' ? 'Backend simulation' : '—';

  $('sensorBadge').textContent = reading?.sensor_ok ? 'HEALTHY' : 'ERROR';
  $('sensorBadge').dataset.status = reading?.sensor_ok ? 'NORMAL' : 'SENSOR_ERROR';
  $('deviceState').textContent = snapshot.device.online ? 'Online' : 'Offline (no live device)';
  $('deviceIp').textContent = snapshot.device.ip || '—';
  $('deviceSeen').textContent = formatTime(snapshot.device.lastSeen);
  $('deviceUptime').textContent = formatDuration(reading?.uptime_s);

  $('pumpBadge').textContent = (snapshot.pump.state || 'off').toUpperCase();
  $('pumpBadge').className = `pump-badge pump-badge--${snapshot.pump.state}`;
  $('modeLabel').textContent = snapshot.pump.mode === 'auto' ? 'Auto' : 'Manual override';
  $('pumpHint').textContent = snapshot.pump.mode === 'auto'
    ? (snapshot.config.pump.refillAtEmpty
      ? 'Auto mode turns the pump ON at 0% to refill, and OFF at 100%.'
      : 'Auto mode starts the pump below the low threshold and stops it at the high threshold.')
    : 'Manual mode holds your chosen state until Auto mode is restored.';
  document.querySelectorAll('[data-pump]').forEach((button) => {
    const active = button.dataset.pump === 'auto'
      ? snapshot.pump.mode === 'auto'
      : snapshot.pump.mode === 'manual' && button.dataset.pump === snapshot.pump.state;
    button.classList.toggle('is-active', active);
  });

  const alerts = snapshot.alerts || [];
  $('alertCount').textContent = String(alerts.length);
  $('alertList').replaceChildren(...alerts.map((alert) => {
    const item = document.createElement('li');
    item.className = `alert alert--${alert.level}`;
    const title = document.createElement('strong');
    title.textContent = alert.title;
    const message = document.createElement('small');
    message.textContent = alert.message;
    item.append(title, message);
    return item;
  }));
}

async function refreshStatus() {
  try {
    renderSnapshot(await api('/api/status'));
  } catch (error) {
    console.warn('Status refresh failed:', error.message);
  }
}

async function loadHistory() {
  try {
    const { samples } = await api('/api/history?limit=100');
    const body = $('historyBody');
    if (!samples.length) {
      body.innerHTML = '<tr><td colspan="7" class="muted">No readings yet.</td></tr>';
      return;
    }
    body.replaceChildren(...samples.slice(0, 60).map((sample) => {
      const row = document.createElement('tr');
      const cells = [
        formatTime(sample.receivedAt || sample.ts * 1000),
        sample.source,
        Number.isFinite(sample.level_pct) ? `${sample.level_pct.toFixed(1)}%` : '—',
        Number.isFinite(sample.distance_cm) ? `${sample.distance_cm.toFixed(1)} cm` : '—',
        Number.isFinite(sample.volume_l) ? `${sample.volume_l.toFixed(0)} L` : '—',
        sample.status,
        sample.pump
      ];
      cells.forEach((value, index) => {
        const cell = document.createElement('td');
        if (index === 1) {
          const tag = document.createElement('span');
          tag.className = `tag ${sample.source === 'simulated' ? 'tag--sim' : ''}`;
          tag.textContent = value;
          cell.appendChild(tag);
        } else {
          cell.textContent = value;
        }
        row.appendChild(cell);
      });
      return row;
    }));

    const recent = [...samples].reverse().slice(-40);
    drawChart('historyChart', recent.map((s) => formatTime(s.receivedAt || s.ts * 1000)),
      recent.map((s) => s.level_pct), 'line');
  } catch (error) {
    console.warn('History refresh failed:', error.message);
  }
}

async function loadAnalytics() {
  try {
    const data = await api('/api/analytics');
    const renderSeries = (id, series) => drawChart(id, series.map((s) => s.label),
      series.map((s) => s.usedL), 'bar');
    renderSeries('dailyChart', data.daily);
    renderSeries('weeklyChart', data.weekly);
    renderSeries('monthlyChart', data.monthly);
    $('totalUsed').textContent = `${data.totals.usedL} L`;
    $('totalAdded').textContent = `${data.totals.addedL} L`;
    $('totalPump').textContent = `${data.totals.pumpMinutes} min`;
  } catch (error) {
    console.warn('Analytics refresh failed:', error.message);
  }
}

async function loadSettings() {
  try {
    const { config } = await api('/api/config');
    $('tankShape').value = config.tank.shape;
    $('tankHeight').value = config.tank.heightCm;
    $('tankWidth').value = config.tank.widthCm;
    $('tankLength').value = config.tank.lengthCm;
    $('tankRadius').value = config.tank.radiusCm;
    $('emptyPct').value = config.thresholds.emptyPct;
    $('lowPct').value = config.thresholds.lowPct;
    $('highPct').value = config.thresholds.highPct;
    $('criticalHighPct').value = config.thresholds.criticalHighPct;
    $('deviceToken').value = config.device.token;
    $('postInterval').value = config.device.postIntervalMs;
    $('forceSimulation').checked = Boolean(config.device.simulation);
    $('refillAtEmpty').checked = Boolean(config.pump.refillAtEmpty);
    toggleShape();
  } catch (error) {
    console.warn('Settings load failed:', error.message);
  }
}

function toggleShape() {
  const cylindrical = $('tankShape').value === 'cylindrical';
  $('rectFields').hidden = cylindrical;
  $('cylFields').hidden = !cylindrical;
  $('tankWidth').required = !cylindrical;
  $('tankLength').required = !cylindrical;
  $('tankRadius').required = cylindrical;
}

// ------------------------------------------------------------------
// Navigation & events
// ------------------------------------------------------------------
document.querySelectorAll('.nav-link').forEach((button) => {
  button.addEventListener('click', () => {
    document.querySelectorAll('.nav-link').forEach((item) => {
      item.classList.toggle('active', item === button);
      item.setAttribute('aria-selected', String(item === button));
    });
    const section = button.dataset.section;
    ['overview', 'history', 'analytics', 'settings'].forEach((name) => {
      $(`${name}Section`).hidden = name !== section;
    });
    if (section === 'history' || section === 'analytics') {
      ensureChart().then(() => {
        if (section === 'history') loadHistory();
        if (section === 'analytics') loadAnalytics();
      });
    }
    if (section === 'settings') loadSettings();
  });
});

document.querySelectorAll('[data-pump]').forEach((button) => {
  button.addEventListener('click', async () => {
    try {
      await api('/api/pump', { method: 'POST', body: JSON.stringify({ command: button.dataset.pump }) });
      refreshStatus();
    } catch (error) {
      console.warn('Pump command failed:', error.message);
    }
  });
});

$('logoutBtn').addEventListener('click', async () => {
  await api('/api/auth/logout', { method: 'POST' });
  if (eventStream) eventStream.close();
  $('appView').hidden = true;
  $('loginView').hidden = false;
});

$('downloadCsv').addEventListener('click', () => { window.location.href = '/api/reports/csv'; });

$('emptyTankBtn').addEventListener('click', async () => {
  try {
    await api('/api/simulation/empty', { method: 'POST' });
    refreshStatus();
    loadSettings();
    if (!$('historySection').hidden) loadHistory();
  } catch (error) {
    console.warn('Empty tank failed:', error.message);
  }
});

$('refillTankBtn').addEventListener('click', async () => {
  try {
    await api('/api/simulation', { method: 'POST', body: JSON.stringify({ enabled: true }) });
    refreshStatus();
    loadSettings();
  } catch (error) {
    console.warn('Refill failed:', error.message);
  }
});

$('tankShape').addEventListener('change', toggleShape);

$('settingsForm').addEventListener('submit', async (event) => {
  event.preventDefault();
  const payload = {
    tank: {
      shape: $('tankShape').value,
      heightCm: Number($('tankHeight').value),
      widthCm: Number($('tankWidth').value),
      lengthCm: Number($('tankLength').value),
      radiusCm: Number($('tankRadius').value)
    },
    thresholds: {
      emptyPct: Number($('emptyPct').value),
      lowPct: Number($('lowPct').value),
      highPct: Number($('highPct').value),
      criticalHighPct: Number($('criticalHighPct').value)
    },
    pump: {
      refillAtEmpty: $('refillAtEmpty').checked
    },
    device: {
      token: $('deviceToken').value.trim(),
      postIntervalMs: Number($('postInterval').value),
      simulation: $('forceSimulation').checked
    }
  };
  try {
    await api('/api/config', { method: 'PUT', body: JSON.stringify(payload) });
    $('settingsResult').hidden = false;
    setTimeout(() => { $('settingsResult').hidden = true; }, 3000);
    refreshStatus();
  } catch (error) {
    $('settingsResult').textContent = `Save failed: ${error.message}`;
    $('settingsResult').hidden = false;
  }
});

$('loginForm').addEventListener('submit', async (event) => {
  event.preventDefault();
  $('loginError').hidden = true;
  try {
    await api('/api/auth/login', {
      method: 'POST',
      body: JSON.stringify({ username: $('username').value, password: $('password').value })
    });
    startApp();
  } catch (error) {
    $('loginError').textContent = error.message;
    $('loginError').hidden = false;
  }
});

window.addEventListener('resize', () => {
  if (!$('historySection').hidden) loadHistory();
  if (!$('analyticsSection').hidden) loadAnalytics();
});

// ------------------------------------------------------------------
// Startup
// ------------------------------------------------------------------
function startApp() {
  $('loginView').hidden = true;
  $('appView').hidden = false;
  refreshStatus();
  loadSettings();
  ensureChart();  // preload Chart.js; sections load their charts when opened
  if (eventStream) eventStream.close();
  eventStream = new EventSource('/api/stream');
  eventStream.addEventListener('status', (event) => {
    try { renderSnapshot(JSON.parse(event.data)); } catch (error) { console.warn(error); }
  });
  eventStream.addEventListener('config', () => loadSettings());
}

(async () => {
  try {
    const me = await api('/api/auth/me');
    if (me.authenticated) startApp();
  } catch (error) {
    console.warn('Auth check failed:', error.message);
  }
  setInterval(() => {
    if (!document.hidden && !$('appView').hidden) refreshStatus();
  }, 15000);
})();
