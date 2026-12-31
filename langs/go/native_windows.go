package atto

// Compiled Atto actors are not available on Windows.
type nativeHost struct{}

func (nativeHost) close() {}

func (rt *Runtime) isNative(ActorID) bool          { return false }
func (rt *Runtime) runNative(uint64) (bool, error) { return false, nil }
