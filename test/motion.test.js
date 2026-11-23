'use strict';
// Tests for the camera (web/motion.js): the exercise model, automatic tracking, rep counting
// (including on real MediaPipe recordings in ml/data, skipped when they are not on the machine),
// smoothing, posture and form checks.
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const path = require('node:path');
const poses = require('../web/poses');
const motion = require('../web/motion');
const { dataset, evaluate, CLASSES } = require('../ml/train');

const model = JSON.parse(fs.readFileSync(path.join(__dirname, '..', 'web', 'model', 'exercise-model.json'), 'utf8'));

test('the shipped model covers every exercise plus "Not exercising"', () => {
  assert.deepEqual(model.classes, CLASSES);
  assert.equal(model.classes.length, Object.keys(poses.EXERCISES).length + 1);
  assert.equal(model.mean.length, motion.CHANNELS.length * motion.STATS.length);
});

test('the shipped model classifies fresh synthetic windows it never saw', () => {
  const { X, Y } = dataset(777, 25);
  const { accuracy } = evaluate(model, X, Y);
  assert.ok(accuracy >= 0.9, `accuracy ${accuracy}`);
});

// The held-out MediaPipe recordings (ml/data: runs e, f and g) were made with a local capture
// tool and are not in the repository (.gitignore excludes data/). Without them the tests that
// need them are skipped, with the reason shown, instead of failing on a missing folder.
const HELD_OUT = path.join(__dirname, '..', 'ml', 'data');
const needsHeldOut = fs.existsSync(HELD_OUT) && fs.readdirSync(HELD_OUT).some((n) => /-g1\.json$/.test(n))
  ? {}
  : { skip: 'held-out recordings are not on this machine (ml/data, not in the repository)' };

test('the shipped model classifies real MediaPipe output it was not trained on', needsHeldOut, () => {
  const { windows } = require('../ml/recordings');
  // Run "f": camera angles, tempo and range never trained on, including side-on and from behind.
  const all = windows('f', CLASSES, { step: 250 });
  assert.ok(all.X.length > 500, 'held-out MediaPipe recordings are missing');
  assert.ok(evaluate(model, all.X, all.Y).accuracy >= 0.78, 'held-out accuracy');
  // Run "g": facing the camera, as a phone or laptop on a table would be.
  const facing = windows('g', CLASSES, { step: 250 });
  const { accuracy } = evaluate(model, facing.X, facing.Y);
  assert.ok(accuracy >= 0.9, `facing-camera accuracy ${accuracy}`);
});

test('real people (from held-out photos) holding still are not mistaken for exercising', needsHeldOut, () => {
  const stills = require('../ml/stills');
  const { test: photos } = stills.split(stills.load());
  assert.ok(photos.length >= 20, 'held-out photo measurements are missing');
  const jitter = stills.jitterModel();
  let a = 3, ok = 0, n = 0;
  const rng = () => ((a = (a * 1664525 + 1013904223) >>> 0) / 4294967296);
  for (const s of photos) {
    for (let k = 0; k < 5; k++) {
      const p = motion.predict(model, stills.holdStill(s, jitter, rng));
      if (model.classes[p.indexOf(Math.max(...p))] === motion.IDLE) ok++;
      n++;
    }
  }
  assert.ok(ok / n >= 0.9, `${ok} of ${n} called "Not exercising"`);
});

// The facing-the-camera recordings played back to back as one workout.
const WORKOUT = ['bicep-curl-g1', 'not-exercising-g2', 'sit-to-stand-g1', 'lateral-arm-raise-g1', 'treadmill-walk-g1', 'wall-push-up-g1', 'seated-knee-extension-g1', 'standing-hip-abduction-g1', 'stretching-g1', 'recumbent-bike-g1', 'heel-raise-g1'];

test('automatic tracking recognises each exercise in a continuous workout and counts it', needsHeldOut, () => {
  const dir = path.join(__dirname, '..', 'ml', 'data');
  const tracker = new motion.AutoTracker(model);
  const switches = new Set(), labels = [];
  let offset = 0, expectedReps = 0;
  const timed = {};
  for (const name of WORKOUT) {
    const rec = JSON.parse(fs.readFileSync(path.join(dir, `${name}.json`), 'utf8'));
    labels.push(rec.label);
    const t0 = rec.times[0], span = rec.times[rec.times.length - 1] - t0;
    if (motion.SIGNALS[rec.label]) expectedReps += Math.floor(span / 1000 / rec.cycle);
    else if (rec.label !== motion.IDLE) timed[rec.label] = span / 1000;
    rec.frames.forEach((f, i) => {
      for (const ev of tracker.update(f, offset + rec.times[i] - t0)) if (ev.type === 'switch') switches.add(ev.exercise);
    });
    offset += span + 500;
  }
  for (const name of labels) if (name !== motion.IDLE) assert.ok(switches.has(name), `${name} was never recognised`);
  for (const name of Object.keys(tracker.tallies)) assert.ok(labels.includes(name), `${name} was detected but never done`);
  const reps = Object.entries(tracker.tallies).filter(([k]) => motion.SIGNALS[k]).reduce((a, [, t]) => a + t.reps, 0);
  assert.ok(reps >= expectedReps * 0.8 && reps <= expectedReps * 1.2, `${reps} reps counted, about ${expectedReps} done`);
  for (const [name, secs] of Object.entries(timed)) assert.ok(tracker.tallies[name].seconds >= secs * 0.8, `${name}: ${tracker.tallies[name].seconds}s of ${secs}s`);
});

test('a brief misdetection while changing exercise does not keep its reps', () => {
  const fakeModel = { classes: ['A', 'B', motion.IDLE] };
  const tracker = new motion.AutoTracker(fakeModel);
  // Drive decide() directly with labelled predictions.
  const feed = (label, t) => {
    tracker.pred = { label, prob: 0.9 };
    tracker.history.push(tracker.pred);
    const events = [];
    tracker.decide(t, events);
    return events;
  };
  feed('A', 0); feed('A', 500); feed('A', 1000); // A confirmed at 1 s
  tracker.count('A', { type: 'rep', quality: 80, tempo: 2000, rom: 60 }, []);
  feed('B', 1500); feed('B', 2000);
  const ev = feed('B', 2500); // B confirmed 1.5 s after A: A was a misfire
  assert.ok(ev.some((e) => e.type === 'retract' && e.exercise === 'A' && e.reps === 1));
  assert.equal(tracker.tallies.A, undefined);
  assert.equal(tracker.current, 'B');
});

test('the camera rep counter counts real MediaPipe reps without double counting', needsHeldOut, () => {
  const dir = path.join(__dirname, '..', 'ml', 'data');
  let found = 0, expected = 0;
  for (const f of fs.readdirSync(dir).filter((n) => /-g1.json$/.test(n))) {
    const rec = JSON.parse(fs.readFileSync(path.join(dir, f), 'utf8'));
    if (!motion.SIGNALS[rec.label]) continue;
    for (const turn of new Set(rec.yaw)) {
      const idx = rec.yaw.map((v, i) => (v === turn ? i : -1)).filter((i) => i >= 0);
      const rc = new motion.RepCounter(rec.label);
      let reps = 0;
      for (const i of idx) {
        const ev = rc.update(rec.frames[i], rec.times[i]);
        if (ev && ev.type === 'rep') reps++;
      }
      const exp = Math.floor((rec.times[idx[idx.length - 1]] - rec.times[idx[0]]) / 1000 / rec.cycle);
      assert.ok(reps <= exp + 1, `${rec.label}: counted ${reps} for ${exp} reps`);
      found += Math.min(reps, exp);
      expected += exp;
    }
  }
  assert.ok(found / expected >= 0.85, `found ${found} of ${expected}`);
});

// Mirror a skeleton left-to-right (as if the other leg or arm were used).
function mirrored(P) {
  const out = {};
  for (const [k, v] of Object.entries(P)) {
    const other = k.endsWith('L') ? `${k.slice(0, -1)}R` : `${k.slice(0, -1)}L`;
    out[other] = [-v[0], v[1], v[2]];
  }
  return out;
}

test('features do not depend on which side moves or where the camera stands', () => {
  const frames = [], framesMirror = [], framesTurned = [], times = [];
  const turn = (v) => [v[0] * Math.cos(1.1) + v[2] * Math.sin(1.1), v[1], -v[0] * Math.sin(1.1) + v[2] * Math.cos(1.1)];
  for (let i = 0; i < 40; i++) {
    const p = 0.5 - 0.5 * Math.cos((i / 40) * 2 * Math.PI);
    const pts = motion.pointsFromJoints(poses.joints(poses.EXERCISES['Seated knee extension'](p, i / 20)));
    frames.push(motion.frameAngles(pts));
    framesMirror.push(motion.frameAngles(mirrored(pts)));
    framesTurned.push(motion.frameAngles(Object.fromEntries(Object.entries(pts).map(([k, v]) => [k, turn(v)]))));
    times.push(i * 50);
  }
  const a = motion.windowFeatures(frames, times), b = motion.windowFeatures(framesMirror, times), c = motion.windowFeatures(framesTurned, times);
  a.forEach((v, i) => {
    assert.ok(Math.abs(v - b[i]) < 1e-6, `mirror differs at ${model.features[i]}`);
    // heel2d is measured in the picture, so it is meant to change with the camera angle.
    if (!model.features[i].startsWith('heel2d')) assert.ok(Math.abs(v - c[i]) < 1e-6, `rotation differs at ${model.features[i]}`);
  });
});

test('MediaPipe landmarks map onto the same points (y flipped to up)', () => {
  const world = Array.from({ length: 33 }, (_, i) => ({ x: i, y: -i, z: 0.5 }));
  const P = motion.pointsFromLandmarks(world);
  assert.deepEqual(P.knL, [25, 25, 0.5]);
  assert.deepEqual(P.toR, [32, 32, 0.5]);
});

function runReps(exercise, amp, noise, seed = 3) {
  let s = seed;
  const rnd = () => (s = (s * 1103515245 + 12345) % 2147483648) / 2147483648;
  const g = () => (rnd() + rnd() + rnd() + rnd() - 2) * 1.2;
  const rc = new motion.RepCounter(exercise);
  let reps = 0, partials = 0;
  const roms = [];
  const fps = 20, period = 3, n = 8;
  for (let i = 0; i < fps * (2 + n * period); i++) {
    const t = i / fps, k = t - 1, ph = k % period;
    const p = k > 0 && k < n * period && ph < period * 0.75 ? amp * (0.5 - 0.5 * Math.cos((2 * Math.PI * ph) / (period * 0.75))) : 0;
    const pts = {};
    for (const [key, v] of Object.entries(motion.pointsFromJoints(poses.joints(poses.EXERCISES[exercise](p, t))))) pts[key] = v.map((x) => x + noise * g());
    const ev = rc.update(motion.frameAngles(pts), t * 1000);
    if (ev && ev.type === 'rep') {
      reps++;
      roms.push(ev.rom);
    } else if (ev) partials++;
  }
  return { reps, partials, rom: roms.length ? roms.reduce((a, b) => a + b) / roms.length : 0 };
}

test('the camera rep counter counts full reps and rejects shallow ones', () => {
  for (const ex of Object.keys(motion.SIGNALS)) {
    const full = runReps(ex, 1, 0.01);
    assert.equal(full.reps, 8, `${ex}: full reps`);
    // Shallow: a third of the counting target (targets are set in MediaPipe's units).
    const amp = Math.min(0.35, (0.33 * motion.SIGNALS[ex].target) / full.rom);
    assert.equal(runReps(ex, amp, 0.01).reps, 0, `${ex}: shallow reps must not count`);
  }
});

test('databases from before camera tracking are migrated, keeping their sets', () => {
  const { open, seed } = require('../server/db');
  const file = path.join(require('node:os').tmpdir(), `doseloop-migrate-${process.pid}.db`);
  const clean = () => [file, `${file}-wal`, `${file}-shm`].forEach((f) => fs.rmSync(f, { force: true }));
  clean();
  // Build a seeded database, then put session_sets back to the old three-source definition.
  let db = open(file);
  seed(db);
  const before = db.prepare('SELECT COUNT(*) AS n FROM session_sets').get().n;
  const oldSql = db.prepare("SELECT sql FROM sqlite_master WHERE name = 'session_sets'").get().sql.replace("'device','sim','camera','manual'", "'device','sim','manual'");
  db.exec(`PRAGMA foreign_keys = OFF; BEGIN; CREATE TABLE ss_copy AS SELECT * FROM session_sets; DROP TABLE session_sets; ${oldSql}; INSERT INTO session_sets SELECT * FROM ss_copy; DROP TABLE ss_copy; COMMIT; PRAGMA foreign_keys = ON;`);
  assert.throws(() => db.prepare("INSERT INTO session_sets (session_id, exercise_id, set_no, target, done, source) VALUES (1, 1, 9, 10, 10, 'camera')").run());
  db.close();

  db = open(file);
  assert.equal(db.prepare('SELECT COUNT(*) AS n FROM session_sets').get().n, before);
  db.prepare("INSERT INTO session_sets (session_id, exercise_id, set_no, target, done, source) VALUES (1, 1, 9, 10, 10, 'camera')").run();
  assert.equal(db.prepare("SELECT COUNT(*) AS n FROM session_sets WHERE source = 'camera'").get().n, 1);
  assert.ok(db.prepare("SELECT 1 FROM sqlite_master WHERE name = 'idx_sets_session'").get());
  db.close();
  clean();
});

test('the Vercel entry point serves the API from a seeded in-memory database', async () => {
  const handler = require('../api/index.js');
  const server = http.createServer(handler);
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const base = `http://127.0.0.1:${server.address().port}`;
  try {
    const stats = await (await fetch(`${base}/api/stats`)).json();
    // Vercel delivers /api/participants/1 as /api/index?__path=participants/1.
    const p = await (await fetch(`${base}/api/index?__path=participants/1`)).json();
    assert.equal(p.participant.id, 1);
    assert.equal(handler.originalUrl('/api/index?__path=participants%2F2%2Fexport.csv&x=1'), '/api/participants/2/export.csv?x=1');
    assert.equal(handler.originalUrl('/api/stats'), '/api/stats');
    assert.equal(stats.enrolled, 11);
    // Vercel hands over an already-parsed body as req.body.
    const res = await new Promise((resolve) => {
      const req = Object.assign(new (require('node:events'))(), { method: 'POST', url: '/api/feed', headers: {}, body: { author: 'Tester', text: 'hello' } });
      const chunks = [];
      const fake = { headersSent: false, writeHead(status) { this.status = status; this.headersSent = true; }, end(b) { chunks.push(b); resolve({ status: this.status, body: JSON.parse(chunks.join('')) }); }, write() {} };
      handler(req, fake);
    });
    assert.equal(res.status, 200);
    assert.ok(res.body.id > 0);
  } finally {
    server.closeAllConnections();
    await new Promise((r) => server.close(r));
  }
});

test('the app shell, model, manifest and icons are served with the right types', async () => {
  const { open, seed } = require('../server/db');
  const db = open(':memory:');
  seed(db);
  const server = require('../server/server').createApp(db);
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  const base = `http://127.0.0.1:${server.address().port}`;
  try {
    for (const [p, type] of [['/manifest.webmanifest', 'application/manifest+json'], ['/model/exercise-model.json', 'application/json'], ['/icons/icon-192.png', 'image/png'], ['/sw.js', 'text/javascript'], ['/vision.js', 'text/javascript']]) {
      const r = await fetch(base + p);
      assert.equal(r.status, 200, p);
      assert.ok(r.headers.get('content-type').startsWith(type), `${p}: ${r.headers.get('content-type')}`);
    }
    const manifest = await (await fetch(`${base}/manifest.webmanifest`)).json();
    assert.equal(manifest.display, 'standalone');
    assert.ok(manifest.icons.some((i) => i.purpose === 'maskable'));
  } finally {
    server.closeAllConnections();
    await new Promise((r) => server.close(r));
  }
});

// ---------- form checks ----------

// Run the rules over one rep of the demo figure's movement; mod(P, p) adds a fault.
function formHits(exercise, mod) {
  const hits = {};
  for (let i = 0; i <= 40; i++) {
    const p = 0.5 - 0.5 * Math.cos((Math.PI * i) / 20);
    const P = poses.EXERCISES[exercise](p, i * 0.1);
    if (mod) mod(P, p);
    const J = motion.pointsFromJoints(poses.joints(P));
    const a = motion.frameAngles(J), m = motion.formMetrics(J);
    for (const r of motion.FORM_RULES[exercise]) if (r.test(a, m)) hits[r.id] = (hits[r.id] || 0) + 1;
  }
  return hits;
}

test('form checks stay quiet for every exercise done well', () => {
  for (const ex of Object.keys(motion.FORM_RULES)) assert.deepEqual(formHits(ex), {}, ex);
});

test('form checks catch each fault they are written for', () => {
  const D = poses.DEG;
  const cases = [
    ['Sit-to-stand', 'knees-in', (P) => (P.legs.L.ab = P.legs.R.ab = -14 * D)],
    ['Sit-to-stand', 'lean', (P, p) => (P.lean = 70 * D * Math.sin(Math.PI * p))],
    ['Seated knee extension', 'slouch', (P) => (P.lean = 40 * D)],
    ['Bicep curl', 'elbow-drift', (P, p) => (P.arms.L.f = P.arms.R.f = 60 * D * p)],
    ['Bicep curl', 'swing', (P, p) => (P.lean = 25 * D * p)],
    ['Lateral arm raise', 'too-high', (P, p) => (P.arms.L.ab = P.arms.R.ab = (8 + 120 * p) * D)],
    ['Lateral arm raise', 'side-lean', (P, p) => (P.side = 18 * D * p)],
    ['Standing hip abduction', 'side-lean', (P, p) => (P.side = -22 * D * p)],
    ['Heel raise', 'lean', (P, p) => (P.lean = 25 * D * p)],
    ['Wall push-up', 'body-line', (P) => (P.lean = 45 * D)],
  ];
  for (const [ex, id, mod] of cases) assert.ok(formHits(ex, mod)[id] >= 3, `${ex}: ${id}`);
  // Leaning sideways is not also reported as bending forward.
  assert.equal(formHits('Standing hip abduction', (P, p) => (P.side = -22 * D * p)).lean, undefined);
});

test('a fault must last before it is reported, and is counted once per occurrence', () => {
  const fc = new motion.FormChecker('Bicep curl', { holdMs: 500, clearMs: 800 });
  const ok = new Array(motion.CHANNELS.length).fill(170);
  ok[6] = ok[7] = 5;
  const swing = { kneeRatio: 1, sideLean: 0, fwdLean: 30, bodyLine: 180 };
  const still = { ...swing, fwdLean: 2 };
  let ev = [];
  for (let t = 0; t <= 300; t += 100) ev.push(...fc.update(ok, swing, t)); // too brief
  for (let t = 400; t <= 600; t += 100) ev.push(...fc.update(ok, still, t));
  assert.equal(ev.length, 0);
  for (let t = 700; t <= 1300; t += 100) ev.push(...fc.update(ok, swing, t));
  assert.deepEqual(ev.map((e) => [e.type, e.id]), [['start', 'swing']]);
  assert.deepEqual(fc.active().map((r) => r.id), ['swing']);
  for (let t = 1400; t <= 2300; t += 100) ev.push(...fc.update(ok, still, t));
  for (let t = 2400; t <= 3000; t += 100) ev.push(...fc.update(ok, swing, t));
  assert.deepEqual(ev.map((e) => e.type), ['start', 'end', 'start']);
  assert.deepEqual(fc.counts, { swing: 2 });
  assert.equal(new motion.FormChecker('Treadmill walk').rules.length, 0);
});

// ---------- tracking reliability under camera-like noise ----------

// Webcam pose estimates wobble by a few centimetres, most of all in depth. Simulate a minute of
// each exercise at 30 fps with that noise, smoothed as the app does, and judge form throughout.
function noisyRun(exercise, mod, noise, seed = 7) {
  let s = seed;
  const rnd = () => ((s = (s * 16807) % 2147483647) / 2147483647);
  const gauss = () => Math.sqrt(-2 * Math.log(rnd() + 1e-12)) * Math.cos(2 * Math.PI * rnd());
  const fc = new motion.FormChecker(exercise);
  const sm = new motion.Smoother();
  let starts = 0, truly = 0, shown = 0, jitter = 0, rawJitter = 0, prev = null, prevRaw = null;
  for (let i = 0; i < 30 * 60; i++) {
    const t = i * 33.3;
    const p = 0.5 - 0.5 * Math.cos((2 * Math.PI * t) / 2500);
    const P = poses.EXERCISES[exercise](p, t / 1000);
    if (mod) mod(P, p);
    const J0 = motion.pointsFromJoints(poses.joints(P));
    const J = Object.fromEntries(Object.entries(J0).map(([k, v]) => [k, v.map((x, d) => x + gauss() * noise * (d === 2 ? 2 : 1))]));
    const raw = motion.frameAngles(J);
    const { angles, metrics } = sm.update(raw, motion.formMetrics(J), t);
    if (prev) (jitter += Math.abs(angles[4] - prev[4])), (rawJitter += Math.abs(raw[4] - prevRaw[4]));
    prev = angles;
    prevRaw = raw;
    for (const ev of fc.update(angles, metrics, t)) if (ev.type === 'start') starts++;
    const id = mod && mod.id;
    if (id && motion.FORM_RULES[exercise].find((r) => r.id === id).test(motion.frameAngles(J0), motion.formMetrics(J0))) {
      truly++;
      if (fc.active().some((r) => r.id === id)) shown++;
    }
  }
  return { starts, shown: truly ? shown / truly : null, jitter, rawJitter };
}

test('smoothing removes most frame-to-frame jitter from the angles', () => {
  const { jitter, rawJitter } = noisyRun('Bicep curl', null, 0.02);
  assert.ok(jitter < rawJitter * 0.5, `smoothed ${jitter.toFixed(0)} vs raw ${rawJitter.toFixed(0)}`);
});

test('no false form cues on good movement, even with heavy camera noise', () => {
  for (const ex of Object.keys(motion.FORM_RULES)) {
    for (const noise of [0.02, 0.04]) assert.equal(noisyRun(ex, null, noise).starts, 0, `${ex} at ${noise} m`);
  }
});

test('with camera noise, a fault that comes back every rep is shown steadily as one cue', () => {
  const D = poses.DEG;
  const fault = (id, fn) => Object.assign(fn, { id });
  const cases = [
    ['Sit-to-stand', fault('knees-in', (P) => (P.legs.L.ab = P.legs.R.ab = -14 * D))],
    ['Bicep curl', fault('elbow-drift', (P, p) => (P.arms.L.f = P.arms.R.f = 60 * D * p))],
    ['Bicep curl', fault('swing', (P, p) => (P.lean = 25 * D * p))],
    ['Lateral arm raise', fault('too-high', (P, p) => (P.arms.L.ab = P.arms.R.ab = (8 + 120 * p) * D))],
    ['Standing hip abduction', fault('side-lean', (P, p) => (P.side = -22 * D * p))],
    ['Heel raise', fault('lean', (P, p) => (P.lean = 25 * D * p))],
    ['Wall push-up', fault('body-line', (P) => (P.lean = 45 * D))],
  ];
  for (const [ex, mod] of cases) {
    const r = noisyRun(ex, mod, 0.03);
    assert.ok(r.shown >= 0.9, `${ex}/${mod.id} shown ${Math.round(r.shown * 100)}% of the time`);
    assert.equal(r.starts, 1, `${ex}/${mod.id} flickered: ${r.starts} separate cues`);
  }
});

test('form is not judged from joints the camera cannot see', () => {
  const fc = new motion.FormChecker('Sit-to-stand', { holdMs: 400 });
  const a = new Array(motion.CHANNELS.length).fill(120);
  const knees = { kneeRatio: 0.5, sideLean: 0, fwdLean: 10, bodyLine: 180 };
  const lm = Array.from({ length: 33 }, () => ({ visibility: 0.95 }));
  const hidden = lm.map((l, i) => (i >= 25 && i <= 28 ? { visibility: 0.2 } : l));
  let ev = [];
  for (let t = 0; t <= 1000; t += 33) ev.push(...fc.update(a, knees, t, hidden));
  assert.equal(ev.length, 0); // knees and ankles out of view: no verdict
  for (let t = 1033; t <= 1600; t += 33) ev.push(...fc.update(a, knees, t, lm));
  assert.deepEqual(ev.map((e) => e.id), ['knees-in']);
});

test('the One Euro filter follows a real movement closely', () => {
  const f = new motion.OneEuro({ minCutoff: 1.2, beta: 0.02 });
  let worst = 0;
  for (let i = 0; i < 300; i++) {
    const t = i * 33.3;
    const v = 90 + 50 * Math.sin((2 * Math.PI * t) / 2000); // a 2-second rep through 100 degrees
    const out = f.filter(v, t);
    if (i > 30) worst = Math.max(worst, Math.abs(out - v));
  }
  assert.ok(worst < 12, `lags the movement by up to ${worst.toFixed(1)} degrees`);
});

test('the camera rep counter reports the whole rep as its tempo, never a wrong one', () => {
  for (const ex of Object.keys(motion.SIGNALS)) {
    for (const period of [1500, 2500, 4000]) {
      const rc = new motion.RepCounter(ex);
      const tempos = [];
      for (let i = 0; i < 30 * 30; i++) {
        const t = i * 33.3;
        const p = 0.5 - 0.5 * Math.cos((2 * Math.PI * t) / period);
        const ev = rc.update(motion.frameAngles(motion.pointsFromJoints(poses.joints(poses.EXERCISES[ex](p, t / 1000)))), t);
        if (ev && ev.type === 'rep') tempos.push(ev.tempo);
      }
      assert.equal(tempos[0], null, `${ex}: first rep has nothing to time against`);
      const known = tempos.filter((x) => x !== null);
      assert.ok(known.length >= tempos.length - 2, `${ex} at ${period} ms: too many unknown: ${tempos.join(', ')}`);
      for (const x of known) assert.ok(Math.abs(x - period) / period <= 0.1, `${ex} at ${period} ms: ${tempos.join(', ')}`);
    }
  }
});

test('swinging is judged from the person\'s own lean, so a tilted camera or a stoop is not a fault', () => {
  const ok = new Array(motion.CHANNELS.length).fill(170);
  ok[6] = ok[7] = 5;
  const m = (fwd, side = 3) => ({ kneeRatio: 1, sideLean: side, fwdLean: fwd, bodyLine: 180 });
  // Standing still, curling, but the camera sees a steady 12-20 degree lean (tilt + posture):
  // vertical-based judging would cue "no swinging" all set long.
  const fc = new motion.FormChecker('Bicep curl', { holdMs: 400, clearMs: 800 });
  const ev = [];
  for (let t = 0; t <= 20000; t += 33) ev.push(...fc.update(ok, m(16 + 3 * Math.sin(t / 900)), t));
  assert.deepEqual(ev, []);
  assert.ok(fc.lean.restFwd > 12 && fc.lean.restFwd < 17, `rest lean ${fc.lean.restFwd}`);
  // A real swing: 20 degrees beyond their own lean for a second, during a rep.
  for (let t = 20033; t <= 21000; t += 33) ev.push(...fc.update(ok, m(36), t));
  assert.deepEqual(ev.map((e) => [e.type, e.id]), [['start', 'swing']]);
  // Leaning sideways from a steady 10 degree offset is caught the same way for arm raises.
  const lr = new motion.FormChecker('Lateral arm raise', { holdMs: 400 });
  const low = new Array(motion.CHANNELS.length).fill(170);
  low[6] = low[7] = 10;
  const e2 = [];
  for (let t = 0; t <= 6000; t += 33) e2.push(...lr.update(low, m(2, 10), t));
  assert.deepEqual(e2, []);
  for (let t = 6033; t <= 7000; t += 33) e2.push(...lr.update(low, m(2, 26), t));
  assert.deepEqual(e2.map((e) => e.id), ['side-lean']);
});

test('an exercise can be counted when its own joints are in view, without the whole body', () => {
  const lm = (seen) => Array.from({ length: 33 }, (_, i) => ({ visibility: seen.includes(i) ? 0.95 : 0.1 }));
  const upper = lm([0, 11, 12, 13, 14, 15, 16, 23, 24]); // waist up, at a laptop: no knees or ankles
  assert.equal(motion.countable('Bicep curl', upper, false), true);
  assert.equal(motion.countable('Lateral arm raise', upper, false), true);
  assert.equal(motion.countable('Wall push-up', upper, false), true);
  assert.equal(motion.countable('Sit-to-stand', upper, false), false); // needs a knee
  assert.equal(motion.countable('Heel raise', upper, false), false); // whole body only
  assert.equal(motion.countable('Heel raise', upper, true), true);
  // One side is enough: right arm hidden, left arm clear.
  assert.equal(motion.countable('Bicep curl', lm([11, 13, 15]), false), true);
  assert.equal(motion.countable('Bicep curl', lm([11, 13, 16]), false), false);
});

test('a set ends when the person stays out of position, after a warning they can recover from', () => {
  const g = new motion.PositionGuard({ warnMs: 3000, endMs: 12000 });
  const run = (ok, from, to) => {
    const ev = [];
    for (let t = from; t <= to; t += 250) ev.push(...g.update(ok, t).map((e) => [e, t]));
    return ev;
  };
  // Getting into place at the start is not held against them.
  assert.deepEqual(run(false, 0, 20000), []);
  assert.deepEqual(run(true, 20250, 25000), []);
  // Out of view: a warning at 3 s, then back in time.
  assert.deepEqual(run(false, 25250, 29000), [['warn', 28250]]);
  assert.equal(g.secondsLeft(29000), 9);
  assert.deepEqual(run(true, 29250, 30000), [['back', 29250]]);
  assert.equal(g.secondsLeft(30000), null);
  // A brief step out (under 3 s) does nothing.
  assert.deepEqual(run(false, 30250, 32000), []);
  assert.deepEqual(run(true, 32250, 33000), []);
  // Out for good: warning, then the set ends at 12 s, once.
  assert.deepEqual(run(false, 33250, 50000), [['warn', 36250], ['end', 45250]]);
  assert.deepEqual(run(true, 50250, 51000), []);
});

test('sit-to-stand counts once per stand-up, even with pauses both seated and standing', () => {
  // Hip angle: seated ~100, standing ~170. Each cycle: seated pause, rise, a long standing
  // pause (which used to make "standing" look like rest), then sit back down.
  const c = new motion.RepCounter('Sit-to-stand');
  const frame = (hip, knee) => { const a = new Array(motion.CHANNELS.length).fill(160); a[2] = a[3] = hip; a[0] = a[1] = knee; return a; };
  const ease = (x) => 0.5 - 0.5 * Math.cos(Math.PI * x);
  const events = [];
  let t = 0;
  const hold = (hip, knee, ms) => { for (let e = 0; e < ms; e += 33, t += 33) { const ev = c.update(frame(hip, knee), t); if (ev) events.push({ ...ev, hip, t }); } };
  const move = (h0, h1, k0, k1, ms) => { for (let e = 0; e < ms; e += 33, t += 33) { const x = ease(e / ms); const hip = h0 + (h1 - h0) * x; const ev = c.update(frame(hip, k0 + (k1 - k0) * x), t); if (ev) events.push({ ...ev, hip, t }); } };
  hold(100, 95, 2000);
  const pauses = [1500, 3500, 2500, 4000, 1800, 3000]; // standing pauses, some longer than the seated ones
  for (const p of pauses) {
    move(100, 170, 95, 160, 1100);
    hold(170, 160, p);
    move(170, 100, 160, 95, 1200);
    hold(100, 95, 1500);
  }
  const reps = events.filter((e) => e.type === 'rep');
  assert.equal(reps.length, pauses.length, JSON.stringify(events.map((e) => [e.type, Math.round(e.hip)])));
  assert.ok(reps.every((e) => e.hip > 145), 'each rep counted as the person stands up');
});

test('seated or standing is read from the hip and knee, and each exercise counts only in its posture', () => {
  const a = (hip, knee) => { const x = new Array(motion.CHANNELS.length).fill(170); x[2] = x[3] = hip; x[0] = x[1] = knee; return x; };
  assert.equal(motion.posture(a(100, 95)), 'seated');
  assert.equal(motion.posture(a(100, 170)), 'seated'); // knee extended, still sitting
  assert.equal(motion.posture(a(172, 165)), 'standing');
  assert.equal(motion.posture(a(142, 130)), 'between');
  // Hips and knees out of view (an upper-body framing): no verdict, so counting is not blocked.
  const upper = Array.from({ length: 33 }, (_, i) => ({ visibility: [11, 12, 13, 14, 15, 16].includes(i) ? 0.9 : 0.1 }));
  assert.equal(motion.posture(a(100, 95), upper), 'unknown');
  assert.equal(motion.postureOk('Seated knee extension', 'standing'), false);
  assert.equal(motion.postureOk('Seated knee extension', 'seated'), true);
  assert.equal(motion.postureOk('Lateral arm raise', 'seated'), false);
  assert.equal(motion.postureOk('Heel raise', 'seated'), false);
  assert.equal(motion.postureOk('Standing hip abduction', 'standing'), true);
  assert.equal(motion.postureOk('Bicep curl', 'seated'), true);
  assert.equal(motion.postureOk('Bicep curl', 'standing'), true);
  assert.equal(motion.postureOk('Sit-to-stand', 'seated'), true);
  assert.equal(motion.postureOk('Lateral arm raise', 'unknown'), true);
});

test('impossible or sudden lean readings (the tracker flipping the body) are ignored, real leans still count', () => {
  const sm = new motion.Smoother();
  const fc = new motion.FormChecker('Heel raise', { holdMs: 400, clearMs: 800 });
  const a = new Array(motion.CHANNELS.length).fill(170);
  const run = (fn, from, to) => {
    const ev = [];
    for (let t = from; t <= to; t += 33) {
      const { metrics } = sm.update(a, { kneeRatio: 1, bodyLine: 175, ...fn(t) }, t);
      ev.push(...fc.update(a, metrics, t));
    }
    return ev;
  };
  // Standing tall (lean ~6 degrees) with the glitches seen in real heel-raise data: single-frame
  // flips to 176 degrees, a two-frame jump to 45, and a side-lean spike to 47.
  const glitchy = (t) => {
    const f = Math.floor(t / 33);
    if (f % 40 === 7) return { fwdLean: 176, sideLean: 176 };
    if (f % 55 === 20 || f % 55 === 21) return { fwdLean: 45, sideLean: 3 };
    if (f % 70 === 33) return { fwdLean: 31, sideLean: 47 };
    return { fwdLean: 6 + Math.sin(t / 700), sideLean: 2 };
  };
  assert.deepEqual(run(glitchy, 0, 20000), [], 'no cue from glitches');
  assert.ok(sm.glitches > 30, `glitch frames ignored: ${sm.glitches}`);
  assert.ok(fc.lean.restFwd < 8, `rest lean not dragged up by glitches: ${fc.lean.restFwd}`);
  // A real forward lean, eased in over a second and held: caught.
  const lean = (t) => ({ fwdLean: 6 + Math.min(1, (t - 20033) / 1000) * 24, sideLean: 2 });
  assert.deepEqual(run(lean, 20033, 23000).map((e) => [e.type, e.id]), [['start', 'lean']]);
});

test('a big but genuine change of position is accepted once it holds', () => {
  const sm = new motion.Smoother();
  const a = new Array(motion.CHANNELS.length).fill(170);
  let m;
  for (let t = 0; t <= 2000; t += 33) m = sm.update(a, { kneeRatio: 1, bodyLine: 175, fwdLean: 5, sideLean: 2 }, t).metrics;
  // Bends forward 40 degrees quickly (plausible) and stays there.
  const seen = [];
  for (let t = 2033; t <= 3500; t += 33) seen.push(sm.update(a, { kneeRatio: 1, bodyLine: 175, fwdLean: 45, sideLean: 2 }, t).metrics);
  assert.ok(seen.slice(0, 5).every((x) => x.glitch), 'the first moments of the jump are doubted');
  const last = seen.at(-1);
  assert.ok(!last.glitch && last.fwdLean > 35, `accepted after it holds: ${last.fwdLean}`);
  // A first frame that is impossible is ignored too, not taken as the reference.
  const s2 = new motion.Smoother();
  assert.equal(s2.update(a, { kneeRatio: 1, bodyLine: 175, fwdLean: 170, sideLean: 3 }, 0).metrics.glitch, true);
  assert.equal(s2.update(a, { kneeRatio: 1, bodyLine: 175, fwdLean: 6, sideLean: 3 }, 33).metrics.glitch, undefined);
});
