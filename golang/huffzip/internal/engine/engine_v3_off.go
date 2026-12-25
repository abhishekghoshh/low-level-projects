//go:build no_engine_v3

// Plug-out stub for engine v3: compiled when -tags no_engine_v3 is set
// (the Go equivalent of C's -DENABLE_ENGINE_V3=0), registering nothing.
// The default engine then falls back to v2 (or v1), exactly as in C.
package engine

// registerBuiltinV3 is a no-op in v3-out builds.
func registerBuiltinV3() {}
