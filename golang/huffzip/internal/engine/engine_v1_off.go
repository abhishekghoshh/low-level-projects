//go:build no_engine_v1

// Plug-out stub for engine v1: compiled when -tags no_engine_v1 is set
// (the Go equivalent of C's -DENABLE_ENGINE_V1=0), registering nothing.
package engine

// registerBuiltinV1 is a no-op in v1-out builds.
func registerBuiltinV1() {}
