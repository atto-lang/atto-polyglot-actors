package atto

// Conformance scenario for the Go binding (mirrors src/tests/test_core.c).

import (
	"bytes"
	"errors"
	"reflect"
	"strings"
	"testing"
)

func counterProto() *Protocol {
	return MustProtocol(map[string]string{"Inc": "i64", "Get": "unit", "Boom": "unit"},
		map[string]string{"Value": "i64"}, 1, map[string]Field{"count": {"i64", 0}})
}

func counter(t *Turn) error {
	switch t.Type {
	case "Inc":
		c, err := t.GetI64("count")
		if err != nil {
			return err
		}
		return t.SetI64("count", c+DecodeI64(t.Payload))
	case "Get":
		c, err := t.GetI64("count")
		if err != nil {
			return err
		}
		return t.Reply("Value", EncodeI64(c))
	case "Boom":
		_ = t.Reply("Value", EncodeI64(-1))
		panic("guest bug")
	}
	return nil
}

func newRT(t *testing.T, budget uint64) *Runtime {
	rt, err := NewRuntime("go", budget)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(rt.Close)
	return rt
}

func status(err error) int {
	var e *Error
	if errors.As(err, &e) {
		return e.Status
	}
	return 0
}

func TestRoundTripAndIsolation(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, _ := rt.Spawn("a", counterProto(), counter, 65536)
	b, _ := rt.Spawn("b", counterProto(), counter, 65536)
	rt.Send(a, "Inc", EncodeI64(40))
	rt.Send(a, "Inc", EncodeI64(2))
	rt.Send(b, "Inc", EncodeI64(1000))
	rt.Send(a, "Get", nil)
	rt.Send(b, "Get", nil)
	if n, err := rt.Run(); n != 5 || err != nil {
		t.Fatalf("run = %d, %v", n, err)
	}
	got := map[ActorID]int64{}
	for m, _ := rt.Recv(); m != nil; m, _ = rt.Recv() {
		got[m.Sender] = DecodeI64(m.Payload)
	}
	if got[a] != 42 || got[b] != 1000 || len(got) != 2 {
		t.Fatalf("got %v", got)
	}
}

func TestNeutralTypeContract(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, _ := rt.Spawn("a", counterProto(), counter, 65536)
	if s := status(rt.Send(a, "Nope", nil)); s != ProtocolErr {
		t.Fatalf("undeclared: %d", s)
	}
	if s := status(rt.Send(a, "Inc", []byte{1, 2})); s != Payload {
		t.Fatalf("short i64: %d", s)
	}
	f, _ := rt.Spawn("f", MustProtocol(map[string]string{"Flag": "bool"}, nil, 1, nil), func(*Turn) error { return nil }, 64)
	if s := status(rt.Send(f, "Flag", []byte{2})); s != Payload {
		t.Fatalf("bool 2: %d", s)
	}
}

func TestPanicIsContainedGuestFault(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, _ := rt.Spawn("a", counterProto(), counter, 65536)
	before, _, _, _ := rt.Stats()
	rt.Send(a, "Boom", nil)
	rt.Run()
	if st, _ := rt.State(a); st != Failed {
		t.Fatalf("state %d", st)
	}
	if m, _ := rt.Recv(); m != nil {
		t.Fatal("staged send leaked")
	}
	if after, _, _, _ := rt.Stats(); after != before-65536 {
		t.Fatalf("reserved %d -> %d", before, after)
	}
	c := rt.Controls()
	if len(c) != 1 || c[0] != (Control{a, ControlFailed, GuestFault}) {
		t.Fatalf("controls %v", c)
	}
}

func TestAdmission(t *testing.T) {
	rt := newRT(t, 100000)
	if _, err := rt.Spawn("a", counterProto(), counter, 80000); err != nil {
		t.Fatal(err)
	}
	if _, err := rt.Spawn("b", counterProto(), counter, 80000); status(err) != Admission {
		t.Fatalf("admission: %v", err)
	}
}

func TestWakeTicketFromGoroutine(t *testing.T) {
	rt := newRT(t, 64<<20)
	var ticket *Ticket
	p := MustProtocol(map[string]string{"Start": "unit", "Done": "i64"}, map[string]string{"Value": "i64"}, 1, nil)
	a, _ := rt.Spawn("w", p, func(t *Turn) error {
		if t.Type == "Start" {
			var err error
			ticket, err = t.Ticket()
			return err
		}
		return t.Send(Host, "Value", EncodeI64(DecodeI64(t.Payload)*2))
	}, 4096)
	rt.Send(a, "Start", nil)
	rt.Run()
	done := make(chan error)
	go func() { done <- ticket.Wake("Done", EncodeI64(21)) }()
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	if s := status(ticket.Wake("Done", EncodeI64(1))); s != TicketErr {
		t.Fatalf("second wake: %d", s)
	}
	rt.Run()
	if m, _ := rt.Recv(); m == nil || DecodeI64(m.Payload) != 42 {
		t.Fatalf("got %v", m)
	}
}

func TestHotUpgradeWithRollback(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, _ := rt.Spawn("a", counterProto(), counter, 65536)
	rt.Send(a, "Inc", EncodeI64(5))
	rt.Run()
	v2 := func() *Protocol {
		return MustProtocol(map[string]string{"Get": "unit"}, map[string]string{"Value": "f64"}, 2,
			map[string]Field{"count": {"i64", 0}, "avg": {"f64", 8}})
	}
	rt.Upgrade(a, v2(), func(t *Turn) error { t.SetI64("count", 999); return errors.New("migration bug") })
	rt.Run()
	rt.Send(a, "Get", nil)
	rt.Run()
	if m, _ := rt.Recv(); m == nil || DecodeI64(m.Payload) != 5 {
		t.Fatalf("rollback: %v", m)
	}
	rt.Upgrade(a, v2(), func(t *Turn) error {
		if t.IsMigration() {
			c, _ := t.GetI64("count")
			return t.SetF64("avg", float64(c)/2)
		}
		v, _ := t.GetF64("avg")
		return t.Reply("Value", EncodeF64(v))
	})
	rt.Run()
	rt.Send(a, "Get", nil)
	rt.Run()
	if m, _ := rt.Recv(); m == nil || DecodeF64(m.Payload) != 2.5 {
		t.Fatalf("migrated: %v", m)
	}
	c := rt.Controls()
	if len(c) != 2 || c[0].Kind != ControlRolledBack || c[1].Kind != ControlUpgraded {
		t.Fatalf("controls %v", c)
	}
}

func TestOldMailFinishesOnTheOldHandler(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, _ := rt.Spawn("a", counterProto(), counter, 65536)
	rt.Send(a, "Inc", EncodeI64(5))
	rt.Send(a, "Get", nil)
	rt.Send(a, "Inc", EncodeI64(2))
	rt.Send(a, "Get", nil)
	v2 := MustProtocol(map[string]string{"Get": "unit"}, map[string]string{"Value": "f64"}, 2,
		map[string]Field{"count": {"i64", 0}, "half": {"f64", 8}})
	err := rt.Upgrade(a, v2, func(t *Turn) error { // v2 cannot read Inc
		if t.IsMigration() {
			c, _ := t.GetI64("count")
			return t.SetF64("half", float64(c)/2)
		}
		v, _ := t.GetF64("half")
		return t.Reply("Value", EncodeF64(v))
	})
	if err != nil {
		t.Fatal(err)
	}
	if s := status(rt.Send(a, "Inc", EncodeI64(1))); s != ProtocolErr {
		t.Fatalf("only the old protocol reads Inc: %d", s)
	}
	rt.Run()
	if m, _ := rt.Recv(); m == nil || DecodeI64(m.Payload) != 5 {
		t.Fatalf("before the last Inc: %v", m)
	}
	if m, _ := rt.Recv(); m == nil || DecodeF64(m.Payload) != 3.5 {
		t.Fatalf("behind it: %v", m)
	}
	if c := rt.Controls(); len(c) != 1 || c[0].Kind != ControlUpgraded {
		t.Fatalf("controls %v", c)
	}
}

func TestUpgradeThatWaitsTooLong(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, _ := rt.Spawn("a", counterProto(), counter, 65536)
	v2 := MustProtocol(map[string]string{"Get": "unit"}, map[string]string{"Value": "f64"}, 2, nil)
	rt.Send(a, "Inc", EncodeI64(5))
	givenUp := false
	if err := rt.Upgrade(a, v2, func(t *Turn) error { givenUp = true; return nil }); err != nil {
		t.Fatal(err)
	}
	if err := rt.UpgradeLimit(a, 60000); err != nil {
		t.Fatal(err)
	}
	if s := status(rt.Send(a, "Inc", EncodeI64(1))); s != ProtocolErr {
		t.Fatalf("it still waits: %d", s)
	}
	if err := rt.UpgradeLimit(a, 0); err != nil {
		t.Fatal(err)
	}
	if c := rt.Controls(); len(c) != 1 || c[0].Actor != a || c[0].Kind != ControlRolledBack || c[0].Detail != Timeout {
		t.Fatalf("controls %v", c)
	}
	if s := status(rt.UpgradeLimit(a, 0)); s != State {
		t.Fatalf("no upgrade waits: %d", s)
	}
	rt.Send(a, "Inc", EncodeI64(2))
	rt.Send(a, "Get", nil)
	rt.Run()
	if m, _ := rt.Recv(); m == nil || DecodeI64(m.Payload) != 7 {
		t.Fatalf("no mail may be lost: %v", m)
	}
	if err := rt.Upgrade(a, v2, func(t *Turn) error { return nil }); err != nil {
		t.Fatal(err)
	}
	rt.Run()
	if c := rt.Controls(); givenUp || len(c) != 1 || c[0].Kind != ControlUpgraded {
		t.Fatalf("the next upgrade: %v %v", givenUp, c)
	}
}

func TestOldHandlerAnswersWhatItWasAsked(t *testing.T) {
	rt := newRT(t, 64<<20)
	proto := func(kind string, version uint32) *Protocol {
		p := MustProtocol(map[string]string{"Get": "unit"}, map[string]string{"Value": kind}, version, nil)
		if err := p.Answers("Get", "Value"); err != nil {
			t.Fatal(err)
		}
		return p
	}
	a, _ := rt.Spawn("a", proto("i64", 1), func(t *Turn) error { return t.Reply("Value", EncodeI64(5)) }, 65536)
	asked, err := rt.Ask(a, "Get", nil)
	if err != nil {
		t.Fatal(err)
	}
	err = rt.Upgrade(a, proto("f64", 2), func(t *Turn) error {
		if t.IsMigration() {
			return nil
		}
		return t.Reply("Value", EncodeF64(2.5))
	})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := rt.Ask(a, "Get", nil); status(err) != ProtocolErr {
		t.Fatalf("the answer of Get is changing: %v", err)
	}
	rt.Run()
	if r, err := asked.Poll(); err != nil || r == nil || r.Kind != "i64" || DecodeI64(r.Payload) != 5 {
		t.Fatalf("asked before the upgrade: %v %v", r, err)
	}
	if r, err := rt.Call(a, "Get", nil); err != nil || r.Kind != "f64" || DecodeF64(r.Payload) != 2.5 {
		t.Fatalf("asked after it: %v %v", r, err)
	}
}

func TestActorDescription(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, _ := rt.Spawn("counter", counterProto(), counter, 65536)
	j, err := rt.AbiJSON(a)
	if err != nil || !strings.Contains(j, `"guest_language":"go"`) {
		t.Fatalf("%q %v", j, err)
	}
}

// ---- merged from PR #1: echo over request/reply with structured values, lifecycle ----

func TestEchoCallWithStructuredValues(t *testing.T) {
	rt := newRT(t, 64<<20)
	p := MustProtocol(map[string]string{"Echo": "value", "Ignore": "unit"}, map[string]string{"Echoed": "value"}, 1, nil)
	e, _ := rt.Spawn("echo", p, func(t *Turn) error {
		if t.Type != "Echo" {
			return nil
		}
		v, err := t.Value()
		if err != nil {
			return err
		}
		out, err := EncodeValue(map[string]any{"echoed": v})
		if err != nil {
			return err
		}
		return t.Reply("Echoed", out)
	}, 4096)
	msg := map[string]any{"z": []any{int64(1), 2.5, "three", nil, true, Bytes{0, 255}}, "a": ActorRef(e),
		"nested": map[string]any{"k": map[string]any{}}}
	enc, err := EncodeValue(msg)
	if err != nil {
		t.Fatal(err)
	}
	r, err := rt.Call(e, "Echo", enc)
	if err != nil || r.Type != "Echoed" {
		t.Fatalf("call: %v %v", r, err)
	}
	got, err := DecodeValue(r.Payload)
	if err != nil || !reflect.DeepEqual(got, map[string]any{"echoed": msg}) {
		t.Fatalf("got %#v %v", got, err)
	}
	a, _ := EncodeValue(map[string]any{"b": 1, "a": 2})
	b, _ := EncodeValue(map[string]any{"a": 2, "b": 1})
	if !bytes.Equal(a, b) {
		t.Fatal("not canonical")
	}
	if _, err := rt.Call(e, "Ignore", nil); status(err) != NoReply {
		t.Fatalf("no reply: %v", err)
	}
	if s := status(rt.Send(e, "Echo", []byte{7, 2, 0, 0, 0})); s != Payload {
		t.Fatalf("truncated map: %d", s)
	}
}

func TestLifecycleStartAndStop(t *testing.T) {
	rt := newRT(t, 64<<20)
	p := MustProtocol(map[string]string{"Get": "unit"}, map[string]string{"Value": "i64", "Bye": "i64"}, 1,
		map[string]Field{"n": {"i64", 0}})
	if err := p.OnStart("i64"); err != nil {
		t.Fatal(err)
	}
	if err := p.OnStop(); err != nil {
		t.Fatal(err)
	}
	a, err := rt.SpawnWithInit("life", p, func(t *Turn) error {
		switch {
		case t.IsStart():
			return t.SetI64("n", DecodeI64(t.Payload))
		case t.IsStop():
			n, _ := t.GetI64("n")
			return t.Send(Host, "Bye", EncodeI64(n))
		default:
			n, _ := t.GetI64("n")
			return t.Reply("Value", EncodeI64(n))
		}
	}, 4096, EncodeI64(7))
	if err != nil {
		t.Fatal(err)
	}
	if r, err := rt.Call(a, "Get", nil); err != nil || r.Type != "Value" || DecodeI64(r.Payload) != 7 {
		t.Fatalf("get: %v %v", r, err)
	}
	rt.Stop(a)
	rt.Run()
	if m, _ := rt.Recv(); m == nil || m.Sender != a || m.Type != "Bye" || DecodeI64(m.Payload) != 7 {
		t.Fatalf("bye: %v", m)
	}
	if st, _ := rt.State(a); st != Stopped {
		t.Fatalf("state %d", st)
	}
}
