// Command huffzip is the lossless Huffman compressor/decompressor with
// SHA-256 verification.
//
// main is wiring only: it parses argv (order-independent -e/--engine
// flags), runs the interactive menu, and dispatches to internal/ops.
// All compression logic lives in the internal packages, mirroring the
// C version's main.c.
package main

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"strings"

	"huffzip/internal/engine"
	"huffzip/internal/header"
	"huffzip/internal/ops"
)

// defaultMaxLineLen caps interactive menu input lines. Longer lines are
// truncated, mirroring the C version's fixed MAX_PATH_LEN buffer handling.
const defaultMaxLineLen = 4096

// main parses order-independent engine flags (-e/--engine/--engine=NAME,
// --list-engines, -h/--help) before or after the subcommand, then
// dispatches: list-engines/engines, interactive menu (no positional args
// or "menu"), or compress/decompress/verify (exactly two paths). Without
// an explicit -e, decompress auto-detects HUF1/HUF2; with one, a format
// mismatch fails cleanly (strict mode). Success (or help) exits 0; any
// failure — including bad usage — exits 1.
func main() {
	engine.RegisterBuiltinEngines()

	eng := engine.DefaultEngine()
	if eng == nil {
		fmt.Fprintln(os.Stderr, "Error: No compression engines registered (enable at least one).")
		os.Exit(1)
	}

	var pos []string
	listEngines := false
	engineExplicit := false
	parseFlags := true

	args := os.Args[1:]
	for i := 0; i < len(args); i++ {
		arg := args[i]

		if parseFlags && arg == "--" {
			parseFlags = false
			continue
		}
		if parseFlags && (arg == "-h" || arg == "--help") {
			printUsage(os.Args[0], eng)
			os.Exit(0)
		}
		if parseFlags && arg == "--list-engines" {
			listEngines = true
			continue
		}
		if parseFlags && (arg == "-e" || arg == "--engine") {
			if i+1 >= len(args) {
				fmt.Fprintf(os.Stderr, "Error: Missing engine name after '%s'.\n", arg)
				engine.PrintEngines(os.Stderr, eng)
				os.Exit(1)
			}
			name := args[i+1]
			i++
			found := engine.FindEngine(name)
			if found == nil {
				fmt.Fprintf(os.Stderr, "Error: Unknown engine '%s'.\n", name)
				engine.PrintEngines(os.Stderr, eng)
				os.Exit(1)
			}
			eng = found
			engineExplicit = true
			continue
		}
		if parseFlags && strings.HasPrefix(arg, "--engine=") {
			name := strings.TrimPrefix(arg, "--engine=")
			found := engine.FindEngine(name)
			if found == nil {
				fmt.Fprintf(os.Stderr, "Error: Unknown engine '%s'.\n", name)
				engine.PrintEngines(os.Stderr, eng)
				os.Exit(1)
			}
			eng = found
			engineExplicit = true
			continue
		}

		if len(pos) >= 4 {
			fmt.Fprintln(os.Stderr, "Error: Too many arguments.")
			printUsage(os.Args[0], eng)
			os.Exit(1)
		}
		pos = append(pos, arg)
	}

	if listEngines || (len(pos) == 1 && pos[0] == "engines") {
		engine.PrintEngines(os.Stdout, eng)
		os.Exit(0)
	}

	if len(pos) == 0 || (len(pos) == 1 && pos[0] == "menu") {
		os.Exit(runInteractiveMenu(os.Stdin, os.Stdout, os.Stderr, eng))
	}

	if len(pos) == 3 && pos[0] == "compress" {
		if err := ops.CompressFileWithEngine(eng, pos[1], pos[2]); err != nil {
			fmt.Fprintf(os.Stderr, "Error: %v\n", err)
			os.Exit(1)
		}
		os.Exit(0)
	}

	if len(pos) == 3 && pos[0] == "decompress" {
		var err error
		if engineExplicit {
			err = ops.DecompressFileEx(eng, true, pos[1], pos[2])
		} else {
			err = ops.DecompressFileEx(nil, false, pos[1], pos[2])
		}
		if err != nil {
			fmt.Fprintf(os.Stderr, "Error: %v\n", err)
			os.Exit(1)
		}
		os.Exit(0)
	}

	if len(pos) == 3 && pos[0] == "verify" {
		if err := ops.VerifyDecompressedFile(pos[1], pos[2]); err != nil {
			fmt.Fprintf(os.Stderr, "Error: %v\n", err)
			os.Exit(1)
		}
		os.Exit(0)
	}

	printUsage(os.Args[0], eng)
	os.Exit(1)
}

// printUsage prints the CLI usage forms to stderr, showing the default
// engine and format, mirroring C's print_usage.
func printUsage(prog string, defEng *engine.Engine) {
	defName := "none"
	defFmt := "none"
	if defEng != nil {
		defName = defEng.Name
		defFmt = header.FormatName(defEng.FormatVersion)
	}
	fmt.Fprintf(os.Stderr,
		"Usage:\n"+
			"  %s [-e|--engine <ver>]                                (Launch interactive menu)\n"+
			"  %s [-e|--engine <ver>] compress   <input> <out.huf>   (Compress with SHA-256)\n"+
			"  %s [-e|--engine <ver>] decompress <in.huf> <output>   (Decompress; auto-detects HUF1/HUF2)\n"+
			"  %s verify <in.huf> <restored>                         (Verify HUF1 or HUF2 archive)\n"+
			"  %s engines | --list-engines                           (List registered engines)\n"+
			"\nDefault compress engine: %s [%s]\n",
		prog, prog, prog, prog, prog, defName, defFmt)
	engine.PrintEngines(os.Stderr, defEng)
}

// runInteractiveMenu runs the menu loop starting with eng active.
// Option 4 lists registered engines and switches the active one live
// (unknown/empty names are rejected without changing state). Compress
// writes the current engine's format; decompress auto-detects the
// archive format and auto-switches the decoder; verify handles both
// formats. Operation failures are reported by the callees and do not
// terminate the loop. Exits on option 5 or EOF.
func runInteractiveMenu(stdin io.Reader, stdout, stderr io.Writer, eng *engine.Engine) int {
	// Route ops summaries/guidance to this menu's writers so the
	// interactive flow stays self-contained (and testable with captured
	// buffers). The CLI subcommand path leaves them at their defaults.
	prevStdout := ops.Stdout
	prevStderr := ops.Stderr
	ops.Stdout = stdout
	ops.Stderr = stderr
	defer func() {
		ops.Stdout = prevStdout
		ops.Stderr = prevStderr
	}()

	if eng == nil {
		eng = engine.DefaultEngine()
	}
	active := eng

	r := bufio.NewReader(stdin)

	for {
		fmt.Fprintf(stdout, "\n=== Huffman Compressor & SHA-256 Verifier (Engine: %s [%s]) ===\n",
			active.Name, header.FormatName(active.FormatVersion))
		fmt.Fprintf(stdout, "  1. Compress a file (writes %s via %s)\n",
			header.FormatName(active.FormatVersion), active.Name)
		fmt.Fprint(stdout, "  2. Decompress a file (auto-detects HUF1/HUF2 + SHA-256 check)\n")
		fmt.Fprint(stdout, "  3. Verify a decompressed file against a HUF1/HUF2 archive\n")
		fmt.Fprintf(stdout, "  4. Switch engine version (current: %s [%s])\n",
			active.Name, header.FormatName(active.FormatVersion))
		fmt.Fprint(stdout, "  5. Exit\n")
		fmt.Fprint(stdout, "Select option [1-5]: ")

		choice, ok := readLineTrimmed(r)
		if !ok {
			fmt.Fprint(stdout, "\nEOF received. Exiting.\n")
			return 0
		}

		switch choice {
		case "1":
			fmt.Fprint(stdout, "Enter input file path       : ")
			in, ok := readLineTrimmed(r)
			if !ok || in == "" {
				fmt.Fprint(stderr, "Error: Empty input path.\n")
				continue
			}
			fmt.Fprint(stdout, "Enter compressed output path: ")
			out, ok := readLineTrimmed(r)
			if !ok || out == "" {
				fmt.Fprint(stderr, "Error: Empty output path.\n")
				continue
			}
			if err := ops.CompressFileWithEngine(active, in, out); err != nil {
				fmt.Fprintf(stderr, "Error: %v\n", err)
			}
		case "2":
			fmt.Fprint(stdout, "Enter compressed file path  : ")
			in, ok := readLineTrimmed(r)
			if !ok || in == "" {
				fmt.Fprint(stderr, "Error: Empty compressed path.\n")
				continue
			}
			fmt.Fprint(stdout, "Enter restored output path  : ")
			out, ok := readLineTrimmed(r)
			if !ok || out == "" {
				fmt.Fprint(stderr, "Error: Empty restored path.\n")
				continue
			}
			// Menu auto-switches the decoder to the archive format.
			if err := ops.DecompressFileEx(active, false, in, out); err != nil {
				fmt.Fprintf(stderr, "Error: %v\n", err)
			}
		case "3":
			fmt.Fprint(stdout, "Enter compressed archive path: ")
			in, ok := readLineTrimmed(r)
			if !ok || in == "" {
				fmt.Fprint(stderr, "Error: Empty archive path.\n")
				continue
			}
			fmt.Fprint(stdout, "Enter restored file path     : ")
			out, ok := readLineTrimmed(r)
			if !ok || out == "" {
				fmt.Fprint(stderr, "Error: Empty restored path.\n")
				continue
			}
			if err := ops.VerifyDecompressedFile(in, out); err != nil {
				fmt.Fprintf(stderr, "Error: %v\n", err)
			}
		case "4":
			engine.PrintEngines(stdout, active)
			fmt.Fprint(stdout, "Enter engine name: ")
			name, ok := readLineTrimmed(r)
			if !ok || name == "" {
				fmt.Fprint(stderr, "Error: Empty engine name.\n")
				continue
			}
			selected := engine.FindEngine(name)
			if selected == nil {
				fmt.Fprintf(stderr, "Error: Unknown engine '%s'.\n", name)
				continue
			}
			active = selected
			fmt.Fprintf(stdout, "Switched active engine to '%s' [%s] (%s).\n",
				active.Name, header.FormatName(active.FormatVersion), active.Description)
		case "5":
			return 0
		default:
			fmt.Fprintf(stderr, "Invalid option '%s'. Enter 1, 2, 3, 4, or 5.\n", choice)
		}
	}
}

// readLineTrimmed reads one line from r, stripping trailing LF/CRLF, and
// reports false on EOF/error before any input was read (mirroring the C
// read_line_trimmed). Lines longer than defaultMaxLineLen are truncated and
// the remainder of the line is discarded, so the next prompt starts clean
// and memory stays bounded regardless of input line length.
func readLineTrimmed(r *bufio.Reader) (string, bool) {
	var sb strings.Builder
	for {
		frag, err := r.ReadSlice('\n')
		// frag may be a prefix of the line when it overflows the buffer
		// (ErrBufferFull); append only up to the cap but keep consuming
		// until the newline so the rest of the line is discarded.
		if sb.Len() < defaultMaxLineLen {
			room := defaultMaxLineLen - sb.Len()
			if len(frag) > room {
				sb.Write(frag[:room])
			} else {
				sb.Write(frag)
			}
		}
		if errors.Is(err, bufio.ErrBufferFull) {
			continue
		}
		line := sb.String()
		if len(line) == 0 && err != nil {
			return "", false
		}
		line = strings.TrimSuffix(line, "\n")
		line = strings.TrimSuffix(line, "\r")
		return line, true
	}
}
