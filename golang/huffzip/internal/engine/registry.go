// Registry: registration, lookup, default selection, and listing — the
// Go port of C's engine.c (huff_register_engine / huff_find_engine /
// huff_best_engine_for_format / huff_default_engine /
// huff_register_builtin_engines / huff_print_engines).
//
// Compile-time plug in/out mirrors C's -DENABLE_ENGINE_VN=0 switches with
// Go build tags, evaluated in the builtin_engine_*.go files:
//
//	build with -tags no_engine_v1   (or ENABLE_ENGINE_V1=0 in the Makefile)
//	build with -tags no_engine_v2
//	build with -tags no_engine_v3
//
// With a tag set the corresponding file compiles to a stub that registers
// nothing, so the engine is truly absent (FindEngine returns nil). The
// default falls back to the newest remaining registered engine (v3 > v2 >
// v1); with no tags the default is v3. At least one engine must remain.
package engine

import (
	"fmt"
	"io"
)

// registry holds the registered engines in registration order. It is
// populated by RegisterBuiltinEngines (called lazily by every lookup, as
// in C) and by RegisterEngine for custom engines (tests).
var registry []*Engine
var builtinsRegistered bool

// RegisterEngine registers e, rejecting nil/incomplete/bad-format/
// duplicate/full registries. It mirrors C's huff_register_engine. The
// engine must outlive all calls (builtin instances are package vars).
func RegisterEngine(e *Engine) bool {
	if e == nil || e.Name == "" || e.Analyze == nil || e.EncodeStream == nil || e.DecodeStream == nil {
		return false
	}
	if e.FormatVersion != 1 && e.FormatVersion != 2 {
		return false
	}
	if len(registry) >= MaxEngines {
		return false
	}
	for _, existing := range registry {
		if existing.Name == e.Name {
			return false // Duplicate name rejected.
		}
	}
	registry = append(registry, e)
	return true
}

// RegisterBuiltinEngines ensures the builtin engines (v1/v2/v3, subject to
// build tags) are registered. It is idempotent and called lazily by every
// find/default/list entry point, mirroring C.
func RegisterBuiltinEngines() {
	if builtinsRegistered {
		return
	}
	builtinsRegistered = true
	registerBuiltinV1()
	registerBuiltinV2()
	registerBuiltinV3()
}

// FindEngine returns the registered engine with the exact name, or nil.
func FindEngine(name string) *Engine {
	RegisterBuiltinEngines()
	if name == "" {
		return nil
	}
	for _, e := range registry {
		if e.Name == name {
			return e
		}
	}
	return nil
}

// BestEngineForFormat returns the newest (last-registered) engine
// supporting fmt (1=HUF1, 2=HUF2), or nil if none speaks it.
func BestEngineForFormat(fmt byte) *Engine {
	RegisterBuiltinEngines()
	for i := len(registry) - 1; i >= 0; i-- {
		if registry[i].FormatVersion == fmt {
			return registry[i]
		}
	}
	return nil
}

// DefaultEngine returns the preferred default engine: v3 if registered,
// else v2, else the newest registered engine (mirroring C's
// huff_default_engine: find v3, then v2, then last-registered).
func DefaultEngine() *Engine {
	RegisterBuiltinEngines()
	if e := FindEngine("v3"); e != nil {
		return e
	}
	if e := FindEngine("v2"); e != nil {
		return e
	}
	if len(registry) > 0 {
		return registry[len(registry)-1]
	}
	return nil
}

// EngineCount returns the number of currently registered engines.
func EngineCount() int {
	RegisterBuiltinEngines()
	return len(registry)
}

// EngineAt returns the engine at registry index i, or nil out of range.
func EngineAt(i int) *Engine {
	RegisterBuiltinEngines()
	if i < 0 || i >= len(registry) {
		return nil
	}
	return registry[i]
}

// PrintEngines prints all registered engines to w, marking active with
// "[active]", mirroring C's huff_print_engines (stdout for listing,
// stderr for usage/errors).
func PrintEngines(w io.Writer, active *Engine) {
	RegisterBuiltinEngines()
	fmt.Fprint(w, "Available engines:\n")
	for _, e := range registry {
		isActive := active != nil && e == active
		marker := "         "
		if isActive {
			marker = " [active]"
		}
		formatName := "UNKNOWN"
		switch e.FormatVersion {
		case 1:
			formatName = "HUF1"
		case 2:
			formatName = "HUF2"
		}
		fmt.Fprintf(w, "  %-5s [%-4s]%s %s\n", e.Name, formatName, marker, e.Description)
	}
}
