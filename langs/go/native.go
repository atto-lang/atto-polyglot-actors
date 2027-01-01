//go:build !windows

package atto

/*
#include <stdlib.h>
#include "atto/native_image.h"
*/
import "C"

import (
	"errors"
	"os"
	"runtime"
	"sync"
	"unsafe"
)

// NativeImage is one actor compiled by atto-source.llvm or atto-source.cranelift and
// linked with native_image_stub.c. Any number of actors and runtimes can use it, also
// after Close.
//
// Native code is trusted: a crash in it takes this process down.
type NativeImage struct {
	mu  sync.Mutex
	raw *C.atto_native_image
}

// ImageOptions are the optional checks and names for LoadImage.
type ImageOptions struct {
	SHA256   []byte // 32 bytes; any other file is refused before its code runs
	Manifest string // a file the compiler wrote next to the image; gives the real field names, and an .attoabi also says whether it replies
}

// LoadImage loads the image of actorType from path.
func LoadImage(path, actorType string, o ImageOptions) (*NativeImage, error) {
	if o.SHA256 != nil && len(o.SHA256) != 32 {
		return nil, errors.New("atto: SHA256 must be 32 bytes")
	}
	f, err := os.Open(path) // a missing file is Go's error to report
	if err != nil {
		return nil, err
	}
	f.Close()
	var manifest []byte
	if o.Manifest != "" {
		if manifest, err = os.ReadFile(o.Manifest); err != nil {
			return nil, err
		}
	}
	p, t := cstr(path), cstr(actorType)
	defer C.free(unsafe.Pointer(p))
	defer C.free(unsafe.Pointer(t))
	digest, _ := cbytes(o.SHA256)
	defer C.free(unsafe.Pointer(digest))
	image := &NativeImage{}
	if err := check(C.atto_native_image_load(p, digest, t, &image.raw), "load "+path); err != nil {
		return nil, err
	}
	runtime.SetFinalizer(image, (*NativeImage).Close)
	if o.Manifest != "" {
		text, n := cbytes(manifest)
		defer C.free(unsafe.Pointer(text))
		st := C.atto_native_image_describe(image.raw, (*C.char)(unsafe.Pointer(text)), n)
		if err := check(st, "manifest "+o.Manifest+" does not describe "+path); err != nil {
			image.Close()
			return nil, err
		}
	}
	return image, nil
}

// Close releases the image. Actors that run it keep it alive.
func (i *NativeImage) Close() {
	i.mu.Lock()
	defer i.mu.Unlock()
	if i.raw != nil {
		C.atto_native_image_release(i.raw)
		i.raw = nil
	}
}

// NativeOptions say how a compiled actor appears to others: it takes i64 messages of type
// Message and answers with i64s of type Reply.
type NativeOptions struct {
	Message string // "" means "Message"
	Reply   string // "" means "Reply" if the image's .attoabi says that it replies, else that it never sends: a call then fails with NoReply
	MaxHeap uint64 // 0 means 64 KiB
	Mailbox uint32 // 0 means the core's default
}

type nativeHost struct {
	raw    *C.atto_native_host
	actors map[ActorID]bool
}

func (h *nativeHost) close() {
	C.atto_native_host_destroy(h.raw) // NULL is fine
	h.raw = nil
}

// SpawnNative runs a compiled actor in this runtime.
func (rt *Runtime) SpawnNative(name string, image *NativeImage, o NativeOptions) (ActorID, error) {
	if o.Message == "" {
		o.Message = "Message"
	}
	if o.MaxHeap == 0 {
		o.MaxHeap = 64 << 10
	}
	n, m := cstr(name), cstr(o.Message)
	defer C.free(unsafe.Pointer(n))
	defer C.free(unsafe.Pointer(m))
	options := C.atto_native_options{mailbox_capacity: C.uint32_t(o.Mailbox), max_heap_bytes: C.uint64_t(o.MaxHeap), message_type: m}
	options.size = C.uint32_t(unsafe.Sizeof(options))
	if o.Reply != "" {
		options.reply_type = cstr(o.Reply)
		defer C.free(unsafe.Pointer(options.reply_type))
	}
	image.mu.Lock()
	defer image.mu.Unlock()
	rt.mu.Lock()
	defer rt.mu.Unlock()
	if rt.native.raw == nil {
		if err := check(C.atto_native_host_create(rt.s, &rt.native.raw), "native_host_create"); err != nil {
			return 0, err
		}
		rt.native.actors = map[ActorID]bool{}
	}
	var id C.atto_actor_id
	if err := check(C.atto_native_spawn(rt.native.raw, image.raw, n, &options, &id), "spawn "+name); err != nil {
		return 0, err
	}
	rt.native.actors[ActorID(id)] = true
	return ActorID(id), nil
}

// Publish gives a live compiled actor new code between two of its turns. State, mailbox
// and id stay. It fails with State if no rule can convert the actor's state, or while an
// earlier migration still waits. A failed migration keeps the old state and code.
func (rt *Runtime) Publish(id ActorID, image *NativeImage) error {
	if !rt.isNative(id) {
		return &Error{NoSuchActor, "publish: not a native actor"}
	}
	image.mu.Lock()
	defer image.mu.Unlock()
	return check(C.atto_native_publish(rt.native.raw, C.atto_actor_id(id), image.raw), "publish")
}

func (rt *Runtime) isNative(id ActorID) bool {
	rt.mu.Lock()
	defer rt.mu.Unlock()
	return rt.native.actors[id]
}

// runNative runs the turn if it belongs to a compiled actor; false means it is a Go actor's.
func (rt *Runtime) runNative(turn uint64) (bool, error) {
	rt.mu.Lock()
	host := rt.native.raw
	rt.mu.Unlock()
	if host == nil {
		return false, nil
	}
	st := C.atto_native_run_turn(host, C.atto_turn_id(turn))
	if st == NoSuchActor {
		return false, nil
	}
	return true, check(st, "native_run_turn")
}
