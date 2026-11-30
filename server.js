'use strict';

/*
 * Smart Water Level Monitoring — backend
 * - Receives HTTP telemetry from ESP32 (X-Device-Token auth)
 * - Serves the dashboard and a JSON API
 * - Simulates sensor data when no real device is present (clearly tagged)
 * - Streams live updates with Server-Sent Events
 * - Stores readings in JSON files or MongoDB (MONGODB_URI)
 */

const path = require('path');
const express = require('express');
const store = require('./lib/store');
const auth = require('./lib/auth');
const analytics = require('./lib/analytics');
const { createSimulator } = require('./lib/simulator');

const PORT = Number(process.env.PORT) || 3000;
const DEVICE_OFFLINE_AFTER_MS = 20000;
const AUTO_SIMULATE = process.env.AUTO_SIMULATE !== 'false';
const dashboardDir = path.join(__dirname, '..', 'dashboard');

const app = express();
app.disable('x-powered-by');
app.use(express.json({ limit: '64kb' }));
app.use(express.urlencoded({ extended: false }));

let latest = null;
let pumpState = 'off';
let pendingManual = null;
let holdEmpty = false; // demo: keep the tank empty until simulation is resumed
let device = { online: false, lastSeen: 0, ip: null };
const sseClients = new Set();

function deepMerge(base, patch) {
  const result = JSON.parse(JSON.stringify(base));
  for (const [key, value] of Object.entries(patch || {})) {
    if (value && typeof value === 'object' && !Array.isArray(value) &&
        result[key] && typeof result[key] === 'object') {
      result[key] = deepMerge(result[key], value);
    } else if (value !== undefined) {
      result[key] = value;
    }
  }
  return result;
}

function simulationActive() {
  const config = store.getConfig();
  if (config.device.simulation) return true;
  if (!AUTO_SIMULATE) return false;
  return Date.now() - device.lastSeen > DEVICE_OFFLINE_AFTER_MS;
}

function statusFromPct(pct, sensorOk, config) {
  if (!sensorOk || !Number.isFinite(pct)) return 'SENSOR_ERROR';
  if (pct <= config.thresholds.emptyPct) return 'EMPTY';
  if (pct < config.thresholds.lowPct) return 'LOW';
  if (pct >= config.thresholds.criticalHighPct) return 'OVERFLOW_RISK';
  if (pct >= config.thresholds.highPct) return 'HIGH';
  return 'NORMAL';
}

function computePumpCommand(levelPct, sensorOk, config, currentPump, fromSimulator) {
  const t = config.thresholds;
  if (!sensorOk || !Number.isFinite(levelPct)) return 'off'; // sensor failure: always stop
  if (levelPct >= 100) {
    // Full tank: hard cutoff, even if manual ON was requested.
    pendingManual = null;
    return 'off';
  }
  if (config.pump.mode === 'manual') {
    // A pending manual command is consumed by the real device only;
    // simulation already applies manual commands immediately.
    const command = pendingManual;
    if (!fromSimulator) pendingManual = null;
    return command || currentPump;
  }
  if (levelPct <= t.emptyPct) {
    // Empty tank: start refilling if enabled, otherwise keep dry-run lockout.
    return config.pump.refillAtEmpty ? 'on' : 'off';
  }
  if (levelPct >= t.highPct) return 'off';
  if (levelPct < t.lowPct - config.pump.hysteresisPct) return 'on';
  return currentPump; // hold inside the hysteresis band
}

function buildAlerts(reading, config) {
  const alerts = [];
  const now = Date.now();
  const add = (key, level, title, message) => alerts.push({ key, level, title, message, ts: now });

  if (!reading) return alerts;
  if (!reading.sensor_ok) {
    add('sensor', 'critical', 'Sensor failure',
      'Ultrasonic sensor is not responding. Pump has been forced OFF. Check wiring and power.');
    return alerts;
  }

  const pct = reading.level_pct;
  if (pct <= config.thresholds.emptyPct) {
    add('empty', 'critical', 'Critically low level',
      config.pump.refillAtEmpty
        ? `Tank is at or below ${config.thresholds.emptyPct}%. Auto-refill has started the pump.`
        : `Tank is at or below ${config.thresholds.emptyPct}%. Dry-run protection has locked the pump OFF.`);
  } else if (pct < config.thresholds.lowPct) {
    add('low', 'warning', 'Low water level',
      `Level is below ${config.thresholds.lowPct}%. The pump will start automatically in auto mode.`);
  }

  if (pct >= 100) {
    add('full', 'critical', 'Tank full — pump stopped',
      'The tank has reached 100%. The pump is forced OFF automatically; no manual override is allowed.');
  } else if (pct >= config.thresholds.criticalHighPct) {
    add('overflow', 'critical', 'Overflow risk',
      'Tank is at the critical high limit. Verify the float switch and stop the pump immediately.');
  } else if (pct >= config.thresholds.highPct) {
    add('high', 'warning', 'Tank almost full',
      `Level is at or above ${config.thresholds.highPct}%. The pump will stop shortly.`);
  }

  if (!alerts.length) {
    add('ok', 'info', 'All clear', 'Water level is normal and the sensor is healthy.');
  }
  return alerts;
}

function snapshot() {
  const config = store.getConfig();
  const online = device.online && Date.now() - device.lastSeen < DEVICE_OFFLINE_AFTER_MS;
  return {
    ok: true,
    serverTime: Date.now(),
    reading: latest,
    source: latest ? latest.source : (simulationActive() ? 'simulated' : 'unknown'),
    simulationActive: simulationActive(),
    device: { online, lastSeen: device.lastSeen || null, ip: device.ip },
    pump: { state: pumpState, mode: config.pump.mode },
    alerts: buildAlerts(latest, config),
    config
  };
}

function broadcast(type, payload) {
  const message = `event: ${type}\ndata: ${JSON.stringify(payload)}\n\n`;
  for (const client of sseClients) {
    try { client.write(message); } catch (error) { sseClients.delete(client); }
  }
}

async function ingest(payload, options = {}) {
  const config = store.getConfig();
  const now = Date.now();
  const ts = Number(payload.ts) || Math.floor(now / 1000);
  let sensorOk = payload.sensor_ok !== false && payload.sensor !== 'ERROR';

  const distance = Number(payload.distance_cm);
  if (!Number.isFinite(distance) || distance < 0 || distance > 600) sensorOk = false;

  const height = Number(config.tank.heightCm);
  const levelPctRaw = Number(payload.level_pct);
  const levelPct = sensorOk && Number.isFinite(levelPctRaw)
    ? Math.max(0, Math.min(100, levelPctRaw))
    : (sensorOk ? Math.max(0, Math.min(100, height - distance)) / height * 100 : NaN);
  const levelCm = sensorOk ? height * levelPct / 100 : NaN;

  let volumeL = Number(payload.volume_l);
  if (!Number.isFinite(volumeL)) {
    volumeL = config.tank.shape === 'cylindrical'
      ? Math.PI * config.tank.radiusCm ** 2 * levelCm / 1000
      : config.tank.widthCm * config.tank.lengthCm * levelCm / 1000;
  }

  const command = computePumpCommand(levelPct, sensorOk, config, pumpState, options.fromSimulator);
  pumpState = command === 'on' ? 'on' : command === 'off' ? 'off' : pumpState;

  if (!options.fromSimulator) {
    device.online = true;
    device.lastSeen = now;
    device.ip = payload.ip || device.ip;
  }

  const record = {
    ts,
    receivedAt: now,
    source: options.fromSimulator ? 'simulated' : 'esp32',
    distance_cm: Number.isFinite(distance) ? Math.round(distance * 100) / 100 : null,
    level_cm: Number.isFinite(levelCm) ? Math.round(levelCm * 100) / 100 : null,
    level_pct: Number.isFinite(levelPct) ? Math.round(levelPct * 100) / 100 : null,
    volume_l: Number.isFinite(volumeL) ? Math.round(volumeL * 100) / 100 : null,
    capacity_l: config.tank.capacityL,
    status: statusFromPct(levelPct, sensorOk, config),
    sensor_ok: sensorOk,
    pump: pumpState,
    mode: config.pump.mode,
    ip: payload.ip || (options.fromSimulator ? 'simulator' : device.ip),
    uptime_s: Number(payload.uptime_s) || 0
  };

  await store.addReading(record);
  latest = record;
  if (options.fromSimulator && simulator) simulator.setPump(pumpState);
  broadcast('status', snapshot());
  return { record, command };
}

const simulator = createSimulator({
  getConfig: () => store.getConfig(),
  ingest
});

// ------------------------------------------------------------------
// Device endpoints (token authenticated)
// ------------------------------------------------------------------
function verifyDevice(req, res, next) {
  const token = req.get('X-Device-Token');
  if (!token || token !== store.getConfig().device.token) {
    return res.status(401).json({ ok: false, error: 'Invalid device token' });
  }
  next();
}

app.get('/api/health', (req, res) => {
  res.json({ ok: true, uptime_s: Math.floor(process.uptime()), storage: store.useMongo ? 'mongodb' : 'json' });
});

app.post('/api/ingest', verifyDevice, async (req, res) => {
  try {
    const { command } = await ingest(req.body || {});
    res.json({
      ok: true,
      pumpCommand: command === 'on' || command === 'off' ? command : null,
      mode: store.getConfig().pump.mode,
      serverTime: Date.now()
    });
  } catch (error) {
    res.status(500).json({ ok: false, error: error.message });
  }
});

app.get('/api/device/config', verifyDevice, (req, res) => {
  const config = store.getConfig();
  res.json({
    tank: config.tank,
    thresholds: config.thresholds,
    pump: config.pump,
    device: config.device
  });
});

app.get('/api/device/command', verifyDevice, (req, res) => {
  res.json({ pumpCommand: pumpState, mode: store.getConfig().pump.mode });
});

// ------------------------------------------------------------------
// Web dashboard authentication
// ------------------------------------------------------------------
app.post('/api/auth/login', (req, res) => {
  const session = auth.login(req.body.username, req.body.password);
  if (!session) return res.status(401).json({ ok: false, error: 'Invalid username or password' });
  auth.issue(res, session.user);
  res.json({ ok: true, user: session.user });
});

app.post('/api/auth/logout', (req, res) => {
  auth.logout(res);
  res.json({ ok: true });
});

app.get('/api/auth/me', (req, res) => {
  const session = auth.sessionFromRequest(req);
  res.json({ authenticated: Boolean(session), user: session ? session.user : null });
});

// ------------------------------------------------------------------
// Authenticated dashboard API
// ------------------------------------------------------------------
const api = express.Router();
api.use(auth.requireAuth);

api.get('/status', (req, res) => res.json(snapshot()));

api.get('/history', async (req, res) => {
  const samples = await store.getReadings(req.query.limit || 200);
  res.json({ ok: true, count: samples.length, samples });
});

api.get('/analytics', async (req, res) => {
  const samples = await store.getReadings(5000);
  res.json({ ok: true, ...analytics.build(samples) });
});

api.get('/alerts', (req, res) => res.json({ ok: true, alerts: snapshot().alerts }));

api.get('/config', (req, res) => res.json({ ok: true, config: store.getConfig() }));

api.put('/config', async (req, res) => {
  try {
    const updated = await store.saveConfig(deepMerge(store.getConfig(), req.body || {}));
    broadcast('config', updated);
    res.json({ ok: true, config: updated });
  } catch (error) {
    res.status(500).json({ ok: false, error: error.message });
  }
});

api.post('/pump', (req, res) => {
  const command = String(req.body.command || '').toLowerCase();
  const config = store.getConfig();
  if (!['on', 'off', 'auto'].includes(command)) {
    return res.status(400).json({ ok: false, error: 'command must be on, off or auto' });
  }
  if (command === 'auto') {
    config.pump.mode = 'auto';
    pendingManual = null;
  } else {
    config.pump.mode = 'manual';
    pendingManual = command;
    simulator.setPump(command); // immediate feedback when running in simulation
    pumpState = command;
  }
  store.saveConfig(config);
  broadcast('status', snapshot());
  res.json({ ok: true, pump: pumpState, mode: config.pump.mode });
});

api.post('/simulation', (req, res) => {
  const config = store.getConfig();
  config.device.simulation = Boolean(req.body.enabled);
  if (config.device.simulation) holdEmpty = false; // resuming also refills the demo tank
  store.saveConfig(config);
  broadcast('status', snapshot());
  res.json({ ok: true, simulation: config.device.simulation });
});

// Demo control: empty the tank. The 0% reading is tagged as simulated.
// If auto-refill is enabled the pump turns ON and the simulator refills the
// tank; otherwise the tank is held empty by dry-run protection.
api.post('/simulation/empty', async (req, res) => {
  try {
    const config = store.getConfig();
    const shouldRefill = Boolean(config.pump.refillAtEmpty) && config.pump.mode === 'auto';
    holdEmpty = !shouldRefill;
    config.device.simulation = shouldRefill;
    await store.saveConfig(config);
    await ingest({
      ts: Math.floor(Date.now() / 1000),
      distance_cm: config.tank.heightCm,
      level_cm: 0,
      level_pct: 0,
      volume_l: 0,
      sensor_ok: true,
      pump: 'off',
      mode: config.pump.mode,
      ip: 'demo'
    }, { fromSimulator: true });
    res.json({ ok: true, empty: true });
  } catch (error) {
    res.status(500).json({ ok: false, error: error.message });
  }
});

api.get('/reports/csv', async (req, res) => {
  const samples = await store.getReadings(10000);
  const from = req.query.from ? Date.parse(req.query.from) : -Infinity;
  const to = req.query.to ? Date.parse(req.query.to) : Infinity;
  const rows = [['timestamp_iso', 'source', 'level_pct', 'level_cm', 'volume_l', 'distance_cm', 'status', 'sensor_ok', 'pump', 'mode']];
  for (const sample of samples.reverse()) {
    const ts = sample.receivedAt || sample.ts * 1000;
    if (ts < from || ts > to) continue;
    rows.push([
      new Date(ts).toISOString(), sample.source, sample.level_pct, sample.level_cm,
      sample.volume_l, sample.distance_cm, sample.status, sample.sensor_ok, sample.pump, sample.mode
    ]);
  }
  const csv = rows.map((row) => row.map((cell) => `"${String(cell ?? '').replace(/"/g, '""')}"`).join(',')).join('\r\n');
  res.type('text/csv').attachment(`water-usage-${new Date().toISOString().slice(0, 10)}.csv`).send(csv);
});

api.get('/stream', (req, res) => {
  res.set({
    'Content-Type': 'text/event-stream',
    'Cache-Control': 'no-cache, no-transform',
    Connection: 'keep-alive',
    'X-Accel-Buffering': 'no'
  });
  res.flushHeaders();
  res.write(`event: status\ndata: ${JSON.stringify(snapshot())}\n\n`);
  sseClients.add(res);
  const heartbeat = setInterval(() => res.write(': keep-alive\n\n'), 25000);
  req.on('close', () => {
    clearInterval(heartbeat);
    sseClients.delete(res);
  });
});

app.use('/api', api);

// ------------------------------------------------------------------
// Static dashboard
// ------------------------------------------------------------------
app.get('/vendor/chart.umd.js', (req, res) => {
  // chart.js uses an "exports" map that blocks require.resolve() on deep paths,
  // so resolve the installed file directly from node_modules.
  const chartFile = path.join(__dirname, 'node_modules', 'chart.js', 'dist', 'chart.umd.js');
  res.sendFile(chartFile, (error) => {
    if (error && !res.headersSent) {
      res.status(404).type('text/plain').send('Chart.js is not installed; run npm install.');
    }
  });
});

app.use(express.static(dashboardDir));
app.get('*', (req, res) => {
  if (req.path.startsWith('/api/')) return res.status(404).json({ ok: false, error: 'Not found' });
  res.sendFile(path.join(dashboardDir, 'index.html'));
});

// ------------------------------------------------------------------
// Optional MQTT ingestion (install `mqtt` and set MQTT_URL to enable)
// ------------------------------------------------------------------
if (process.env.MQTT_URL) {
  try {
    const mqtt = require('mqtt');
    const client = mqtt.connect(process.env.MQTT_URL);
    client.on('connect', () => {
      client.subscribe(process.env.MQTT_TOPIC || 'water-monitor/telemetry');
      console.log('[mqtt] connected');
    });
    client.on('message', async (topic, message) => {
      try {
        await ingest({ ...JSON.parse(message.toString()), source: 'esp32' });
      } catch (error) {
        console.warn('[mqtt] invalid telemetry:', error.message);
      }
    });
  } catch (error) {
    console.warn('[mqtt] MQTT_URL set but the "mqtt" package is not installed:', error.message);
  }
}

// ------------------------------------------------------------------
// Start
// ------------------------------------------------------------------
(async () => {
  await store.init();
  app.listen(PORT, () => {
    console.log(`Smart Water Level Monitoring backend: http://localhost:${PORT}`);
    console.log(`Login: ${auth.USERNAME} / ${process.env.ADMIN_PASSWORD || 'admin'} (change via env in production)`);
    console.log(`Device token: ${store.getConfig().device.token} (set DEVICE_TOKEN / update Settings)`);
    console.log(`Storage: ${store.useMongo ? 'MongoDB' : 'JSON files in ./data'}`);
    console.log(`Simulation mode: ${simulationActive() ? 'ACTIVE (no real device seen)' : 'idle (real device online)'}`);
  });

  simulator.step(); // seed an initial simulated reading for the dashboard
  setInterval(() => { if (simulationActive() && !holdEmpty) simulator.step(); }, 2000).unref();
})();
