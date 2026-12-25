//go:build no_engine_v2

// Plug-out stub for engine v2: compiled when -tags no_engine_v2 is set
// (the Go equivalent of C's -DENABLE_ENGINE_V2=0), registering nothing.
package engine

// registerBuiltinV2 is a no-op in v2-out builds.
func registerBuiltinV2() {}
