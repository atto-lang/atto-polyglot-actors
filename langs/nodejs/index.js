'use strict';
// Node.js binding for the atto actor host ABI (src/include/atto/actor.h).
// Handlers run on the JS thread that calls run(); a throwing handler ends its
// turn with ATTO_E_GUEST_FAULT and never unwinds into C. Ids are BigInt.

const fs = require('fs');
const path = require('path');
const native = require(process.env.ATTO_NODE_ADDON ||
  path.join(__dirname, 'build', 'Release', 'atto_actors.node'));

const ABI_MAJOR = 1;
const STATUS = {
  0: 'ATTO_OK', 1: 'ATTO_IDLE', [-1]: 'ATTO_E_INVALID_ARG', [-2]: 'ATTO_E_ABI_MISMATCH',
  [-3]: 'ATTO_E_NO_SUCH_ACTOR', [-4]: 'ATTO_E_STALE', [-5]: 'ATTO_E_NOT_IN_TURN',
  [-6]: 'ATTO_E_PROTOCOL', [-7]: 'ATTO_E_PAYLOAD', [-8]: 'ATTO_E_BUDGET', [-9]: 'ATTO_E_ADMISSION',
  [-10]: 'ATTO_E_BOUNDS', [-11]: 'ATTO_E_MAILBOX_FULL', [-12]: 'ATTO_E_BUFFER', [-13]: 'ATTO_E_TICKET',
  [-14]: 'ATTO_E_STATE', [-15]: 'ATTO_E_GUEST_FAULT', [-16]: 'ATTO_E_NO_MEMORY', [-17]: 'ATTO_E_NO_REPLY',
  [-18]: 'ATTO_E_TIMEOUT',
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

// Structured values ("value" kind; canonical encoding in actor.h).
// JS mapping: null/undefined <-> nil, boolean, BigInt <-> i64, number <-> f64, string,
// Uint8Array/Buffer <-> bytes, Array <-> list, plain object <-> map, ActorRef <-> actor.
class ActorRef {
  constructor(id) { this.id = BigInt(id); }
}

function encodeValue(v) {
  const parts = [];
  const u32 = (n) => { const b = Buffer.alloc(4); b.writeUInt32LE(n); parts.push(b); };
  const w = (x) => {
    if (x === null || x === undefined) parts.push(Buffer.from([0]));
    else if (typeof x === 'boolean') parts.push(Buffer.from([1, x ? 1 : 0]));
    else if (typeof x === 'bigint') { const b = Buffer.alloc(9); b[0] = 2; b.writeBigInt64LE(x, 1); parts.push(b); }
    else if (typeof x === 'number') { const b = Buffer.alloc(9); b[0] = 3; b.writeDoubleLE(x, 1); parts.push(b); }
    else if (typeof x === 'string') { const s = Buffer.from(x, 'utf8'); parts.push(Buffer.from([4])); u32(s.length); parts.push(s); }
    else if (x instanceof ActorRef) { const b = Buffer.alloc(9); b[0] = 8; b.writeBigUInt64LE(x.id, 1); parts.push(b); }
    else if (x instanceof Uint8Array) { parts.push(Buffer.from([5])); u32(x.length); parts.push(Buffer.from(x)); }
    else if (Array.isArray(x)) { parts.push(Buffer.from([6])); u32(x.length); x.forEach(w); }
    else if (typeof x === 'object') {
      const entries = Object.entries(x).map(([k, val]) => [Buffer.from(k, 'utf8'), val])
        .sort((a, b) => Buffer.compare(a[0], b[0]));
      parts.push(Buffer.from([7])); u32(entries.length);
      for (const [k, val] of entries) { u32(k.length); parts.push(k); w(val); }
    } else throw new TypeError(`cannot encode ${typeof x} as an atto value`);
  };
  w(v);
  return Buffer.concat(parts);
}

function decodeValue(buf) {
  const b = Buffer.from(buf);
  check(native.valueValidate(b), 'value');   // the core is the validator
  let p = 0;
  const r = () => {
    const tag = b[p++];
    switch (tag) {
      case 0: return null;
      case 1: return b[p++] === 1;
      case 2: { const v = b.readBigInt64LE(p); p += 8; return v; }
      case 3: { const v = b.readDoubleLE(p); p += 8; return v; }
      case 8: { const v = new ActorRef(b.readBigUInt64LE(p)); p += 8; return v; }
      default: {
        const n = b.readUInt32LE(p); p += 4;
        if (tag === 4) { const v = b.toString('utf8', p, p + n); p += n; return v; }
        if (tag === 5) { const v = Buffer.from(b.subarray(p, p + n)); p += n; return v; }
        if (tag === 6) { const out = []; for (let i = 0; i < n; i++) out.push(r()); return out; }
        const out = {};
        for (let i = 0; i < n; i++) {
          const kl = b.readUInt32LE(p); p += 4;
          const k = b.toString('utf8', p, p + kl); p += kl;
          out[k] = r();
        }
        return out;
      }
    }
  };
  return r();
}

// Canonical scalar codecs (ffi-boundary v1): little-endian, bool is exactly 0/1.
const codec = {
  unit: { enc: () => Buffer.alloc(0), dec: () => undefined },
  bool: { enc: (v) => Buffer.from([v ? 1 : 0]), dec: (b) => b[0] === 1 },
  i64: { enc: (v) => { const b = Buffer.alloc(8); b.writeBigInt64LE(BigInt(v)); return b; }, dec: (b) => b.readBigInt64LE(0) },
  f64: { enc: (v) => { const b = Buffer.alloc(8); b.writeDoubleLE(v); return b; }, dec: (b) => b.readDoubleLE(0) },
  utf8: { enc: (v) => Buffer.from(String(v), 'utf8'), dec: (b) => b.toString('utf8') },
  bytes: { enc: (v) => Buffer.from(v || []), dec: (b) => Buffer.from(b) },
  value: { enc: encodeValue, dec: decodeValue },
};
// Undeclared types pass raw bytes so the core is the one that rejects them.
const encode = (kind, v) => (kind ? codec[kind].enc(v) : Buffer.from(v || []));

class Protocol {
  constructor({ receives = {}, sends = {}, stateVersion = 1, fields = {}, onStart = null, onStop = false, answers = {} } = {}) {
    const [st, p] = native.protocolCreate();
    check(st, 'protocolCreate');
    this._p = p;
    this.receivesKinds = {}; this.sendsKinds = {}; this.fields = {};
    for (const [t, k] of Object.entries(receives)) this.receives(t, k);
    for (const [t, k] of Object.entries(sends)) this.sends(t, k);
    for (const [r, types] of Object.entries(answers)) this.answers(r, ...[].concat(types));
    this.state(stateVersion);
    for (const [n, [k, off]] of Object.entries(fields)) this.field(n, k, off);
    this.startKind = null;
    if (onStart) this.onStart(onStart);
    if (onStop) this.onStop();
  }
  onStart(kind) { check(native.protocolOnStart(this._p, kind), 'onStart'); this.startKind = kind; return this; }
  onStop() { check(native.protocolOnStop(this._p), 'onStop'); return this; }
  receives(type, kind) { check(native.protocolReceives(this._p, type, kind), `receives ${type}`); this.receivesKinds[type] = kind; return this; }
  sends(type, kind) { check(native.protocolSends(this._p, type, kind), `sends ${type}`); this.sendsKinds[type] = kind; return this; }
  // Declares the possible answers of a request. A reply of another type is refused, and an upgrade
  // that changes the answers lets the old handler finish the requests it was sent.
  answers(request, ...types) {
    for (const t of types) check(native.protocolAnswers(this._p, request, t), `answers ${request} -> ${t}`);
    return this;
  }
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
    if (this.isMigration) rt._beginMigration(self);
    this.proto = rt._protocols.get(self);
  }
  get isMigration() { return this.kind === 1; }
  get isStart() { return this.kind === 2; }
  get isStop() { return this.kind === 3; }
  get value() {
    const kind = [null, 'i64', this.proto.startKind, 'unit'][this.kind] || this.proto.receivesKinds[this.type];
    return codec[kind].dec(this.payload);
  }
  send(to, type, value) { check(native.turnSend(this._s, this._t, to, type, encode(this.proto.sendsKinds[type], value)), `turnSend ${type}`); }
  // Answers an ask (at most once), or sends back to the sender for ordinary mail.
  reply(type, value) {
    check(native.turnReply(this._s, this._t, type, encode(this.proto.sendsKinds[type], value)), `turnReply ${type}`);
  }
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

// One actor compiled by atto-source.llvm or atto-source.cranelift and linked with
// native_image_stub.c. sha256 (hex or 32 bytes) refuses any other file before its
// code runs. manifest is a file the compiler wrote next to the image: either kind
// gives the real field names, and an .attoabi also says whether it replies. Native code is trusted: a crash in it ends this process.
class NativeImage {
  constructor(file, actorType, { sha256, manifest } = {}) {
    if (!native.nativeImageLoad) throw new Error('this build cannot run native images');
    const digest = typeof sha256 === 'string' ? Buffer.from(sha256, 'hex') : sha256;
    if (digest !== undefined && digest.length !== 32) throw new RangeError('sha256 must be 64 hex digits or 32 bytes');
    fs.accessSync(file, fs.constants.R_OK); // a missing file is Node's error to throw
    const [st, image] = native.nativeImageLoad(String(file), digest, actorType);
    check(st, `loadImage ${file}`);
    this._p = image;
    this.actorType = actorType;
    if (manifest !== undefined) {
      check(native.nativeImageDescribe(image, fs.readFileSync(manifest)), `manifest ${manifest} does not describe ${file}`);
    }
  }
}

class Runtime {
  constructor({ substrate = 'node', tenantBudget = 64n << 20n } = {}) {
    const [st, s] = native.systemCreate(ABI_MAJOR, substrate, BigInt(tenantBudget));
    check(st, 'systemCreate');
    this._s = s;
    this._handlers = new Map(); this._protocols = new Map(); this._previous = new Map();
    this._pending = new Map(); // actor -> [handler, protocol] that waits for its MIGRATE turn
    this._native = new Set(); // ids of compiled actors
  }
  close() { if (this._s) { native.systemDestroy(this._s); this._s = null; } }
  spawn(name, protocol, handler, { maxHeap = 64 << 10, mailbox = 0, init } = {}) {
    const initBytes = protocol.startKind ? encode(protocol.startKind, init) : Buffer.alloc(0);
    const [st, id] = native.actorSpawn(this._s, name, 'javascript', protocol._p, initBytes, BigInt(maxHeap), mailbox);
    check(st, `spawn ${name}`);
    this._handlers.set(id, handler); this._protocols.set(id, protocol);
    return id;
  }
  loadImage(file, actorType, options) { return new NativeImage(file, actorType, options); }
  // Run a compiled actor. It takes int messages of type `message` and answers with
  // ints of type `reply`. An image loaded with its .attoabi file knows whether it
  // replies; reply is then 'Reply' unless named. Without that file, leave reply out if it
  // never sends: a call then throws ATTO_E_NO_REPLY instead of returning a made-up 0.
  spawnNative(name, image, { message = 'Message', reply = null, maxHeap = 64 << 10, mailbox = 0 } = {}) {
    const [st, id] = native.nativeSpawn(this._s, image._p, name, message, reply, BigInt(maxHeap), mailbox);
    check(st, `spawnNative ${name}`);
    this._protocols.set(id, { receivesKinds: { [message]: 'i64' }, sendsKinds: { [reply || 'Reply']: 'i64' } });
    this._native.add(id);
    return id;
  }
  // Give a live compiled actor new code between two of its turns. State, mailbox and
  // id stay. Throws ATTO_E_STATE if no rule can convert its state, or while an
  // earlier migration still waits. A failed migration keeps the old state and code.
  publish(actor, image) {
    if (!this._native.has(actor)) throw new AttoError(S.ATTO_E_NO_SUCH_ACTOR, 'publish: not a native actor');
    check(native.nativePublish(this._s, actor, image._p), 'publish');
  }
  // Hot upgrade. The old handler first finishes mail that only the old protocol can read.
  // Then handler gets the MIGRATE turn (turn.isMigration) and all later mail. Until then,
  // a send that only one of the two protocols can read throws.
  upgrade(actor, protocol, handler) {
    if (this._native.has(actor)) throw new AttoError(S.ATTO_E_STATE, 'upgrade: use publish() for a native actor');
    check(native.actorUpgrade(this._s, actor, protocol._p), 'upgrade');
    this._pending.set(actor, [handler, protocol]);
  }
  // Roll a waiting upgrade back if its MIGRATE turn has not started in waitMs from now, or at once
  // for 0. The old handler keeps all mail, and controls() reports ROLLED_BACK with ATTO_E_TIMEOUT.
  // Throws ATTO_E_STATE if no upgrade waits.
  upgradeLimit(actor, waitMs) { check(native.actorUpgradeLimit(this._s, actor, BigInt(waitMs)), 'upgradeLimit'); }
  _beginMigration(actor) {
    const next = this._pending.get(actor);
    if (!next) return;
    this._pending.delete(actor);
    this._previous.set(actor, [this._handlers.get(actor), this._protocols.get(actor)]);
    this._handlers.set(actor, next[0]); this._protocols.set(actor, next[1]);
  }
  send(to, type, value) {
    const p = this._protocols.get(to);
    check(native.send(this._s, to, type, encode(p && p.receivesKinds[type], value)), `send ${type}`);
  }
  // Request with a one-shot reply ticket. poll(): null while pending, {type, value} once replied,
  // throws AttoError with the outcome otherwise (ATTO_E_NO_REPLY, ATTO_E_GUEST_FAULT, ...).
  ask(to, type, value) {
    const p = this._protocols.get(to);
    const [st, k] = native.ask(this._s, to, type, encode(p && p.receivesKinds[type], value));
    check(st, `ask ${type}`);
    return {
      id: k,
      poll: () => {
        const [pst, outcome, rtype, payload, kind] = native.askPoll(this._s, k);
        if (pst === S.ATTO_IDLE) return null;
        check(pst, 'askPoll');
        check(outcome, 'ask');
        return { type: rtype, value: kind === null ? null : codec[kind].dec(payload) };
      },
      cancel: () => check(native.askCancel(this._s, k), 'askCancel'),
    };
  }
  // ask() then run turns on this thread until it settles.
  call(to, type, value) {
    const a = this.ask(to, type, value);
    for (;;) {
      const r = a.poll();
      if (r) return r;
      if (!this.runOnce()) throw new AttoError(S.ATTO_E_STATE, 'call: idle before the ask settled');
    }
  }
  sendRaw(to, type, bytes) { check(native.send(this._s, to, type, Buffer.from(bytes)), `send ${type}`); }
  stop(actor) { check(native.actorStop(this._s, actor), 'stop'); }
  state(actor) { const [st, v] = native.actorState(this._s, actor); check(st, 'state'); return v; }
  runOnce() {
    const [st, t] = native.nextTurn(this._s);
    if (st === S.ATTO_IDLE) return false;
    check(st, 'nextTurn');
    if (this._native.size) {
      const ran = native.nativeRunTurn(this._s, t);
      if (ran !== S.ATTO_E_NO_SUCH_ACTOR) { check(ran, 'nativeRunTurn'); return true; } // else it is ours
    }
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
  Runtime, Protocol, Turn, NativeImage, AttoError, codec, HOST, ActorState, Control, Status: S, ActorRef, encodeValue, decodeValue,
  abiVersion: native.abiVersion,
};
