'use strict';
// Conformance scenario for the Node.js binding (mirrors src/tests/test_core.c).
const test = require('node:test');
const assert = require('node:assert');
const { Runtime, Protocol, codec, HOST, ActorState, Control, Status, ActorRef, encodeValue } = require('..');

const COUNTER = {
  receives: { Inc: 'i64', Get: 'unit', Boom: 'unit' },
  sends: { Value: 'i64' },
  fields: { count: ['i64', 0] },
};
const counter = (t) => {
  if (t.type === 'Inc') t.setI64('count', t.getI64('count') + t.value);
  else if (t.type === 'Get') t.reply('Value', t.getI64('count'));
  else if (t.type === 'Boom') { t.reply('Value', -1n); throw new Error('guest bug'); }
};
const rejects = (fn, status) => assert.throws(fn, (e) => e.status === status);

test('round trip and heap isolation', () => {
  const rt = new Runtime();
  const a = rt.spawn('a', new Protocol(COUNTER), counter);
  const b = rt.spawn('b', new Protocol(COUNTER), counter);
  rt.send(a, 'Inc', 40n); rt.send(a, 'Inc', 2n); rt.send(b, 'Inc', 1000n);
  rt.send(a, 'Get'); rt.send(b, 'Get');
  assert.strictEqual(rt.run(), 5);
  const got = new Map();
  for (let m; (m = rt.recv());) got.set(m.sender, codec.i64.dec(m.payload));
  assert.deepStrictEqual([...got.entries()].sort(), [[a, 42n], [b, 1000n]].sort());
  rt.close();
});

test('neutral type contract', () => {
  const rt = new Runtime();
  const a = rt.spawn('a', new Protocol(COUNTER), counter);
  rejects(() => rt.sendRaw(a, 'Nope', []), Status.ATTO_E_PROTOCOL);
  rejects(() => rt.sendRaw(a, 'Inc', [1, 2]), Status.ATTO_E_PAYLOAD);
  const f = rt.spawn('f', new Protocol({ receives: { Flag: 'bool' } }), () => {});
  rejects(() => rt.sendRaw(f, 'Flag', [2]), Status.ATTO_E_PAYLOAD);
  rt.close();
});

test('guest fault is isolated, refunded and reported', () => {
  const rt = new Runtime();
  const a = rt.spawn('a', new Protocol(COUNTER), counter);
  const before = rt.stats().reserved;
  rt.send(a, 'Boom');
  rt.run();
  assert.strictEqual(rt.state(a), ActorState.FAILED);
  assert.strictEqual(rt.recv(), null);
  assert.strictEqual(rt.stats().reserved, before - 65536n);
  assert.deepStrictEqual(rt.controls(), [{ actor: a, kind: Control.FAILED, detail: Status.ATTO_E_GUEST_FAULT }]);
  rt.close();
});

test('admission denial', () => {
  const rt = new Runtime({ tenantBudget: 100000 });
  rt.spawn('a', new Protocol(COUNTER), counter, { maxHeap: 80000 });
  rejects(() => rt.spawn('b', new Protocol(COUNTER), counter, { maxHeap: 80000 }), Status.ATTO_E_ADMISSION);
  rt.close();
});

test('wake ticket from an async callback', async () => {
  const rt = new Runtime();
  let ticket;
  const a = rt.spawn('w', new Protocol({ receives: { Start: 'unit', Done: 'i64' }, sends: { Value: 'i64' } }), (t) => {
    if (t.type === 'Start') ticket = t.ticket();
    else t.send(HOST, 'Value', t.value * 2n);
  });
  rt.send(a, 'Start');
  rt.run();
  await new Promise((r) => setTimeout(r, 1));   // background work outside the turn
  ticket.wake('Done', 21n);
  rejects(() => ticket.wake('Done', 1n), Status.ATTO_E_TICKET);
  rt.run();
  assert.strictEqual(codec.i64.dec(rt.recv().payload), 42n);
  rt.close();
});

test('old mail finishes on the old handler', () => {
  const rt = new Runtime();
  const a = rt.spawn('a', new Protocol(COUNTER), counter);
  rt.send(a, 'Inc', 5n); rt.send(a, 'Get'); rt.send(a, 'Inc', 2n); rt.send(a, 'Get');
  const v2 = new Protocol({ receives: { Get: 'unit' }, sends: { Value: 'f64' }, stateVersion: 2,
    fields: { count: ['i64', 0], half: ['f64', 8] } });
  rt.upgrade(a, v2, (t) => { // v2 cannot read Inc
    if (t.isMigration) t.setF64('half', Number(t.getI64('count')) / 2);
    else t.reply('Value', t.getF64('half'));
  });
  rejects(() => rt.send(a, 'Inc', 1n), Status.ATTO_E_PROTOCOL);
  rt.run();
  assert.strictEqual(codec.i64.dec(rt.recv().payload), 5n); // before the last Inc: old handler
  assert.strictEqual(codec.f64.dec(rt.recv().payload), 3.5); // behind it: new handler
  assert.deepStrictEqual(rt.controls().map((c) => c.kind), [Control.UPGRADED]);
  rt.close();
});

test('hot upgrade with rollback', () => {
  const rt = new Runtime();
  const a = rt.spawn('a', new Protocol(COUNTER), counter);
  rt.send(a, 'Inc', 5n); rt.run();
  const v2 = () => new Protocol({ receives: { Get: 'unit' }, sends: { Value: 'f64' }, stateVersion: 2,
    fields: { count: ['i64', 0], avg: ['f64', 8] } });
  rt.upgrade(a, v2(), (t) => { t.setI64('count', 999n); throw new Error('migration bug'); });
  rt.run();
  rt.send(a, 'Get'); rt.run();
  assert.strictEqual(codec.i64.dec(rt.recv().payload), 5n);
  rt.upgrade(a, v2(), (t) => {
    if (t.isMigration) t.setF64('avg', Number(t.getI64('count')) / 2);
    else t.reply('Value', t.getF64('avg'));
  });
  rt.run(); rt.send(a, 'Get'); rt.run();
  assert.strictEqual(codec.f64.dec(rt.recv().payload), 2.5);
  assert.deepStrictEqual(rt.controls().map((c) => c.kind), [Control.ROLLED_BACK, Control.UPGRADED]);
  rt.close();
});

test('an upgrade that waits too long', () => {
  const rt = new Runtime();
  const a = rt.spawn('a', new Protocol(COUNTER), counter);
  const v2 = new Protocol({ receives: { Get: 'unit' }, sends: { Value: 'f64' }, stateVersion: 2 });
  const ran = [];
  rt.send(a, 'Inc', 5n);
  rt.upgrade(a, v2, () => ran.push('given up'));
  rt.upgradeLimit(a, 60000);
  rejects(() => rt.send(a, 'Inc', 1n), Status.ATTO_E_PROTOCOL); // it still waits
  rt.upgradeLimit(a, 0);
  assert.deepStrictEqual(rt.controls().map((c) => [c.actor, c.kind, c.detail]), [[a, Control.ROLLED_BACK, Status.ATTO_E_TIMEOUT]]);
  rejects(() => rt.upgradeLimit(a, 0), Status.ATTO_E_STATE);
  rt.send(a, 'Inc', 2n); rt.send(a, 'Get'); rt.run();
  assert.strictEqual(codec.i64.dec(rt.recv().payload), 7n); // no mail was lost
  rt.upgrade(a, v2, () => ran.push('next'));
  rt.run();
  assert.deepStrictEqual(ran, ['next']);
  rt.close();
});

test('the old handler answers what it was asked', () => {
  const rt = new Runtime();
  const proto = (kind, stateVersion) => new Protocol({ receives: { Get: 'unit' }, sends: { Value: kind }, answers: { Get: 'Value' }, stateVersion });
  const a = rt.spawn('a', proto('i64', 1), (t) => t.reply('Value', 5n));
  const asked = rt.ask(a, 'Get');
  rt.upgrade(a, proto('f64', 2), (t) => { if (!t.isMigration) t.reply('Value', 2.5); });
  rejects(() => rt.ask(a, 'Get'), Status.ATTO_E_PROTOCOL); // its answer is changing
  rt.run();
  assert.deepStrictEqual(asked.poll(), { type: 'Value', value: 5n }); // i64, though the actor now sends f64
  assert.deepStrictEqual(rt.call(a, 'Get'), { type: 'Value', value: 2.5 });
  rt.close();
});

test('actor description', () => {
  const rt = new Runtime();
  const a = rt.spawn('counter', new Protocol(COUNTER), counter);
  const j = JSON.parse(rt.abiJson(a));
  assert.strictEqual(j.substrate, 'node');
  assert.strictEqual(j.guest_language, 'javascript');
  assert.strictEqual(j.receives.Inc, 'i64');
  rt.close();
});

// ---- merged from PR #1: echo over request/reply with structured values, lifecycle ----

test('echo call with structured values', () => {
  const rt = new Runtime();
  const e = rt.spawn('echo', new Protocol({ receives: { Echo: 'value', Ignore: 'unit' }, sends: { Echoed: 'value' } }),
    (t) => { if (t.type === 'Echo') t.reply('Echoed', { echoed: t.value }); });
  const msg = { z: [1n, 2.5, 'three', null, true, Buffer.from([0, 255])], a: new ActorRef(e), nested: { k: {} } };
  const r = rt.call(e, 'Echo', msg);
  assert.strictEqual(r.type, 'Echoed');
  assert.deepStrictEqual(r.value, { echoed: msg });
  assert.ok(r.value.echoed.a instanceof ActorRef);
  assert.deepStrictEqual(encodeValue({ b: 1n, a: 2n }), encodeValue({ a: 2n, b: 1n }));   // canonical
  rejects(() => rt.call(e, 'Ignore'), Status.ATTO_E_NO_REPLY);
  rejects(() => rt.sendRaw(e, 'Echo', [7, 2, 0, 0, 0]), Status.ATTO_E_PAYLOAD);           // truncated map
  rt.close();
});

test('lifecycle start and stop', () => {
  const rt = new Runtime();
  const p = new Protocol({ receives: { Get: 'unit' }, sends: { Value: 'i64', Bye: 'i64' },
    fields: { n: ['i64', 0] }, onStart: 'i64', onStop: true });
  const a = rt.spawn('life', p, (t) => {
    if (t.isStart) t.setI64('n', t.value);
    else if (t.isStop) t.send(HOST, 'Bye', t.getI64('n'));
    else t.reply('Value', t.getI64('n'));
  }, { init: 7n });
  assert.deepStrictEqual(rt.call(a, 'Get'), { type: 'Value', value: 7n });
  rt.stop(a);
  rt.run();
  const m = rt.recv();
  assert.deepStrictEqual([m.sender, m.type, codec.i64.dec(m.payload)], [a, 'Bye', 7n]);
  assert.strictEqual(rt.state(a), ActorState.STOPPED);
  rt.close();
});
