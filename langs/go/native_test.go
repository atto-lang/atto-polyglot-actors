//go:build !windows

package atto

// Compiled Atto actors next to Go actors, using the images `make images` builds.

import (
	"encoding/hex"
	"errors"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
)

const images = "../../build/images"

func TestMain(m *testing.M) {
	if out, err := exec.Command("make", "-s", "-C", "../..", "images").CombinedOutput(); err != nil {
		os.Stderr.Write(out)
		os.Exit(1)
	}
	os.Exit(m.Run())
}

func load(t *testing.T, name string, o ImageOptions) *NativeImage {
	t.Helper()
	image, err := LoadImage(filepath.Join(images, name+".image"), "Counter", o)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(image.Close)
	return image
}

func compiled(t *testing.T, rt *Runtime, reply string) ActorID {
	t.Helper()
	id, err := rt.SpawnNative("counter", load(t, "v1", ImageOptions{}), NativeOptions{Message: "Add", Reply: reply})
	if err != nil {
		t.Fatal(err)
	}
	return id
}

func add(t *testing.T, rt *Runtime, id ActorID, n, want int64) {
	t.Helper()
	r, err := rt.Call(id, "Add", EncodeI64(n))
	if err != nil || r.Type != "Total" || DecodeI64(r.Payload) != want {
		t.Fatalf("Add %d = %v, %v; want %d", n, r, err, want)
	}
}

func hasControl(rt *Runtime, kind int) bool {
	for _, c := range rt.Controls() {
		if c.Kind == kind {
			return true
		}
	}
	return false
}

func TestNativeCallsSwapAndMigration(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, b := compiled(t, rt, "Total"), compiled(t, rt, "Total")
	add(t, rt, a, 5, 5)
	add(t, rt, b, 100, 100)
	if err := rt.Publish(a, load(t, "doubles", ImageOptions{})); err != nil {
		t.Fatal(err)
	}
	add(t, rt, a, 5, 15)
	if err := rt.Publish(a, load(t, "renames", ImageOptions{})); status(err) != State {
		t.Fatalf("rename: %v", err)
	}
	next := load(t, "adds_field", ImageOptions{Manifest: images + "/adds_field.manifest"})
	if err := rt.Publish(a, next); err != nil {
		t.Fatal(err)
	}
	add(t, rt, a, 1, 16006)
	abi, err := rt.AbiJSON(a)
	if err != nil || !strings.Contains(abi, `"total"`) || !strings.Contains(abi, `"seen"`) {
		t.Fatalf("field names: %s, %v", abi, err)
	}
	if !hasControl(rt, ControlUpgraded) {
		t.Fatal("no upgraded notice")
	}
}

func TestAttoabiSaysWhetherItReplies(t *testing.T) {
	rt := newRT(t, 64<<20)
	abi := func(image, name string) *NativeImage {
		return load(t, image, ImageOptions{Manifest: images + "/" + name + ".attoabi"})
	}
	a, err := rt.SpawnNative("a", abi("adds_field", "adds_field"), NativeOptions{})
	if err != nil {
		t.Fatal(err)
	}
	r, err := rt.Call(a, "Message", EncodeI64(1))
	if err != nil || r.Type != "Reply" || DecodeI64(r.Payload) != 1006 {
		t.Fatalf("%v, %v", r, err)
	}
	silent := abi("v1", "silent")
	b, err := rt.SpawnNative("b", silent, NativeOptions{})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := rt.Call(b, "Message", EncodeI64(1)); status(err) != NoReply {
		t.Fatalf("silent actor: %v", err)
	}
	if _, err := rt.SpawnNative("c", silent, NativeOptions{Reply: "Total"}); status(err) != InvalidArg {
		t.Fatalf("a reply it cannot send: %v", err)
	}
}

func TestGoActorTalksToCompiledOne(t *testing.T) {
	rt := newRT(t, 64<<20)
	native := compiled(t, rt, "Total")
	var seen []int64
	p := MustProtocol(map[string]string{"Go": "i64", "Total": "i64"}, map[string]string{"Add": "i64"}, 1, nil)
	relay, err := rt.Spawn("relay", p, func(turn *Turn) error {
		if turn.Type == "Go" {
			return turn.Send(native, "Add", turn.Payload)
		}
		seen = append(seen, DecodeI64(turn.Payload))
		return nil
	}, 4096)
	if err != nil {
		t.Fatal(err)
	}
	rt.Send(relay, "Go", EncodeI64(20))
	rt.Send(relay, "Go", EncodeI64(22))
	if _, err := rt.Run(); err != nil || !reflect.DeepEqual(seen, []int64{20, 42}) {
		t.Fatalf("seen %v, %v", seen, err)
	}
	if err := rt.Publish(relay, load(t, "v1", ImageOptions{})); status(err) != NoSuchActor {
		t.Fatalf("publish to a Go actor: %v", err)
	}
	next := MustProtocol(nil, nil, 2, nil)
	if err := rt.Upgrade(native, next, func(*Turn) error { return nil }); status(err) != State {
		t.Fatalf("upgrade a compiled actor: %v", err)
	}
}

func TestNativeFailuresStayContained(t *testing.T) {
	rt := newRT(t, 64<<20)
	a, b, quiet := compiled(t, rt, "Total"), compiled(t, rt, "Total"), compiled(t, rt, "")
	if _, err := rt.Call(a, "Add", EncodeI64(-5)); status(err) != GuestFault {
		t.Fatalf("panic: %v", err)
	}
	if st, _ := rt.State(a); st != Failed {
		t.Fatalf("state %d", st)
	}
	if _, err := rt.Call(quiet, "Add", EncodeI64(1)); status(err) != NoReply {
		t.Fatalf("no reply type: %v", err)
	}
	add(t, rt, b, 13, 13) // the fixture refuses to convert 13
	if err := rt.Publish(b, load(t, "converts", ImageOptions{})); err != nil {
		t.Fatal(err)
	}
	add(t, rt, b, 1, 14)
	if !hasControl(rt, ControlRolledBack) {
		t.Fatal("no rolled-back notice")
	}
}

func TestRefusedImages(t *testing.T) {
	text, err := os.ReadFile(images + "/v1.sha256")
	if err != nil {
		t.Fatal(err)
	}
	digest, err := hex.DecodeString(strings.TrimSpace(string(text)))
	if err != nil {
		t.Fatal(err)
	}
	load(t, "v1", ImageOptions{SHA256: digest})
	try := func(name string, o ImageOptions) error {
		_, err := LoadImage(filepath.Join(images, name+".image"), "Counter", o)
		return err
	}
	if err := try("doubles", ImageOptions{SHA256: digest}); status(err) != InvalidArg {
		t.Fatalf("wrong digest: %v", err)
	}
	if err := try("unstubbed", ImageOptions{}); status(err) != AbiMismatch {
		t.Fatalf("no stub: %v", err)
	}
	if err := try("v1", ImageOptions{Manifest: images + "/adds_field.manifest"}); status(err) != AbiMismatch {
		t.Fatalf("wrong manifest: %v", err)
	}
	if err := try("missing", ImageOptions{}); !errors.Is(err, fs.ErrNotExist) {
		t.Fatalf("missing file: %v", err)
	}
	if err := try("v1", ImageOptions{SHA256: digest[:4]}); err == nil {
		t.Fatal("short digest accepted")
	}
}
