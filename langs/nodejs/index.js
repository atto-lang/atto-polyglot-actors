'use strict';
// Node.js binding for the atto actor host ABI (src/include/atto/actor.h).
// Handlers run on the JS thread that calls run(); a throwing handler ends its
// turn with ATTO_E_GUEST_FAULT and never unwinds into C. Ids are BigInt.

const path = require('path');
const native = require(process.env.ATTO_NODE_ADDON ||
  path.join(__dirname, 'build', 'Release', 'atto_actors.node'));

const ABI_MAJOR = 1;
const STATUS = {
  0: 'ATTO_OK', 1: 'ATTO_IDLE', [-1]: 'ATTO_E_INVALID_ARG', [-2]: 'ATTO_E_ABI_MISMATCH',
  [-3]: 'ATTO_E_NO_SUCH_ACTOR', [-4]: 'ATTO_E_STALE', [-5]: 'ATTO_E_NOT_IN_TURN',
  [-6]: 'ATTO_E_PROTOCOL', [-7]: 'ATTO_E_PAYLOAD', [-8]: 'ATTO_E_BUDGET', [-9]: 'ATTO_E_ADMISSION',
  [-10]: 'ATTO_E_BOUNDS', [-11]: 'ATTO_E_MAILBOX_FULL', [-12]: 'ATTO_E_BUFFER', [-13]: 'ATTO_E_TICKET',
  [-14]: 'ATTO_E_STATE', [-15]: 'ATTO_E_GUEST_FAULT', [-16]: 'ATTO_E_NO_MEMORY',
};
const S = Object.fromEntries(Object.entries(STATUS).map(([k, v]) => [v, Number(k)]));
const HOST = 0n;
const ActorState = { RUNNING: 1, FAILED: 2, STOPPED: 3 };
const Control = { FAILED: 1, STOPPED: 2, DEAD_LETTER: 3, UPGRADED: 4, ROLLED_BACK: 5 };

class AttoError extends Error {
  constructor(status, what) {
    super(`${what}: ${STATUS[status] || status}`);
    this.status = status;
  }
}
const check = (st, what) => { if (st !== S.ATTO_OK) throw new AttoError(st, what); };

// Canonical scalar codecs (ffi-boundary v1): little-endian, bool is exactly 0/1.
const codec = {
  unit: { enc: () => Buffer.alloc(0), dec: () => undefined },
  bool: { enc: (v) => Buffer.from([v ? 1 : 0]), dec: (b) => b[0] === 1 },
  i64: { enc: (v) => { const b = Buffer.alloc(8); b.writeBigInt64LE(BigInt(v)); return b; }, dec: (b) => b.readBigInt64LE(0) },
  f64: { enc: (v) => { const b = Buffer.alloc(8); b.writeDoubleLE(v); return b; }, dec: (b) => b.readDoubleLE(0) },
  utf8: { enc: (v) => Buffer.from(String(v), 'utf8'), dec: (b) => b.toString('utf8') },
  bytes: { enc: (v) => Buffer.from(v || []), dec: (b) => Buffer.from(b) },
};
// Undeclared types pass raw bytes so the core is the one that rejects them.
const encode = (kind, v) => (kind ? codec[kind].enc(v) : Buffer.from(v || []));

class Protocol {
  constructor({ receives = {}, sends = {}, stateVersion = 1, fields = {} } = {}) {
    const [st, p] = native.protocolCreate();
    check(st, 'protocolCreate');
    this._p = p;
    this.receivesKinds = {}; this.sendsKinds = {}; this.fields = {};
    for (const [t, k] of Object.entries(receives)) this.receives(t, k);
    for (const [t, k] of Object.entries(sends)) this.sends(t, k);
    this.state(stateVersion);
    for (const [n, [k, off]] of Object.entries(fields)) this.field(n, k, off);
  }
  receives(type, kind) { check(native.protocolReceives(this._p, type, kind), `receives ${type}`); this.receivesKinds[type] = kind; return this; }
  sends(type, kind) { check(native.protocolSends(this._p, type, kind), `sends ${type}`); this.sendsKinds[type] = kind; return this; }
  state(v) { check(native.protocolState(this._p, v), 'state'); return this; }
  field(name, kind, off) { check(native.protocolField(this._p, name, kind, off), `field ${name}`); this.fields[name] = [kind, off]; return this; }
}

const HEAP = { i64: 0, f64: 1, bool: 2 };

class Turn {
  constructor(rt, id) {
    this._rt = rt; this._s = rt._s; this._t = id;
    const [st, self, sender, kind, type, payload] = native.turnOpen(rt._s, id);
    check(st, 'turnOpen');
    Object.assign(this, { self, sender, kind, type, payload });
    this.proto = rt._protocols.get(self);
  }
  get isMigration() { return this.kind === 1; }
  get value() {
    const kind = this.isMigration ? 'i64' : this.proto.receivesKinds[this.type];
    return codec[kind].dec(this.payload);
  }
  send(to, type, value) { check(native.turnSend(this._s, this._t, to, type, encode(this.proto.sendsKinds[type], value)), `turnSend ${type}`); }
  reply(type, value) { this.send(this.sender, type, value); }
  _off(where) { return typeof where === 'string' ? this.proto.fields[where][1] : where; }
  _get(where, k) { const [st, v] = native.heapGet(this._s, this._t, this._off(where), HEAP[k]); check(st, `heapGet ${k}`); return v; }
  _set(where, k, v) { check(native.heapSet(this._s, this._t, this._off(where), HEAP[k], v), `heapSet ${k}`); }
  getI64(w) { return this._get(w, 'i64'); }
  setI64(w, v) { this._set(w, 'i64', BigInt(v)); }
  getF64(w) { return this._get(w, 'f64'); }
  setF64(w, v) { this._set(w, 'f64', v); }
  getBool(w) { return this._get(w, 'bool'); }
  setBool(w, v) { this._set(w, 'bool', v ? 1 : 0); }
  alloc(size) { const [st, o] = native.heapAlloc(this._s, this._t, size); check(st, 'heapAlloc'); return o; }
  read(off, len) { const [st, b] = native.heapRead(this._s, this._t, off, len); check(st, 'heapRead'); return b; }
  write(off, data) { check(native.heapWrite(this._s, this._t, off, Buffer.from(data)), 'heapWrite'); }
  ticket() {
    const [st, k] = native.turnTicket(this._s, this._t);
    check(st, 'turnTicket');
    const proto = this.proto, s = this._s;
    return {
      id: k,
      wake: (type, value) => check(native.wake(s, k, type, encode(proto.receivesKinds[type], value)), `wake ${type}`),
      cancel: () => check(native.ticketCancel(s, k), 'ticketCancel'),
    };
  }
}

class Runtime {
  constructor({ substrate = 'node', tenantBudget = 64n << 20n } = {}) {
    const [st, s] = native.systemCreate(ABI_MAJOR, substrate, BigInt(tenantBudget));
    check(st, 'systemCreate');
    this._s = s;
    this._handlers = new Map(); this._protocols = new Map(); this._previous = new Map();
  }
  close() { if (this._s) { native.systemDestroy(this._s); this._s = null; } }
  spawn(name, protocol, handler, { maxHeap = 64 << 10, mailbox = 0 } = {}) {
    const [st, id] = native.actorSpawn(this._s, name, 'javascript', protocol._p, BigInt(maxHeap), mailbox);
    check(st, `spawn ${name}`);
    this._handlers.set(id, handler); this._protocols.set(id, protocol);
    return id;
  }
  upgrade(actor, protocol, handler) {
    check(native.actorUpgrade(this._s, actor, protocol._p), 'upgrade');
    this._previous.set(actor, [this._handlers.get(actor), this._protocols.get(actor)]);
    this._handlers.set(actor, handler); this._protocols.set(actor, protocol);
  }
  send(to, type, value) {
    const p = this._protocols.get(to);
    check(native.send(this._s, to, type, encode(p && p.receivesKinds[type], value)), `send ${type}`);
  }
  sendRaw(to, type, bytes) { check(native.send(this._s, to, type, Buffer.from(bytes)), `send ${type}`); }
  stop(actor) { check(native.actorStop(this._s, actor), 'stop'); }
  state(actor) { const [st, v] = native.actorState(this._s, actor); check(st, 'state'); return v; }
  runOnce() {
    const [st, t] = native.nextTurn(this._s);
    if (st === S.ATTO_IDLE) return false;
    check(st, 'nextTurn');
    let outcome = S.ATTO_OK, actor = null, migrating = false;
    try {
      const turn = new Turn(this, t);
      actor = turn.self; migrating = turn.isMigration;
      this._handlers.get(actor)(turn);
    } catch (e) {
      outcome = S.ATTO_E_GUEST_FAULT;
    }
    check(native.turnEnd(this._s, t, outcome), 'turnEnd');
    if (migrating) {
      const prev = this._previous.get(actor);
      this._previous.delete(actor);
      if (outcome !== S.ATTO_OK && prev) { this._handlers.set(actor, prev[0]); this._protocols.set(actor, prev[1]); }
    }
    return true;
  }
  run() { let n = 0; while (this.runOnce()) n++; return n; }
  recv() {
    const [st, sender, type, payload] = native.hostRecv(this._s);
    if (st === S.ATTO_IDLE) return null;
    check(st, 'hostRecv');
    return { sender, type, payload };
  }
  controls() {
    const out = [];
    for (;;) {
      const [st, actor, kind, detail] = native.nextControl(this._s);
      if (st !== S.ATTO_OK) return out;
      out.push({ actor, kind, detail });
    }
  }
  stats() { const [st, reserved, committed, live] = native.systemStats(this._s); check(st, 'stats'); return { reserved, committed, live }; }
  abiJson(actor) { const [st, j] = native.actorAbiJson(this._s, actor); check(st, 'abiJson'); return j; }
}

module.exports = {
  Runtime, Protocol, Turn, AttoError, codec, HOST, ActorState, Control, Status: S,
  abiVersion: native.abiVersion,
};
