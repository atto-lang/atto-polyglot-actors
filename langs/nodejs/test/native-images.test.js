'use strict';
// Compiled Atto actors next to JavaScript actors, using the images `make images` builds.
const test = require('node:test');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const { execFileSync } = require('node:child_process');
const { Runtime, Protocol, ActorState, Control, Status } = require('..');

const ROOT = path.join(__dirname, '..', '..', '..');
const images = path.join(ROOT, 'build', 'images');
execFileSync('make', ['-s', '-C', ROOT, 'images']);

const start = (t) => { const rt = new Runtime(); t.after(() => rt.close()); return rt; };
const load = (rt, name, o) => rt.loadImage(path.join(images, `${name}.image`), 'Counter', o);
const counter = (rt, o = {}) => rt.spawnNative('counter', load(rt, 'v1'), { message: 'Add', reply: 'Total', ...o });
const add = (rt, id, n) => rt.call(id, 'Add', n).value;
const fails = (status, f) => assert.throws(f, (e) => e.status === status);

test('native: calls, isolation, code swap and migration', (t) => {
  const rt = start(t), a = counter(rt), b = counter(rt);
  assert.deepStrictEqual(rt.call(a, 'Add', 5n), { type: 'Total', value: 5n });
  assert.strictEqual(add(rt, b, 100n), 100n);
  rt.publish(a, load(rt, 'doubles'));
  assert.strictEqual(add(rt, a, 5n), 15n);
  fails(Status.ATTO_E_STATE, () => rt.publish(a, load(rt, 'renames')));
  rt.publish(a, load(rt, 'adds_field', { manifest: path.join(images, 'adds_field.manifest') }));
  assert.strictEqual(add(rt, a, 1n), 16006n);
  assert.deepStrictEqual(JSON.parse(rt.abiJson(a)).state_schema.fields.map((f) => f.name), ['total', 'seen']);
  assert.ok(rt.controls().some((c) => c.kind === Control.UPGRADED));
});

test('native: a JavaScript actor talks to a compiled one', (t) => {
  const rt = start(t), native = counter(rt), seen = [];
  const relay = rt.spawn('relay', new Protocol({ receives: { Go: 'i64', Total: 'i64' }, sends: { Add: 'i64' } }), (turn) => {
    if (turn.type === 'Go') turn.send(native, 'Add', turn.value); else seen.push(turn.value);
  });
  rt.send(relay, 'Go', 20n); rt.send(relay, 'Go', 22n);
  rt.run();
  assert.deepStrictEqual(seen, [20n, 42n]);
  fails(Status.ATTO_E_NO_SUCH_ACTOR, () => rt.publish(relay, load(rt, 'v1')));
  fails(Status.ATTO_E_STATE, () => rt.upgrade(native, new Protocol({ stateVersion: 2 }), () => {}));
});

test('native: failures stay contained', (t) => {
  const rt = start(t), a = counter(rt), b = counter(rt), quiet = counter(rt, { reply: null });
  fails(Status.ATTO_E_GUEST_FAULT, () => add(rt, a, -5n));
  assert.strictEqual(rt.state(a), ActorState.FAILED);
  assert.strictEqual(add(rt, b, 1n), 1n);
  fails(Status.ATTO_E_NO_REPLY, () => rt.call(quiet, 'Add', 1n));
  add(rt, b, 12n); // the fixture refuses to convert 13
  rt.publish(b, load(rt, 'converts'));
  assert.strictEqual(add(rt, b, 1n), 14n);
  assert.ok(rt.controls().some((c) => c.kind === Control.ROLLED_BACK));
});

test('native: refused images', (t) => {
  const rt = start(t), sha256 = fs.readFileSync(path.join(images, 'v1.sha256'), 'utf8').trim();
  load(rt, 'v1', { sha256 });
  fails(Status.ATTO_E_INVALID_ARG, () => load(rt, 'doubles', { sha256 }));
  fails(Status.ATTO_E_ABI_MISMATCH, () => load(rt, 'unstubbed'));
  fails(Status.ATTO_E_ABI_MISMATCH, () => load(rt, 'v1', { manifest: path.join(images, 'adds_field.manifest') }));
  assert.throws(() => load(rt, 'missing'), { code: 'ENOENT' });
  assert.throws(() => load(rt, 'v1', { sha256: 'abcd' }), RangeError);
});

test('native: an .attoabi file says whether the actor replies', (t) => {
  const rt = start(t), abi = (name) => ({ manifest: path.join(images, `${name}.attoabi`) });
  const a = rt.spawnNative('a', load(rt, 'adds_field', abi('adds_field')));
  assert.deepStrictEqual(rt.call(a, 'Message', 1n), { type: 'Reply', value: 1006n });
  const silent = load(rt, 'v1', abi('silent'));
  const b = rt.spawnNative('b', silent);
  fails(Status.ATTO_E_NO_REPLY, () => rt.call(b, 'Message', 1n));
  fails(Status.ATTO_E_INVALID_ARG, () => rt.spawnNative('c', silent, { reply: 'Total' }));
  fails(Status.ATTO_E_ABI_MISMATCH, () => load(rt, 'v1', abi('adds_field')));
});
