package core

import (
	"errors"
	"strings"
)

// This file is the request parser: the Go translation of C
// http_parse_request + read_chunked_body (src/core/http.c).
//
// Parse result codes mirror C exactly, extended with Go errors:
//   - nil error + req: success (body fully read or absent)
//   - ErrOversized:    body exceeds MaxBodySize (C's -2) — the server
//     answers 400 {"error":"Payload too large"} and closes
//   - any other error: parse/I/O failure (C's -1) — close silently

// ErrOversized signals a body over MaxBodySize (C return -2). The
// connection loop maps it to 400 Payload too large + close.
var ErrOversized = errors.New("payload too large")

// ErrParse signals a malformed request (C return -1): bad request
// line, EOF mid-request, bad chunk framing, short body read, ...
var ErrParse = errors.New("parse error")

// truncateBytes truncates s to at most n bytes the way C's
// snprintf(buf, sizeof buf, "%s", s) truncated into fixed buffers.
// (C's limits include the NUL: MaxMethodLen=16 stores ≤15 bytes, etc.)
func truncateBytes(s string, n int) string {
	if len(s) <= n {
		return s
	}
	return s[:n]
}

// trimWS trims leading/trailing ASCII whitespace (C trim_ws / isspace).
// It operates on the raw line bytes via strings.TrimSpace, whose notion
// of space (Unicode) is a superset — for the ASCII header bytes on the
// wire the results agree.
func trimWS(s string) string {
	return strings.TrimSpace(s)
}

// urlDecode decodes %XX escapes and '+'->space in place semantics
// (C url_decode_inplace): a '%' followed by two hex digits becomes
// that byte; any other '%' (non-hex or truncated) is copied literally.
// Decoding never fails and never grows the string.
func urlDecode(s string) string {
	// Fast path: nothing to decode.
	has := false
	for i := 0; i < len(s); i++ {
		if s[i] == '+' || s[i] == '%' {
			has = true
			break
		}
	}
	if !has {
		return s
	}
	b := []byte(s)
	out := make([]byte, 0, len(b))
	for i := 0; i < len(b); i++ {
		c := b[i]
		if c == '+' {
			out = append(out, ' ')
			continue
		}
		if c == '%' && i+2 < len(b) && isHex(b[i+1]) && isHex(b[i+2]) {
			out = append(out, hexVal(b[i+1])<<4|hexVal(b[i+2]))
			i += 2
			continue
		}
		out = append(out, c)
	}
	return string(out)
}

// isHex reports whether c is an ASCII hex digit (C isxdigit).
func isHex(c byte) bool {
	return ('0' <= c && c <= '9') || ('a' <= c && c <= 'f') || ('A' <= c && c <= 'F')
}

// hexVal returns the value of a hex digit (caller verified isHex).
func hexVal(c byte) byte {
	switch {
	case '0' <= c && c <= '9':
		return c - '0'
	case 'a' <= c && c <= 'f':
		return c - 'a' + 10
	default:
		return c - 'A' + 10
	}
}

// parseQueryString parses a raw query string into req.Query
// (C parse_query_string): '&'-separated key=value pairs, URL-decoded,
// capped at MaxQueryParams. Pairs without '=' are skipped (C `continue`);
// strtok_r also skips empty pairs between '&&', which strings.Split
// surfaces as "" (no '=') and we likewise skip.
func parseQueryString(req *Request, qs string) {
	if qs == "" {
		return
	}
	for _, pair := range strings.Split(qs, "&") {
		eq := strings.IndexByte(pair, '=')
		if eq < 0 {
			continue
		}
		if len(req.Query) >= MaxQueryParams {
			return // C stops storing at the cap (loop condition)
		}
		req.Query = append(req.Query, KV{
			Key:   urlDecode(pair[:eq]),
			Value: urlDecode(pair[eq+1:]),
		})
	}
}

// hasChunkedToken reports whether a Transfer-Encoding value contains a
// `chunked` token (C strcasestr_token_chunked): comma-separated tokens,
// whitespace-trimmed, case-insensitive exact match on "chunked".
func hasChunkedToken(hdr string) bool {
	for _, tok := range strings.Split(hdr, ",") {
		if strings.EqualFold(trimWS(tok), "chunked") {
			return true
		}
	}
	return false
}

// ParseRequest parses one request (line, headers, body) from fd — the
// direct translation of C http_parse_request.
//
// Steps, in C order:
//  1. client_ip from getpeername (best-effort; "" when unknown).
//  2. Request line: three whitespace-delimited tokens (method, target,
//     version) via ReadLine+tokenize; any missing token -> ErrParse.
//     Fields are truncated to C buffer sizes (-1 for the NUL).
//  3. Target split at '?': query parsed (decoded), path URL-decoded.
//  4. Header lines until the blank line ("\r\n" or "\n"): colon split,
//     key/value whitespace-trimmed, stored up to MaxHeaders (extra
//     lines consumed but dropped, as C). Lines without ':' skipped.
//  5. Keep-alive: HTTP/1.0 keeps alive only with "Connection:
//     keep-alive"; otherwise (HTTP/1.1+) unless "Connection: close"
//     (case-insensitive exact value, as C).
//  6. Body: chunked wins when Transfer-Encoding contains a chunked
//     token (decodeChunkedBody); else exact Content-Length read;
//     either way capped at MaxBodySize -> ErrOversized.
//
// On error the returned Request is partially filled (like C leaving
// *req allocated-but-freed) — callers must not use it on error except
// to discard it. In Go there is nothing to free.
func ParseRequest(fd int) (*Request, error) {
	req := NewRequest()
	req.ClientIP = PeerIP(fd)

	lineBytes, err := ReadLine(fd)
	if err != nil {
		return req, wrapParse(err)
	}
	if len(lineBytes) == 0 {
		return req, ErrParse // clean EOF before any byte (C n<=0)
	}
	line := string(lineBytes)

	// Tokenize like C strtok(line, " \t\r\n"): runs of delimiters are
	// one separator; leading delimiters skipped. strings.Fields splits
	// on runs of whitespace incl. \t\r\n — equivalent for ASCII lines.
	fields := strings.Fields(line)
	if len(fields) < 3 {
		return req, ErrParse
	}
	method, target, version := fields[0], fields[1], fields[2]
	req.Method = truncateBytes(method, MaxMethodLen-1)
	req.RawTarget = truncateBytes(target, MaxPathLen-1)
	req.Version = truncateBytes(version, 15) // C version[16] incl. NUL

	// Split path/query at the first '?'. C %s-%s truncation: the path
	// buffer holds ≤1023 decoded bytes. The query is parsed from the
	// raw (pre-truncation) target suffix, as C parses qmark+1 in the
	// unbounded line buffer before snprintf-ing the path.
	pathPart := target
	if q := strings.IndexByte(target, '?'); q >= 0 {
		pathPart = target[:q]
		parseQueryString(req, target[q+1:])
	}
	req.Path = truncateBytes(urlDecode(pathPart), MaxPathLen-1)

	// Headers until blank line.
	for {
		lb, rerr := ReadLine(fd)
		if rerr != nil {
			return req, wrapParse(rerr)
		}
		if len(lb) == 0 {
			// EOF mid-headers: C breaks out of the loop (read_line
			// returns 0) and proceeds with what it has — actually C's
			// while condition `>0` exits silently. Match that: proceed
			// with headers collected so far. (A truly truncated body
			// will still fail the exact-read below.)
			break
		}
		ls := string(lb)
		if ls == "\r\n" || ls == "\n" {
			break
		}
		colon := strings.IndexByte(ls, ':')
		if colon < 0 {
			continue
		}
		k := trimWS(ls[:colon])
		v := trimWS(ls[colon+1:])
		if len(req.Headers) < MaxHeaders {
			req.Headers = append(req.Headers, KV{Key: k, Value: v})
		}
	}

	// Keep-alive resolution (exact C logic).
	conn, hasConn := req.HeaderValue("Connection")
	if req.Version == "HTTP/1.0" {
		req.KeepAlive = hasConn && strings.EqualFold(conn, "keep-alive")
	} else {
		req.KeepAlive = !(hasConn && strings.EqualFold(conn, "close"))
	}

	// Body framing: chunked wins over Content-Length (C order).
	te, hasTE := req.HeaderValue("Transfer-Encoding")
	cl, hasCL := req.HeaderValue("Content-Length")
	if hasTE && hasChunkedToken(te) {
		body, derr := decodeChunkedBody(fd)
		if derr != nil {
			return req, derr
		}
		req.Body = body
		req.HasBodyRead = true
	} else if hasCL {
		// C: strtoull(cl, NULL, 10) — junk suffix ignored, leading
		// whitespace skipped, "" -> 0. strconv.ParseUint is stricter;
		// trim then parse leniently to match strtoull's prefix behavior.
		contentLen := parseContentLength(cl)
		if contentLen > MaxBodySize {
			return req, ErrOversized
		}
		if contentLen > 0 {
			buf := make([]byte, contentLen)
			got, rerr := RecvExact(fd, buf)
			if rerr != nil {
				return req, wrapParse(rerr)
			}
			if got != int(contentLen) {
				return req, ErrParse
			}
			req.Body = buf
			req.HasBodyRead = true
		}
	}
	return req, nil
}

// parseContentLength mirrors strtoull(s, NULL, 10) for sane inputs:
// skip leading whitespace, take the longest decimal digit prefix,
// 0 when there are no digits. (Hex inputs are NOT special-cased:
// strtoull base 10 stops at 'x', and so do we.)
func parseContentLength(s string) uint64 {
	s = strings.TrimLeft(s, " \t\r\n")
	n := uint64(0)
	seen := false
	for i := 0; i < len(s) && s[i] >= '0' && s[i] <= '9'; i++ {
		seen = true
		n = n*10 + uint64(s[i]-'0')
		if n > (1 << 62) {
			// Saturate far above MaxBodySize so the oversized check
			// fires instead of wrapping around (strtoull saturates
			// at ULLONG_MAX per C; any huge value behaves identically
			// here because the cap check is the only consumer).
			return 1 << 62
		}
	}
	if !seen {
		return 0
	}
	return n
}

// decodeChunkedBody decodes a chunked request body (C read_chunked_body).
//
// Per chunk: hex size line (ReadLine; ";ext" extensions stripped;
// strtoull-base-16 prefix parse; no digits -> ErrParse), exactly
// size payload bytes (RecvExact), then a trailing CRLF line. A 0-size
// chunk ends the body: trailer lines are consumed to the blank line.
// Accumulation is capped at MaxBodySize -> ErrOversized.
func decodeChunkedBody(fd int) ([]byte, error) {
	var buf []byte
	for {
		sizeBytes, err := ReadLine(fd)
		if err != nil {
			return nil, wrapParse(err)
		}
		if len(sizeBytes) == 0 {
			return nil, ErrParse
		}
		sizeLine := string(sizeBytes)
		if semi := strings.IndexByte(sizeLine, ';'); semi >= 0 {
			sizeLine = sizeLine[:semi]
		}
		chunkSize, ok := parseHexSize(sizeLine)
		if !ok {
			return nil, ErrParse
		}
		if chunkSize == 0 {
			// Consume trailers until empty line (C loop).
			for {
				tb, terr := ReadLine(fd)
				if terr != nil {
					return nil, wrapParse(terr)
				}
				if len(tb) == 0 {
					return nil, ErrParse
				}
				ts := string(tb)
				if ts == "\r\n" || ts == "\n" {
					break
				}
			}
			break
		}
		if uint64(len(buf))+chunkSize > MaxBodySize {
			return nil, ErrOversized
		}
		start := len(buf)
		buf = append(buf, make([]byte, chunkSize)...)
		got, rerr := RecvExact(fd, buf[start:])
		if rerr != nil {
			return nil, wrapParse(rerr)
		}
		if got != int(chunkSize) {
			return nil, ErrParse
		}
		// Consume chunk trailing CRLF (C read_line into crlf[4]).
		cb, cerr := ReadLine(fd)
		if cerr != nil {
			return nil, wrapParse(cerr)
		}
		if len(cb) == 0 {
			return nil, ErrParse
		}
	}
	if buf == nil {
		buf = []byte{}
	}
	return buf, nil
}

// parseHexSize parses a chunk-size line like strtoull(...,16): skip
// leading whitespace, then hex digits; ok=false when there are no hex
// digits at all (C checks `end == size_line`). Trailing junk (incl.
// the CRLF) is ignored, as strtoull leaves it in *end.
// Values saturate above MaxBodySize so the cap check fires cleanly.
func parseHexSize(s string) (uint64, bool) {
	i := 0
	for i < len(s) && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n') {
		i++
	}
	n := uint64(0)
	seen := false
	for ; i < len(s); i++ {
		c := s[i]
		if !isHex(c) {
			break
		}
		seen = true
		n = n*16 + uint64(hexVal(c))
		if n > (1 << 62) {
			n = 1 << 62 // saturate; cap check rejects
		}
	}
	return n, seen
}

// wrapParse converts a raw recv error into a parse error, preserving
// errors.Is(err, ErrParse) for the server loop's silent-close path
// while keeping the underlying errno reachable via %w. Timeouts
// (EAGAIN) and EOF surface the same way, matching C's -1 handling.
func wrapParse(err error) error {
	if errors.Is(err, ErrParse) {
		return err
	}
	return &parseError{err: err}
}

// parseError is a wrapped recv/IO failure during parsing (C -1).
type parseError struct{ err error }

func (e *parseError) Error() string { return ErrParse.Error() + ": " + e.err.Error() }

// Is reports this error as ErrParse (errors.Is support).
func (e *parseError) Is(target error) bool { return target == ErrParse }

// Unwrap exposes the underlying errno for diagnostics.
func (e *parseError) Unwrap() error { return e.err }
