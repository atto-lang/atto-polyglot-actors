// Package atto is the Go binding for the atto actor host ABI (src/include/atto/actor.h).
//
// Handlers run on the goroutine that calls Run. A handler that returns an error
// or panics ends its turn with ATTO_E_GUEST_FAULT; panics are recovered here and
// never unwind into C. Tickets may be woken from any goroutine.
package atto

/*
#cgo CFLAGS: -std=c11 -O2 -I${SRCDIR}/../../src/include
#cgo linux LDFLAGS: -lpthread
#include <stdlib.h>
#include "atto/actor.h"
*/
import "C"

import (
	"encoding/binary"
	"fmt"
	"math"
	"sync"
	"unsafe"
)

type ActorID = uint64

const Host ActorID = 0

// Status codes.
const (
	OK          = 0
	Idle        = 1
	InvalidArg  = -1
	AbiMismatch = -2
	NoSuchActor = -3
	Stale       = -4
	NotInTurn   = -5
	ProtocolErr = -6
	Payload     = -7
	Budget      = -8
	Admission   = -9
	Bounds      = -10
	MailboxFull = -11
	Buffer      = -12
	TicketErr   = -13
	State       = -14
	GuestFault  = -15
	NoMemory    = -16
)

const (
	Running = 1
	Failed  = 2
	Stopped = 3
)

const (
	ControlFailed     = 1
	ControlStopped    = 2
	ControlDeadLetter = 3
	ControlUpgraded   = 4
	ControlRolledBack = 5
)

// Error carries an atto_status.
type Error struct {
	Status int
	What   string
}

func (e *Error) Error() string {
	return fmt.Sprintf("%s: %s", e.What, C.GoString(C.atto_status_name(C.atto_status(e.Status))))
}

func check(st C.atto_status, what string) error {
	if st != OK {
		return &Error{Status: int(st), What: what}
	}
	return nil
}

// ---- canonical v1 scalar codecs --------------------------------------------------

func EncodeI64(v int64) []byte { b := make([]byte, 8); binary.LittleEndian.PutUint64(b, uint64(v)); return b }
func DecodeI64(b []byte) int64  { return int64(binary.LittleEndian.Uint64(b)) }
func EncodeF64(v float64) []byte {
	b := make([]byte, 8)
	binary.LittleEndian.PutUint64(b, math.Float64bits(v))
	return b
}
func DecodeF64(b []byte) float64 { return math.Float64frombits(binary.LittleEndian.Uint64(b)) }
func EncodeBool(v bool) []byte {
	if v {
		return []byte{1}
	}
	return []byte{0}
}

// cbytes copies b into C memory (cgo forbids passing Go pointers that C might retain;
// the core copies anyway, but this keeps the rules obvious). Caller frees.
func cbytes(b []byte) (*C.uint8_t, C.uint32_t) {
	if len(b) == 0 {
		return nil, 0
	}
	return (*C.uint8_t)(C.CBytes(b)), C.uint32_t(len(b))
}

func cstr(s string) *C.char { return C.CString(s) }

// ---- protocol ----------------------------------------------------------------------

// Protocol is the language-neutral protocol + state schema; copied by the runtime at spawn.
type Protocol struct {
	raw    *C.atto_protocol
	fields map[string]uint32
}

func NewProtocol() (*Protocol, error) {
	p := &Protocol{fields: map[string]uint32{}}
	if err := check(C.atto_protocol_create(&p.raw), "protocol_create"); err != nil {
		return nil, err
	}
	return p, nil
}

// Close releases the builder (the runtime keeps its own copy).
func (p *Protocol) Close() { C.atto_protocol_destroy(p.raw) }

func (p *Protocol) entry(fn func(*C.atto_protocol, *C.char, *C.char) C.atto_status, ty, kind string) error {
	t, k := cstr(ty), cstr(kind)
	defer C.free(unsafe.Pointer(t))
	defer C.free(unsafe.Pointer(k))
	return check(fn(p.raw, t, k), ty)
}

func (p *Protocol) Receives(ty, kind string) error {
	return p.entry(func(r *C.atto_protocol, t, k *C.char) C.atto_status { return C.atto_protocol_receives(r, t, k) }, ty, kind)
}

func (p *Protocol) Sends(ty, kind string) error {
	return p.entry(func(r *C.atto_protocol, t, k *C.char) C.atto_status { return C.atto_protocol_sends(r, t, k) }, ty, kind)
}

func (p *Protocol) State(version uint32) error {
	return check(C.atto_protocol_state(p.raw, C.uint32_t(version)), "state")
}

func (p *Protocol) Field(name, kind string, offset uint32) error {
	n, k := cstr(name), cstr(kind)
	defer C.free(unsafe.Pointer(n))
	defer C.free(unsafe.Pointer(k))
	if err := check(C.atto_protocol_field(p.raw, n, k, C.uint32_t(offset)), name); err != nil {
		return err
	}
	p.fields[name] = offset
	return nil
}

// MustProtocol builds a protocol from receives/sends/fields maps, panicking on error.
func MustProtocol(receives, sends map[string]string, version uint32, fields map[string]Field) *Protocol {
	p, err := NewProtocol()
	if err == nil {
		for t, k := range receives {
			if err = p.Receives(t, k); err != nil {
				break
			}
		}
	}
	if err == nil {
		for t, k := range sends {
			if err = p.Sends(t, k); err != nil {
				break
			}
		}
	}
	if err == nil {
		err = p.State(version)
	}
	if err == nil {
		for n, f := range fields {
			if err = p.Field(n, f.Kind, f.Offset); err != nil {
				break
			}
		}
	}
	if err != nil {
		panic(err)
	}
	return p
}

type Field struct {
	Kind   string
	Offset uint32
}

// ---- turn --------------------------------------------------------------------------

// Turn is one turn of one actor; valid only inside the handler it is passed to.
type Turn struct {
	s       *C.atto_system
	t       C.atto_turn_id
	rt      *Runtime
	proto   *Protocol
	Self    ActorID
	Sender  ActorID
	Kind    int
	Type    string
	Payload []byte
}

func (t *Turn) IsMigration() bool { return t.Kind == 1 }

func (t *Turn) Send(to ActorID, ty string, payload []byte) error {
	c := cstr(ty)
	defer C.free(unsafe.Pointer(c))
	b, n := cbytes(payload)
	defer C.free(unsafe.Pointer(b))
	return check(C.atto_turn_send(t.s, t.t, C.atto_actor_id(to), c, b, n), "turn_send "+ty)
}

func (t *Turn) Reply(ty string, payload []byte) error { return t.Send(t.Sender, ty, payload) }

func (t *Turn) off(f string) (C.uint32_t, error) {
	o, ok := t.proto.fields[f]
	if !ok {
		return 0, &Error{InvalidArg, "no field " + f}
	}
	return C.uint32_t(o), nil
}

func (t *Turn) GetI64(f string) (int64, error) {
	o, err := t.off(f)
	if err != nil {
		return 0, err
	}
	var v C.int64_t
	st := C.atto_heap_get_i64(t.s, t.t, o, &v)
	return int64(v), check(st, "heap_get_i64")
}

func (t *Turn) SetI64(f string, v int64) error {
	o, err := t.off(f)
	if err != nil {
		return err
	}
	return check(C.atto_heap_set_i64(t.s, t.t, o, C.int64_t(v)), "heap_set_i64")
}

func (t *Turn) GetF64(f string) (float64, error) {
	o, err := t.off(f)
	if err != nil {
		return 0, err
	}
	var v C.double
	st := C.atto_heap_get_f64(t.s, t.t, o, &v)
	return float64(v), check(st, "heap_get_f64")
}

func (t *Turn) SetF64(f string, v float64) error {
	o, err := t.off(f)
	if err != nil {
		return err
	}
	return check(C.atto_heap_set_f64(t.s, t.t, o, C.double(v)), "heap_set_f64")
}

func (t *Turn) GetBool(f string) (bool, error) {
	o, err := t.off(f)
	if err != nil {
		return false, err
	}
	var v C.uint8_t
	st := C.atto_heap_get_bool(t.s, t.t, o, &v)
	return v == 1, check(st, "heap_get_bool")
}

func (t *Turn) SetBool(f string, v bool) error {
	o, err := t.off(f)
	if err != nil {
		return err
	}
	var b C.uint8_t
	if v {
		b = 1
	}
	return check(C.atto_heap_set_bool(t.s, t.t, o, b), "heap_set_bool")
}

// Ticket returns a one-shot wake ticket usable from any goroutine.
func (t *Turn) Ticket() (*Ticket, error) {
	var k C.atto_ticket_id
	if err := check(C.atto_turn_ticket(t.s, t.t, &k), "turn_ticket"); err != nil {
		return nil, err
	}
	return &Ticket{rt: t.rt, ID: uint64(k)}, nil
}

type Ticket struct {
	rt *Runtime
	ID uint64
}

func (k *Ticket) Wake(ty string, payload []byte) error {
	c := cstr(ty)
	defer C.free(unsafe.Pointer(c))
	b, n := cbytes(payload)
	defer C.free(unsafe.Pointer(b))
	return check(C.atto_wake(k.rt.s, C.atto_ticket_id(k.ID), c, b, n), "wake "+ty)
}

func (k *Ticket) Cancel() error {
	return check(C.atto_ticket_cancel(k.rt.s, C.atto_ticket_id(k.ID)), "ticket_cancel")
}

// ---- runtime -----------------------------------------------------------------------

type Handler func(*Turn) error

type Message struct {
	Sender  ActorID
	Type    string
	Payload []byte
}

type Control struct {
	Actor  ActorID
	Kind   int
	Detail int
}

type slot struct {
	h Handler
	p *Protocol
}

// Runtime owns one atto system. Several goroutines may call Run concurrently.
type Runtime struct {
	s        *C.atto_system
	mu       sync.Mutex
	actors   map[ActorID]slot
	previous map[ActorID]slot
}

func NewRuntime(substrate string, tenantBudget uint64) (*Runtime, error) {
	c := cstr(substrate)
	defer C.free(unsafe.Pointer(c))
	rt := &Runtime{actors: map[ActorID]slot{}, previous: map[ActorID]slot{}}
	if err := check(C.atto_system_create(C.ATTO_ABI_MAJOR, c, C.uint64_t(tenantBudget), &rt.s), "system_create"); err != nil {
		return nil, err
	}
	return rt, nil
}

func AbiVersion() uint32 { return uint32(C.atto_abi_version()) }

func (rt *Runtime) Close() {
	if rt.s != nil {
		C.atto_system_destroy(rt.s)
		rt.s = nil
	}
}

func (rt *Runtime) Spawn(name string, p *Protocol, h Handler, maxHeap uint64) (ActorID, error) {
	n, l := cstr(name), cstr("go")
	defer C.free(unsafe.Pointer(n))
	defer C.free(unsafe.Pointer(l))
	var id C.atto_actor_id
	if err := check(C.atto_actor_spawn(rt.s, n, l, p.raw, C.uint64_t(maxHeap), 0, &id), "spawn "+name); err != nil {
		return 0, err
	}
	rt.mu.Lock()
	rt.actors[ActorID(id)] = slot{h, p}
	rt.mu.Unlock()
	return ActorID(id), nil
}

// Upgrade: h receives the MIGRATE turn first; on failure the core restores the heap
// and Run restores the previous handler/protocol.
func (rt *Runtime) Upgrade(id ActorID, p *Protocol, h Handler) error {
	if err := check(C.atto_actor_upgrade(rt.s, C.atto_actor_id(id), p.raw), "upgrade"); err != nil {
		return err
	}
	rt.mu.Lock()
	rt.previous[id] = rt.actors[id]
	rt.actors[id] = slot{h, p}
	rt.mu.Unlock()
	return nil
}

func (rt *Runtime) Send(to ActorID, ty string, payload []byte) error {
	c := cstr(ty)
	defer C.free(unsafe.Pointer(c))
	b, n := cbytes(payload)
	defer C.free(unsafe.Pointer(b))
	return check(C.atto_send(rt.s, C.atto_actor_id(to), c, b, n), "send "+ty)
}

func (rt *Runtime) Stop(id ActorID) error {
	return check(C.atto_actor_stop(rt.s, C.atto_actor_id(id)), "stop")
}

func (rt *Runtime) State(id ActorID) (int, error) {
	var v C.int32_t
	st := C.atto_actor_state(rt.s, C.atto_actor_id(id), &v)
	return int(v), check(st, "state")
}

func (rt *Runtime) open(t C.atto_turn_id) (*Turn, error) {
	var self, sender C.atto_actor_id
	var kind C.int32_t
	if err := check(C.atto_turn_info(rt.s, t, &self, &sender, &kind), "turn_info"); err != nil {
		return nil, err
	}
	var tl, pl C.uint32_t
	if err := check(C.atto_turn_message(rt.s, t, nil, 0, &tl, nil, 0, &pl), "turn_message"); err != nil {
		return nil, err
	}
	tb := (*C.char)(C.malloc(C.size_t(tl + 1)))
	defer C.free(unsafe.Pointer(tb))
	pb := (*C.uint8_t)(C.malloc(C.size_t(pl + 1)))
	defer C.free(unsafe.Pointer(pb))
	if err := check(C.atto_turn_message(rt.s, t, tb, tl+1, &tl, pb, pl, &pl), "turn_message"); err != nil {
		return nil, err
	}
	rt.mu.Lock()
	sl := rt.actors[ActorID(self)]
	rt.mu.Unlock()
	return &Turn{s: rt.s, t: t, rt: rt, proto: sl.p, Self: ActorID(self), Sender: ActorID(sender), Kind: int(kind),
		Type: C.GoStringN(tb, C.int(tl)), Payload: C.GoBytes(unsafe.Pointer(pb), C.int(pl))}, nil
}

func (rt *Runtime) invoke(t *Turn) (outcome C.atto_status) {
	defer func() {
		if recover() != nil { // guest fault: never unwind into C
			outcome = GuestFault
		}
	}()
	rt.mu.Lock()
	h := rt.actors[t.Self].h
	rt.mu.Unlock()
	if h == nil || h(t) != nil {
		return GuestFault
	}
	return OK
}

// RunOnce runs one turn; false when idle.
func (rt *Runtime) RunOnce() (bool, error) {
	var t C.atto_turn_id
	st := C.atto_next_turn(rt.s, &t)
	if st == Idle {
		return false, nil
	}
	if err := check(st, "next_turn"); err != nil {
		return false, err
	}
	turn, err := rt.open(t)
	outcome := C.atto_status(GuestFault)
	if err == nil {
		outcome = rt.invoke(turn)
	}
	if err := check(C.atto_turn_end(rt.s, t, outcome), "turn_end"); err != nil {
		return true, err
	}
	if turn != nil && turn.IsMigration() {
		rt.mu.Lock()
		if prev, ok := rt.previous[turn.Self]; ok {
			delete(rt.previous, turn.Self)
			if outcome != OK {
				rt.actors[turn.Self] = prev
			}
		}
		rt.mu.Unlock()
	}
	return true, nil
}

func (rt *Runtime) Run() (int, error) {
	n := 0
	for {
		ran, err := rt.RunOnce()
		if err != nil || !ran {
			return n, err
		}
		n++
	}
}

// Recv returns the next message actors sent to Host, or nil.
func (rt *Runtime) Recv() (*Message, error) {
	var sender C.atto_actor_id
	var tl, pl C.uint32_t
	st := C.atto_host_recv(rt.s, &sender, nil, 0, &tl, nil, 0, &pl)
	if st == Idle {
		return nil, nil
	}
	if st != Buffer {
		return nil, check(st, "host_recv")
	}
	tb := (*C.char)(C.malloc(C.size_t(tl + 1)))
	defer C.free(unsafe.Pointer(tb))
	pb := (*C.uint8_t)(C.malloc(C.size_t(pl + 1)))
	defer C.free(unsafe.Pointer(pb))
	if err := check(C.atto_host_recv(rt.s, &sender, tb, tl+1, &tl, pb, pl, &pl), "host_recv"); err != nil {
		return nil, err
	}
	return &Message{ActorID(sender), C.GoStringN(tb, C.int(tl)), C.GoBytes(unsafe.Pointer(pb), C.int(pl))}, nil
}

func (rt *Runtime) Controls() []Control {
	var out []Control
	var a C.atto_actor_id
	var k, d C.int32_t
	for C.atto_next_control(rt.s, &a, &k, &d) == OK {
		out = append(out, Control{ActorID(a), int(k), int(d)})
	}
	return out
}

// Stats returns (reserved, committed, live actors).
func (rt *Runtime) Stats() (uint64, uint64, uint32, error) {
	var r, c C.uint64_t
	var n C.uint32_t
	st := C.atto_system_stats(rt.s, &r, &c, &n)
	return uint64(r), uint64(c), uint32(n), check(st, "stats")
}

func (rt *Runtime) AbiJSON(id ActorID) (string, error) {
	var n C.uint32_t
	st := C.atto_actor_abi_json(rt.s, C.atto_actor_id(id), nil, 0, &n)
	if st != Buffer {
		return "", check(st, "abi_json")
	}
	b := (*C.char)(C.malloc(C.size_t(n + 1)))
	defer C.free(unsafe.Pointer(b))
	if err := check(C.atto_actor_abi_json(rt.s, C.atto_actor_id(id), b, n+1, &n), "abi_json"); err != nil {
		return "", err
	}
	return C.GoStringN(b, C.int(n)), nil
}
