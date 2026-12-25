package main

import (
	"bufio"

	"huffzip/internal/engine"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// TestReadLineTrimmed checks LF/CRLF stripping, EOF handling, and that a
// final unterminated line still counts as a line.
func TestReadLineTrimmed(t *testing.T) {
	cases := []struct {
		name  string
		input string
		want  string
		ok    bool
	}{
		{"lf terminated", "compress\n", "compress", true},
		{"crlf terminated", "compress\r\n", "compress", true},
		{"unterminated final line", "compress", "compress", true},
		{"empty line", "\n", "", true},
		{"immediate EOF", "", "", false},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			r := bufio.NewReader(strings.NewReader(tc.input))
			got, ok := readLineTrimmed(r)
			if ok != tc.ok {
				t.Fatalf("ok = %v, want %v (input %q)", ok, tc.ok, tc.input)
			}
			if ok && got != tc.want {
				t.Errorf("line = %q, want %q", got, tc.want)
			}
		})
	}
}

// TestReadLineTrimmedLongLine checks that an over-long line is truncated to
// the cap and its remainder discarded, so the next read starts clean.
func TestReadLineTrimmedLongLine(t *testing.T) {
	long := strings.Repeat("x", defaultMaxLineLen+5000) + "\nnext\n"
	r := bufio.NewReader(strings.NewReader(long))
	line, ok := readLineTrimmed(r)
	if !ok {
		t.Fatal("first readLineTrimmed returned ok=false")
	}
	if len(line) != defaultMaxLineLen {
		t.Errorf("truncated line length = %d, want %d", len(line), defaultMaxLineLen)
	}
	next, ok := readLineTrimmed(r)
	if !ok || next != "next" {
		t.Errorf("second line = %q ok=%v, want \"next\"/true (remainder not discarded?)", next, ok)
	}
}

// TestMenuExitOnEOF checks the menu exits cleanly on EOF (code 0).
func TestMenuExitOnEOF(t *testing.T) {
	var out, errBuf strings.Builder
	code := runInteractiveMenu(strings.NewReader(""), &out, &errBuf, engine.DefaultEngine())
	if code != 0 {
		t.Errorf("menu(EOF) exit code = %d, want 0", code)
	}
	if !strings.Contains(out.String(), "EOF received. Exiting.") {
		t.Errorf("menu(EOF) output missing EOF notice:\n%s", out.String())
	}
}

// TestMenuExitOption checks that option 5 exits with code 0.
func TestMenuExitOption(t *testing.T) {
	var out, errBuf strings.Builder
	code := runInteractiveMenu(strings.NewReader("5\n"), &out, &errBuf, engine.DefaultEngine())
	if code != 0 {
		t.Errorf("menu(4) exit code = %d, want 0", code)
	}
}

// TestMenuInvalidOptionThenExit checks an invalid option is reported and
// the loop continues until Exit (mirrors the C loop: failures never exit).
func TestMenuInvalidOptionThenExit(t *testing.T) {
	var out, errBuf strings.Builder
	code := runInteractiveMenu(strings.NewReader("9\n5\n"), &out, &errBuf, engine.DefaultEngine())
	if code != 0 {
		t.Errorf("menu(invalid,4) exit code = %d, want 0", code)
	}
	if !strings.Contains(errBuf.String(), "Invalid option '9'") {
		t.Errorf("menu stderr missing invalid-option notice: %q", errBuf.String())
	}
}

// TestMenuCompressRoundTrip drives the full menu compress -> decompress ->
// verify flow with real files.
func TestMenuCompressRoundTrip(t *testing.T) {
	dir := t.TempDir()
	src := filepath.Join(dir, "in.txt")
	arc := filepath.Join(dir, "in.huf")
	out := filepath.Join(dir, "in.out")
	if err := os.WriteFile(src, []byte("hello huffman hello hello!!\n"), 0o644); err != nil {
		t.Fatalf("write fixture: %v", err)
	}

	script := "1\n" + src + "\n" + arc + "\n" +
		"2\n" + arc + "\n" + out + "\n" +
		"3\n" + arc + "\n" + out + "\n" +
		"5\n"
	var outBuf, errBuf strings.Builder
	if code := runInteractiveMenu(strings.NewReader(script), &outBuf, &errBuf, engine.DefaultEngine()); code != 0 {
		t.Fatalf("menu exit code = %d, want 0; stderr: %s", code, errBuf.String())
	}
	got, err := os.ReadFile(out)
	if err != nil {
		t.Fatalf("read restored: %v", err)
	}
	if string(got) != "hello huffman hello hello!!\n" {
		t.Errorf("restored content = %q, want original", got)
	}
	if !strings.Contains(outBuf.String(), "VERIFICATION SUCCEEDED") {
		t.Errorf("menu output missing verification success:\n%s", outBuf.String())
	}
}

// TestMenuSwitchEngine checks live engine switching (option 4): switching
// to v1 changes the compress format, and an unknown name is rejected
// without changing state.
func TestMenuSwitchEngine(t *testing.T) {
	dir := t.TempDir()
	src := filepath.Join(dir, "in.txt")
	arc := filepath.Join(dir, "in.huf")
	out := filepath.Join(dir, "in.out")
	if err := os.WriteFile(src, []byte("hello huffman hello hello!!\n"), 0o644); err != nil {
		t.Fatalf("write fixture: %v", err)
	}

	// Switch to v1, compress (HUF1), then decompress (auto-detect), exit.
	script := "4\nv1\n" +
		"1\n" + src + "\n" + arc + "\n" +
		"2\n" + arc + "\n" + out + "\n" +
		"5\n"
	var outBuf, errBuf strings.Builder
	if code := runInteractiveMenu(strings.NewReader(script), &outBuf, &errBuf, engine.DefaultEngine()); code != 0 {
		t.Fatalf("menu exit code = %d, want 0; stderr: %s", code, errBuf.String())
	}
	if !strings.Contains(outBuf.String(), "Switched active engine to 'v1'") {
		t.Errorf("menu output missing switch confirmation:\n%s", outBuf.String())
	}
	raw, err := os.ReadFile(arc)
	if err != nil {
		t.Fatalf("read archive: %v", err)
	}
	if len(raw) < 4 || string(raw[0:4]) != "HUF1" {
		t.Errorf("menu compress after switch wrote %q magic, want HUF1", raw[:4])
	}
	got, err := os.ReadFile(out)
	if err != nil {
		t.Fatalf("read restored: %v", err)
	}
	if string(got) != "hello huffman hello hello!!\n" {
		t.Errorf("restored content = %q, want original", got)
	}

	// Unknown engine name: rejected, loop continues to exit.
	var out2, err2 strings.Builder
	if code := runInteractiveMenu(strings.NewReader("4\nnope\n5\n"), &out2, &err2, engine.DefaultEngine()); code != 0 {
		t.Fatalf("menu(unknown engine) exit code = %d, want 0", code)
	}
	if !strings.Contains(err2.String(), "Unknown engine 'nope'") {
		t.Errorf("menu stderr missing unknown-engine notice: %q", err2.String())
	}
}
