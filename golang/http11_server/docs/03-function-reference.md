# 3. Function Reference

[← Back to README](../README.md)

Every function below carries a doc comment in the source explaining **why** it exists (C parity notes included). Signatures are verbatim; internals summaries mirror those comments. `fd` is always a raw POSIX file descriptor (`int`) used through `golang.org/x/sys/unix` — there are no socket-object types in this codebase. For what each wrapper actually does at the kernel boundary (arguments, error/EINTR semantics, C twin) see [§10. Unix Syscalls & Design Decisions](10-syscalls-and-design-decisions.md).

Limits (C `include/http.h`/`rest.h`, identical values): `MaxHeaders=64`, `MaxQueryParams=32`, `MaxMethodLen=16`, `MaxPathLen=1024`, `MaxBodySize=4MiB`, `ShutdownDrainSeconds=5`, `MaxRoutes=128`, `MaxInterceptors=32`, `MaxPathParams=16`.

### `internal/core/parse.go`

- `var ErrOversized = errors.New("payload too large")` — ErrOversized signals a body over MaxBodySize (C return -2). The connection loop maps it to 400 Payload too large + close.
- `var ErrParse = errors.New("parse error")` — ErrParse signals a malformed request (C return -1): bad request line, EOF mid-request, bad chunk framing, short body read, ...
- `func truncateBytes(s string, n int) string` — truncateBytes truncates s to at most n bytes the way C's snprintf(buf, sizeof buf, "%s", s) truncated into fixed buffers. (C's limits include the NUL: MaxMethodLen=16 stores ≤15 bytes, etc.)
- `func trimWS(s string) string` — trimWS trims leading/trailing ASCII whitespace (C trim_ws / isspace). It operates on the raw line bytes via strings.TrimSpace, whose notion of space (Unicode) is a superset — for the ASCII header bytes on the wire the results agree.
- `func urlDecode(s string) string` — urlDecode decodes %XX escapes and '+'->space in place semantics (C url_decode_inplace): a '%' followed by two hex digits becomes that byte; any other '%' (non-hex or truncated) is copied literally. Decoding never fails and never grows the string.
- `func isHex(c byte) bool` — isHex reports whether c is an ASCII hex digit (C isxdigit).
- `func hexVal(c byte) byte` — hexVal returns the value of a hex digit (caller verified isHex).
- `func parseQueryString(req *Request, qs string)` — parseQueryString parses a raw query string into req.Query (C parse_query_string): '&'-separated key=value pairs, URL-decoded, capped at MaxQueryParams. Pairs without '=' are skipped (C `continue`); strtok_r also skips empty pairs between '&&', which strings.Split surfaces as "" (no '=') and we likewise skip.
- `func hasChunkedToken(hdr string) bool` — hasChunkedToken reports whether a Transfer-Encoding value contains a `chunked` token (C strcasestr_token_chunked): comma-separated tokens, whitespace-trimmed, case-insensitive exact match on "chunked".
- `func ParseRequest(fd int) (*Request, error)` — ParseRequest parses one request (line, headers, body) from fd — the direct translation of C http_parse_request.  Steps, in C order: 1. client_ip from getpeername (best-effort; "" when unknown). 2. Request line: three whitespace-delimited tokens (method, target, version) via ReadLine+tokenize; any missing token -> ErrParse.
- `func parseContentLength(s string) uint64` — parseContentLength mirrors strtoull(s, NULL, 10) for sane inputs: skip leading whitespace, take the longest decimal digit prefix, 0 when there are no digits. (Hex inputs are NOT special-cased: strtoull base 10 stops at 'x', and so do we.)
- `func decodeChunkedBody(fd int) ([]byte, error)` — decodeChunkedBody decodes a chunked request body (C read_chunked_body).  Per chunk: hex size line (ReadLine; ";ext" extensions stripped; strtoull-base-16 prefix parse; no digits -> ErrParse), exactly size payload bytes (RecvExact), then a trailing CRLF line. A 0-size chunk ends the body: trailer lines are consumed to the blank line.
- `func parseHexSize(s string) (uint64, bool)` — parseHexSize parses a chunk-size line like strtoull(...,16): skip leading whitespace, then hex digits; ok=false when there are no hex digits at all (C checks `end == size_line`). Trailing junk (incl. the CRLF) is ignored, as strtoull leaves it in *end. Values saturate above MaxBodySize so the cap check fires cleanly.
- `func wrapParse(err error) error` — wrapParse converts a raw recv error into a parse error, preserving errors.Is(err, ErrParse) for the server loop's silent-close path while keeping the underlying errno reachable via %w. Timeouts (EAGAIN) and EOF surface the same way, matching C's -1 handling.
- `type parseError struct{ err error }` — parseError is a wrapped recv/IO failure during parsing (C -1).
- `func (e *parseError) Error() string { return ErrParse.Error() + ": " + e.err.Error() }` —
- `func (e *parseError) Is(target error) bool { return target == ErrParse }` — Is reports this error as ErrParse (errors.Is support).
- `func (e *parseError) Unwrap() error { return e.err }` — Unwrap exposes the underlying errno for diagnostics.

### `internal/core/response.go`

- `func NewResponse() *Response` — NewResponse initializes a response to `200 OK` with no headers/body (C http_response_init).
- `func (r *Response) SetStatus(code int, text string)` — SetStatus sets the status code and reason phrase (C http_response_set_status). An empty text sets an empty phrase.
- `func (r *Response) SetHeader(name, value string)` — SetHeader sets a header, replacing any existing one (case-insensitive — C http_response_set_header). Beyond MaxHeaders the add is a no-op, as in C; replacement is always allowed.
- `func (r *Response) SetBody(contentType string, body []byte)` — SetBody copies a body and sets Content-Type (C http_response_set_body). A nil/empty contentType leaves any existing Content-Type header untouched (C only sets when non-NULL). The body is copied so later caller mutation cannot corrupt the response — C copied into owned storage for the same reason.
- `func (r *Response) SetBodyString(contentType, body string)` — SetBodyString is SetBody for string bodies (handlers/interceptors).
- `func (r *Response) SetJSON(statusCode int, jsonText string)` — SetJSON sets a JSON response: status phrase by code + copied body (C http_response_set_json). Phrase map is exactly C's: 201 Created, 204 No Content, 400 Bad Request, 404 Not Found, 500 Internal Server Error, everything else (incl. 200, 406 set via SetStatus elsewhere) "OK". An empty body becomes "{}" (C's NULL/empty fallback).
- `func SendHeaders(fd int, res *Response, keepAlive bool) error` — SendHeaders sends only the status line and headers (C http_send_headers). Framing: chunked responses get "Transfer-Encoding: chunked", others "Content-Length: <body_len>" (XOR — C emits exactly one). Then "Connection: keep-alive|close".
- `func SendChunkFrame(fd int, data []byte) error` — SendChunkFrame writes one raw chunked frame `<hex>\r\n<data>\r\n` (C send_chunk_frame, the static helper behind http_send_chunk and http_send_response's chunked path).
- `func SendChunk(fd int, data []byte) error` — SendChunk sends one chunked-transfer frame (C http_send_chunk): len 0 is a no-op success — never a premature terminator.
- `func FinishChunked(fd int) error` — FinishChunked terminates a chunked response with `0\r\n\r\n` (C http_finish_chunked).
- `func SendResponse(fd int, res *Response, keepAlive bool) error` — SendResponse sends a complete response: headers + framed body (C http_send_response).  Chunked: headers (Transfer-Encoding), then the buffered body split into ≤1024-byte frames (C's step, deliberately small so framing is visible/testable), then the terminating chunk. Non-chunked: Content-Length header, then the raw body bytes.
- `func GuessMimeType(path string) string` — GuessMimeType guesses a MIME type from a path's extension, case-insensitive (C http_guess_mime_type): the same table — html/css/js/json/png/jpg/jpeg/gif/svg/ico, else octet-stream.

### `internal/core/router.go`

- `const (` — Router limits (C include/rest.h).
- `type MediaType int` — MediaType is a negotiated response media type (C rest_media_type_t).
- `const (` —
- `func (m MediaType) MIME() string` — MIME returns the Content-Type string for a negotiated type (C rest_media_mime; unknown values default to JSON).
- `type PathParam struct` — PathParam is one captured `:param` segment (C rest_path_param_t).
- `type Context struct` — Context is the per-request routing context (C rest_context_t).  Attrs is interceptor scratch space (the logger stores its start time in Attrs[0], as C used attrs[0]). Ownership stays with whoever stores the pointer — Go equivalent of C's void* attrs[16].
- `func (c *Context) PathParam(name string) (string, bool)` — PathParam returns the captured value for name (without ':'), and false when absent (C rest_path_param).
- `type Handler func(ctx *Context, res *Response)` — Handler is a route handler (C rest_handler_fn without user_data — closures capture domain state instead).
- `type Route struct` — Route is one registered route (C anonymous routes[] entry).
- `type Interceptor struct` — Interceptor is one Chain-of-Responsibility link (C rest_interceptor_t). Before returns false to short-circuit (response still sent; afters of executed links still run). Either hook may be nil — a nil Before always continues, a nil After is skipped.
- `type App struct` — App is the REST application: server + routes + interceptors + static root (C rest_app_t). Routes match in registration order (first method+pattern wins). Unmatched GETs fall back to StaticDir files, then to 404 JSON.
- `func NewApp(port int) (*App, error)` — NewApp creates an App whose Server binds port (backlog fixed at 128, as C rest_app_init). The returned App is not serving until Run.
- `func NewAppWithServer(srv *Server) *App` — NewAppWithServer builds an App around an existing Server (tests that need a custom drain budget or handler composition). The server's handler is replaced by the App's dispatch.
- `func (a *App) Server() *Server { return a.server }` — Server returns the underlying listening server (tests: Port(), SetDrainOverrideSec).
- `func (a *App) Port() int { return a.server.Port() }` — Port returns the bound port (getsockname-cached; port 0 supported).
- `func (a *App) ListenAddr() string { return a.server.ListenAddr() }` — ListenAddr returns "127.0.0.1:<port>" for raw-socket test clients.
- `func (a *App) SetStaticDir(dir string) { a.staticDir = dir }` — SetStaticDir sets the static-file fallback root for unmatched GET requests (C rest_app_set_static_dir). "" disables the fallback.
- `func (a *App) AddRoute(method, pattern string, h Handler)` — AddRoute registers a route (appended; matched in registration order — C rest_app_add_route). Silently dropped beyond MaxRoutes, as in C.
- `func (a *App) AddInterceptor(ic Interceptor)` — AddInterceptor appends an interceptor to the chain (C rest_app_add_interceptor). Befores run head->tail; afters run in reverse over executed links only.
- `func (a *App) Run() error { return a.server.Run() }` — Run starts serving (blocks in the accept loop until Stop — C rest_app_start).
- `func (a *App) Stop() { a.server.Stop() }` — Stop gracefully stops the underlying server (C rest_app_stop).
- `func (a *App) Dispatch(req *Request, res *Response)` — Dispatch runs routing+interceptors without a socket (unit tests for matching/order/negotiation). Static fallback is skipped (no fd).
- `func (a *App) dispatchInternal(fd int, req *Request, res *Response)` — dispatchInternal is the shared C dispatch_request body; fd<0 means "no socket" (tests) and disables the static fallback.
- `func matchRoute(pattern, path string) ([]PathParam, bool)` — matchRoute matches a pattern against a path, capturing `:params` (C match_route): segment-wise split on '/', segment counts must match, `:name` captures (≤MaxPathParams), literals must be equal.
- `func splitSegments(s string) []string` — splitSegments splits on '/' dropping empties (C strtok_r(copy, "/")).
- `type acceptEntry struct` —
- `func NegotiateAccept(acceptHeader string) MediaType` — NegotiateAccept negotiates a response media type from an Accept header (C rest_negotiate_accept): comma-separated media ranges with optional `;q=` weights; highest q wins (excl. q<=0), ties break by specificity (exact > type-wildcard > full-wildcard) then earlier order.

### `internal/core/server.go`

- `const ShutdownDrainSeconds = 5` — ShutdownDrainSeconds bounds graceful client draining during shutdown (C HTTP_SHUTDOWN_DRAIN_SECONDS).
- `type HandlerFn func(fd int, req *Request, res *Response)` — HandlerFn is the per-request callback (C http_connection_cb: the client fd is passed for static/streaming sends; user_data is replaced by Go closures capturing domain state).
- `type Server struct` — Server is a listening-socket HTTP server (C http_server_t).
- `func NewServer(port, backlog int, handler HandlerFn) (*Server, error)` — NewServer creates the listening socket (socket/setsockopt/bind/listen — C http_server_init). backlog<=0 defaults to 64 (C). Port 0 binds an ephemeral port; read it back with Port()/ListenAddr(). handler may be nil (empty 200 responses, as C's NULL-callback default).
- `func (s *Server) Port() int` — Port returns the actual bound port recorded at bind time via getsockname (so port-0 ephemeral binds are learnable, including after Stop closed the listener). Falls back to live getsockname, then to the configured port.
- `func (s *Server) ListenAddr() string` — ListenAddr returns "127.0.0.1:<port>" for tests/clients that want to connect to a port-0-bound server. The server binds INADDR_ANY like C; loopback is how tests reach it (format manually — no net package).
- `func itoa(n int) string` — itoa formats an int without strconv ceremony at call sites.
- `func (s *Server) SetDrainOverrideSec(sec int)` — SetDrainOverrideSec shrinks the graceful-drain budget (tests only; C's drain_deadline_sec). 0 = default ShutdownDrainSeconds.
- `func (s *Server) Run() error` — Run is the accept loop (C http_server_run): one goroutine per connection. Blocks until Stop clears running (returns nil on clean stop, error on fatal accept failure — C returns -1 there).  Accept-wakeup: Stop shuts down + closes the listen fd and ALSO self-connects (wakeAccept).
- `func (s *Server) track(fd int)` — track registers cfd for shutdown wake-ups (C track_client).
- `func (s *Server) untrack(fd int)` — untrack removes cfd and closes it (C untrack_client + close in the client thread; Go fuses them since the goroutine owns the fd).
- `func (s *Server) serveConn(fd int)` — serveConn is the per-connection loop (C client_thread): parse -> handler -> send while keep-alive holds, then close. Oversized bodies get 400 Payload too large + close; any other parse error closes silently. During shutdown it answers one last request but advertises Connection: close (C: ka = req.keep_alive && srv->running).
- `func isOversized(err error) bool` — isOversized reports whether err is (or wraps) the oversized-body sentinel — the C -2 branch.
- `func (s *Server) Stop()` — Stop gracefully stops the server (C http_server_stop):  1. Clear running; shutdown+close the listen fd and self-connect to wake a blocked accept() on every platform (see Run/wakeAccept). 2.
- `func (s *Server) wakeAccept()` — wakeAccept self-connects to the listening port so a blocked accept() returns even on platforms (macOS/BSD) where shutdown() of a listening socket does not wake accept().

### `internal/core/socket.go`

- `func isEINTR(err error) bool` — Retry EINTR around any (fd, err) syscall result: why a tiny helper — accept/recv/send are the three blocking calls that must never fail just because a signal arrived; centralizing the loop keeps each wrapper's real logic readable.
- `func recvFd(fd int, buf []byte) (int, error)` — recvFd is one recv() syscall: recv(fd, buf, 0) — C's recv(fd,&c,1,0) and recv_exact's recv(fd, buf+total, len-total, 0). golang.org/x/sys/ unix exports Recv only on some platforms/build tags; Read is the portable SO_STREAM recv (flags==0 semantics) used here.
- `func sendFd(fd int, data []byte) (int, error)` — sendFd is one send() syscall: send(fd, data, 0). unix.Write is the portable equivalent on stream sockets (no MSG_* flags needed). MSG_NOSIGNAL equivalent: a dead peer yields EPIPE here; Go's runtime raises SIGPIPE only on stdout/stderr writes (fds 1/2), never on socket writes, so no signal handling is needed for these sends.
- `func Socket() (int, error)` — Socket creates a TCP listening-style socket: socket(AF_INET, SOCK_STREAM, 0) exactly as C http_server_init does. The caller owns the returned fd and must Close it.
- `func SetReuseAddr(fd int) error` — SetReuseAddr sets SO_REUSEADDR on fd (C setsockopt SO_REUSEADDR=1) so a restarted server can rebind a port still draining in TIME_WAIT instead of failing with EADDRINUSE.
- `func Bind(fd int, addr *unix.SockaddrInet4) error` — Bind binds fd to addr (C bind() with a sockaddr_in). Port 0 asks the kernel to assign an ephemeral port — read it back with PortOf.
- `func Listen(fd, backlog int) error` — Listen marks fd passive with the given backlog (C listen(fd, backlog)).
- `func Accept(fd int) (int, *unix.SockaddrInet4, error)` — Accept accepts one pending connection (C accept()). EINTR is retried here so an interruptive signal does not tear down the accept loop; other errors (EINVAL from a shut-down listener, EMFILE, ...) are returned for the caller to treat as fatal — matching C, which breaks out of its loop on any non-EINTR accept failure.
- `func ReadLine(fd int) ([]byte, error)` — ReadLine reads one line (through '\n') byte-wise via recv(fd, &c, 1, 0) — deliberately identical to C's read_line.
- `func RecvExact(fd int, buf []byte) (int, error)` — RecvExact reads exactly len(buf) bytes (C recv_exact): loops recv until the buffer is full, EOF, or error. Returns bytes read (< len only on EOF) so callers can distinguish short reads, as C did.
- `func SendAll(fd int, data []byte) error` — SendAll writes all of data (C send_all): loops send until every byte is queued. EINTR is retried; a 0-byte send (shouldn't happen on a stream socket) is treated as an error to avoid a busy spin.
- `func SetClientTimeouts(fd int)` — SetClientTimeouts configures per-connection socket timeouts exactly as C set_client_timeouts: SO_RCVTIMEO 5s (idle keep-alive reads time out and the connection thread exits) and SO_SNDTIMEO 10s (a stuck peer cannot pin a thread past the shutdown budget). Errors are deliberately ignored, as in C — best-effort hardening only.
- `func timeoutVal(d time.Duration) unix.Timeval` — timeoutVal builds a timeval for d (test clients reuse it for SO_RCVTIMEO so a hung server fails the test fast instead of hanging the suite).
- `func PeerIP(fd int) string` — PeerIP returns the peer IPv4 string via getpeername (C http_parse_request fills client_ip the same way). Returns "" when the peer address is unavailable (e.g. a socketpair in tests, where AF_UNIX has no IPv4 peer) — callers treat "" as "unknown".
- `func PortOf(fd int) int` — PortOf returns the bound local port via getsockname — needed when the server binds port 0 (kernel-assigned ephemeral port) so tests and the startup banner can learn the real port. Returns 0 on failure.
- `func ip4String(a [4]byte) string` — ip4String formats a 4-byte IPv4 address as dotted quad without the net package (C used inet_ntop).
- `func Inet4(ip [4]byte, port int) *unix.SockaddrInet4` — Inet4 constructs a SockaddrInet4 for ip/port (C's struct sockaddr_in literal). ip must be 4 bytes; use ParseIPv4 or pass [4]byte{127,0,0,1}.
- `func ParseIPv4(s string) ([4]byte, bool)` — ParseIPv4 parses a dotted-quad IPv4 literal (C inet_pton(AF_INET,...) equivalent for the literals this server uses). Returns ok=false for anything malformed — deliberately stricter than a general parser: exactly four decimal octets 0-255.
- `var AnyIPv4 = [4]byte{0, 0, 0, 0}` — AnyIPv4 is INADDR_ANY (0.0.0.0): bind every interface, as C does.
- `var LoopbackIPv4 = [4]byte{127, 0, 0, 1}` — LoopbackIPv4 is 127.0.0.1, used by tests.

### `internal/core/static.go`

- `const (` — Static result codes, mirroring C's int returns.
- `func ServeStaticFile(fd int, root, urlPath string, keepAlive bool) int` — ServeStaticFile serves a file from root for urlPath (C http_serve_static_file).  - "/" maps to "/index.html". - Any ".." substring in the mapped path -> 400 {"error":"Invalid path"} sent with Connection: close, and StaticSent returned (C sends the 400 itself and returns the send result 0).

### `internal/core/types.go`

- `const (` — Protocol limits, identical to the C constants in include/http.h:  HTTP_MAX_HEADERS     64 HTTP_MAX_QUERY_PARAMS 32 HTTP_MAX_METHOD_LEN  16 HTTP_MAX_PATH_LEN    1024 HTTP_MAX_BODY_SIZE   (4 * 1024 * 1024) HTTP_SHUTDOWN_DRAIN_SECONDS 5 (server.go)
- `type KV struct` — KV is one owned key/value pair (C http_kv_t): a header or a query pair.
- `type Request struct` — Request is a fully parsed HTTP request (C http_request_t).  RawTarget keeps the undecoded target exactly as sent; Path is the URL-decoded, query-stripped path used for routing. Headers/Query are capped at MaxHeaders/MaxQueryParams entries (extra lines are consumed but dropped, exactly as C caps storage while still reading the line).
- `func NewRequest() *Request` — NewRequest returns a zero request with keep-alive defaulting to true (C http_request_init: HTTP/1.1 semantics until proven HTTP/1.0).
- `func (r *Request) HeaderValue(name string) (string, bool)` — HeaderValue looks up a header by name (case-insensitive, first match wins — C http_request_header). Second result is false when absent.
- `func (r *Request) Header(name string) string` — Header returns the first header value for name, or "" when absent (convenience over HeaderValue for the common "value or empty" case; an explicitly empty header value is indistinguishable, as in C callers that only check for NULL vs a specific string).
- `func (r *Request) QueryValue(key string) (string, bool)` — QueryValue looks up a query parameter by name (case-sensitive — C http_request_query). Second result is false when absent.
- `func (r *Request) QueryParam(key string) string` — QueryParam returns the first query value for key, or "" when absent (convenience over QueryValue). Named distinctly from the Query field — Go forbids a field and method sharing a name.
- `type Response struct` — Response is an HTTP response under construction (C http_response_t).  Chunked switches SendResponse from Content-Length framing to chunked framing. Sent is the Go equivalent of the C dispatcher's status_code==0 sentinel: static serving sends the response itself during dispatch, so the server loop must not send a second time.
- `func (r *Response) HeaderValue(name string) (string, bool)` — HeaderValue looks up a response header by name (case-insensitive, first match wins — headers are stored replaced-on-set, so at most one entry matches in practice).
- `func (r *Response) Header(name string) string` — Header returns the first response header value for name, or "".

### `internal/server/interceptors.go`

- `type Config struct` — Config holds server wiring parameters.
- `func NewApp(st *store.Store, cfg Config, port int) (*core.App, error)` — NewApp builds the core.App: interceptors in C order (request-logger, content-negotiation, common-headers), then routes in C order (reorder before :id), static fallback to cfg.StaticDir. The App's server binds port (0 = ephemeral; read App.Port()).
- `func LogBefore(ctx *core.Context, res *core.Response) bool` — LogBefore stamps the request start time into ctx.Attrs[0] (C log_before stored a timeval* in attrs[0]). Always continues.
- `func LogAfter(ctx *core.Context, res *core.Response)` — LogAfter logs "[ip] METHOD path -> status (µs)" (C log_after, identical format). Runs last (registered first), so it observes the final status — including 406 short-circuits.
- `func ContentNegotiationBefore(ctx *core.Context, res *core.Response) bool` — ContentNegotiationBefore negotiates Accept for /api/ routes only (C content_negotiation_before): unsupported types short-circuit with 406 (returns false — handler never runs, logger still logs); otherwise sets Vary: Accept and records ctx.AcceptMedia. Non-/api/ requests default to JSON and always proceed.
- `func ContentNegotiationAfter(ctx *core.Context, res *core.Response)` — ContentNegotiationAfter transcodes JSON to plain text when text/plain was negotiated for an /api/ request (C content_negotiation_after). Statically-sent responses (res.Sent) and JSON-negotiated responses are untouched; note the C check `status_code == 0` maps to res.Sent here.
- `func HeadersBefore(ctx *core.Context, res *core.Response) bool` — HeadersBefore sets X-Framework: FromScratchC-REST/1.0 (C headers_before, byte-identical value). Always continues.
- `func Interceptors() []core.Interceptor` — Interceptors returns the chain in C registration order.
- `type plainError struct` —
- `type plainTodoLight struct` —
- `type plainEnvelope struct` —
- `type plainTodoFull struct` —
- `func jsonUnmarshal(b []byte, v any) error` — jsonUnmarshal is a lenient encoding/json.Unmarshal: empty input errors (so JSONToPlain falls through to verbatim), matching the old middleware helper this code replaces.
- `func JSONToPlain(jsonBody []byte) string` — JSONToPlain transcodes a JSON response body to plain text following the C interceptor's formats byte-for-byte (error objects, list envelopes, bare arrays, entities; anything else verbatim).
- `func boolWord(b bool) string` — boolWord renders a bool as C's "true"/"false".

### `internal/todos/handlers.go`

- `type Handler struct` — Handler is the todo API handler set, bound to a store.
- `func (h *Handler) List(ctx *core.Context, res *core.Response)` — List handles GET /api/todos: paginated envelope, sent chunked (res.Chunked=true, mirroring C handle_list_todos setting res->chunked). Query: search, done=true/false, page, per_page.
- `func (h *Handler) Get(ctx *core.Context, res *core.Response)` — Get handles GET /api/todos/:id.
- `func (h *Handler) Create(ctx *core.Context, res *core.Response)` — Create handles POST /api/todos.
- `func (h *Handler) Update(ctx *core.Context, res *core.Response)` — Update handles PUT /api/todos/:id (partial update; 404 checked before body parsing, as in C handle_update_todo).
- `func (h *Handler) Reorder(ctx *core.Context, res *core.Response)` — Reorder handles PUT /api/todos/reorder — registered before /api/todos/:id so "reorder" is never captured as an id.
- `func (h *Handler) Delete(ctx *core.Context, res *core.Response)` — Delete handles DELETE /api/todos/:id.

### `internal/todos/json.go`

- `const MaxBodyBytes = 4 * 1024 * 1024` — MaxBodyBytes is the 4 MiB request-body cap (mirrors C HTTP_MAX_BODY_SIZE). NOTE: with the from-scratch parser this cap is enforced in core.ParseRequest (ErrOversized -> 400 Payload too large + close, before any handler runs) — exactly the C layering.
- `var errPayloadTooLarge = errors.New("payload too large")` —
- `func decodeBody(body []byte) (map[string]json.RawMessage, error)` — decodeBody decodes already-read request body bytes as a JSON object (the parser has de-chunked and size-capped them). Invalid JSON or a non-object body -> error mapped to 400 "Invalid JSON body"; over-cap (only reachable via direct handler calls) -> "Payload too large".
- `func decodeObject(body []byte) (map[string]json.RawMessage, error)` — decodeObject requires a JSON object at the top level (C: json_parse must yield JSON_OBJECT, else Invalid JSON body).
- `func getString(m map[string]json.RawMessage, key string, fallback string) string` — getString returns m[key] as a string, or fallback when absent or not a JSON string (C json_get_string tolerance).
- `func getBool(m map[string]json.RawMessage, key string, fallback bool) bool` — getBool returns m[key] as a bool, or fallback (C json_get_bool).
- `func getInt(m map[string]json.RawMessage, key string, fallback int) int` — getInt returns m[key] as an int (JSON number truncated), or fallback (C json_get_int).
- `func decodeCreate(body map[string]json.RawMessage) store.Todo` — decodeCreate extracts a new todo from a POST body (defaults: done=false, priority=2, due_at=0; unknown fields ignored — as in C).
- `func getInt64(m map[string]json.RawMessage, key string, fallback int64) int64` — getInt64 returns m[key] as int64, or fallback (C strtoll-style reads).
- `func applyUpdate(existing store.Todo, body map[string]json.RawMessage) store.Todo` — applyUpdate overlays only fields present in the PUT body onto existing (mirrors handle_update_todo: explicit due_at 0 clears).
- `func writeTodo(res *core.Response, status int, t store.Todo)` — writeTodo marshals a todo and sets it as JSON (status text via core.SetJSON's map: 200 OK / 201 Created).
- `func parseID(ctx *core.Context, res *core.Response) (int64, bool)` — parseID reads the :id path param (C rest_path_param + strtoll). Non-numeric ids become 0 (strtoll semantics) and fail lookup with 404 TODO not found — identical observable behavior to the old Go ParseInt path. Returns ok=false after writing the 404.
- `func writeBodyError(res *core.Response, err error)` — writeBodyError maps a decode failure to the C error responses.

### `internal/todos/reader.go`

- `func bytesReader(b []byte) *bytes.Reader { return bytes.NewReader(b) }` — bytesReader wraps a RawMessage as an io.Reader for json.Decoder.

### `cmd/server/main.go`

- `func main()` —

### `internal/store/store.go` (unchanged SQLite port)

- `Open(path)` / `Close()` / `DB()` — open + migrate (incl. legacy `due_at`/`sort_order` columns), single connection (`MaxOpenConns(1)`, C single-handle parity).
- `Create/Get(ctx, …)` / `ListPage(ctx, Filter)` / `Update/Delete/Reorder(ctx, …)` — bound-parameter CRUD; `ListPage` ordering (manual rank, then modified DESC, id DESC) and transactional reorder (ranks 0/1024/…) mirror C `db.c` exactly. Handlers call these with `context.Background()` (store API intentionally untouched by the core port).
- Filter/Page/Todo shapes are JSON-identical (`sort_order` included) — see §5.
