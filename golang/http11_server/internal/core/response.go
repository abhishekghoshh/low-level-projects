package core

import (
	"fmt"
	"strings"
)

// This file is response construction + framing: the Go translation of
// C http_response_* / http_send_* (src/core/http.c).

// NewResponse initializes a response to `200 OK` with no headers/body
// (C http_response_init).
func NewResponse() *Response {
	return &Response{StatusCode: 200, StatusText: "OK"}
}

// SetStatus sets the status code and reason phrase (C
// http_response_set_status). An empty text sets an empty phrase.
func (r *Response) SetStatus(code int, text string) {
	r.StatusCode = code
	r.StatusText = text
}

// SetHeader sets a header, replacing any existing one (case-insensitive
// — C http_response_set_header). Beyond MaxHeaders the add is a no-op,
// as in C; replacement is always allowed.
func (r *Response) SetHeader(name, value string) {
	for i := range r.Headers {
		if strings.EqualFold(r.Headers[i].Key, name) {
			r.Headers[i].Value = value
			return
		}
	}
	if len(r.Headers) < MaxHeaders {
		r.Headers = append(r.Headers, KV{Key: name, Value: value})
	}
}

// SetBody copies a body and sets Content-Type (C
// http_response_set_body). A nil/empty contentType leaves any existing
// Content-Type header untouched (C only sets when non-NULL). The body
// is copied so later caller mutation cannot corrupt the response —
// C copied into owned storage for the same reason.
func (r *Response) SetBody(contentType string, body []byte) {
	cp := make([]byte, len(body))
	copy(cp, body)
	r.Body = cp
	if contentType != "" {
		r.SetHeader("Content-Type", contentType)
	}
}

// SetBodyString is SetBody for string bodies (handlers/interceptors).
func (r *Response) SetBodyString(contentType, body string) {
	r.SetBody(contentType, []byte(body))
}

// SetJSON sets a JSON response: status phrase by code + copied body
// (C http_response_set_json). Phrase map is exactly C's: 201 Created,
// 204 No Content, 400 Bad Request, 404 Not Found, 500 Internal Server
// Error, everything else (incl. 200, 406 set via SetStatus elsewhere)
// "OK". An empty body becomes "{}" (C's NULL/empty fallback).
func (r *Response) SetJSON(statusCode int, jsonText string) {
	text := "OK"
	switch statusCode {
	case 201:
		text = "Created"
	case 204:
		text = "No Content"
	case 400:
		text = "Bad Request"
	case 404:
		text = "Not Found"
	case 500:
		text = "Internal Server Error"
	}
	r.SetStatus(statusCode, text)
	if jsonText == "" {
		jsonText = "{}"
	}
	r.SetBodyString("application/json; charset=utf-8", jsonText)
}

// SendHeaders sends only the status line and headers (C
// http_send_headers). Framing: chunked responses get
// "Transfer-Encoding: chunked", others "Content-Length: <body_len>"
// (XOR — C emits exactly one). Then "Connection: keep-alive|close".
// User headers named Content-Length/Transfer-Encoding/Connection are
// skipped (C): the framing headers above are authoritative, so a
// handler cannot desynchronize the stream by setting them itself.
func SendHeaders(fd int, res *Response, keepAlive bool) error {
	var b strings.Builder
	fmt.Fprintf(&b, "HTTP/1.1 %d %s\r\n", res.StatusCode, res.StatusText)
	if res.Chunked {
		b.WriteString("Transfer-Encoding: chunked\r\n")
	} else {
		fmt.Fprintf(&b, "Content-Length: %d\r\n", len(res.Body))
	}
	conn := "close"
	if keepAlive {
		conn = "keep-alive"
	}
	fmt.Fprintf(&b, "Connection: %s\r\n", conn)
	for _, h := range res.Headers {
		if strings.EqualFold(h.Key, "Content-Length") ||
			strings.EqualFold(h.Key, "Transfer-Encoding") ||
			strings.EqualFold(h.Key, "Connection") {
			continue
		}
		fmt.Fprintf(&b, "%s: %s\r\n", h.Key, h.Value)
	}
	b.WriteString("\r\n")
	return SendAll(fd, []byte(b.String()))
}

// SendChunkFrame writes one raw chunked frame `<hex>\r\n<data>\r\n`
// (C send_chunk_frame, the static helper behind http_send_chunk and
// http_send_response's chunked path).
func SendChunkFrame(fd int, data []byte) error {
	hdr := fmt.Sprintf("%x\r\n", len(data))
	if err := SendAll(fd, []byte(hdr)); err != nil {
		return err
	}
	if len(data) > 0 {
		if err := SendAll(fd, data); err != nil {
			return err
		}
	}
	return SendAll(fd, []byte("\r\n"))
}

// SendChunk sends one chunked-transfer frame (C http_send_chunk):
// len 0 is a no-op success — never a premature terminator.
func SendChunk(fd int, data []byte) error {
	if len(data) == 0 {
		return nil
	}
	return SendChunkFrame(fd, data)
}

// FinishChunked terminates a chunked response with `0\r\n\r\n`
// (C http_finish_chunked).
func FinishChunked(fd int) error {
	return SendAll(fd, []byte("0\r\n\r\n"))
}

// SendResponse sends a complete response: headers + framed body
// (C http_send_response).
//
// Chunked: headers (Transfer-Encoding), then the buffered body split
// into ≤1024-byte frames (C's step, deliberately small so framing is
// visible/testable), then the terminating chunk. Non-chunked:
// Content-Length header, then the raw body bytes.
func SendResponse(fd int, res *Response, keepAlive bool) error {
	if err := SendHeaders(fd, res, keepAlive); err != nil {
		return err
	}
	if res.Chunked {
		const step = 1024 // C splits buffered chunked bodies at 1024 bytes
		for off := 0; off < len(res.Body); off += step {
			end := off + step
			if end > len(res.Body) {
				end = len(res.Body)
			}
			if err := SendChunkFrame(fd, res.Body[off:end]); err != nil {
				return err
			}
		}
		return FinishChunked(fd)
	}
	if len(res.Body) > 0 {
		return SendAll(fd, res.Body)
	}
	return nil
}

// GuessMimeType guesses a MIME type from a path's extension,
// case-insensitive (C http_guess_mime_type): the same table —
// html/css/js/json/png/jpg/jpeg/gif/svg/ico, else octet-stream.
func GuessMimeType(path string) string {
	dot := -1
	for i := len(path) - 1; i >= 0; i-- {
		if path[i] == '.' {
			dot = i
			break
		}
	}
	if dot < 0 {
		return "application/octet-stream"
	}
	ext := path[dot:]
	switch {
	case strings.EqualFold(ext, ".html"):
		return "text/html; charset=utf-8"
	case strings.EqualFold(ext, ".css"):
		return "text/css; charset=utf-8"
	case strings.EqualFold(ext, ".js"):
		return "application/javascript; charset=utf-8"
	case strings.EqualFold(ext, ".json"):
		return "application/json; charset=utf-8"
	case strings.EqualFold(ext, ".png"):
		return "image/png"
	case strings.EqualFold(ext, ".jpg"), strings.EqualFold(ext, ".jpeg"):
		return "image/jpeg"
	case strings.EqualFold(ext, ".gif"):
		return "image/gif"
	case strings.EqualFold(ext, ".svg"):
		return "image/svg+xml"
	case strings.EqualFold(ext, ".ico"):
		return "image/x-icon"
	}
	return "application/octet-stream"
}
