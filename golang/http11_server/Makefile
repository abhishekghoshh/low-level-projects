# http11_server (Go port) — HTTP/1.1 REST todo server (from scratch).
#
# The HTTP/TCP stack is hand-written on raw syscalls
# (golang.org/x/sys/unix): socket/bind/listen/accept/recv/send. No
# stdlib HTTP or TCP helpers anywhere — mirroring c/http11_server
# module-for-module:
#   internal/core/            Framework (types/socket/parse/response/static/server/router)
#   internal/server/          App wiring + interceptors (logger/negotiation/headers)
#   internal/todos/           Todo domain handlers (JSON in/out)
#   internal/store/           SQLite store (prepared queries, migrations)
#   cmd/server/main.go        Entry point / WIRING ONLY (flags, DB init, signals)
#   public/                   Static assets served to clients
#   tests/                    Shell end-to-end suite (Go unit tests live beside code)
#   build/                    Server binary (gitignored)

GO      ?= go
BIN     := build/server

.PHONY: all clean run test test-unit test-race test-full vet fmt

all: $(BIN)

$(BIN):
	mkdir -p build
	CGO_ENABLED=0 $(GO) build -o $(BIN) ./cmd/server

run: $(BIN)
	./$(BIN)

clean:
	rm -rf build
	rm -f server todos.db todos.db-wal todos.db-shm

# Quick smoke: binary builds (full checks are test-unit/test-full).
test: $(BIN)
	@test -x $(BIN) && echo "build OK: $(BIN)"

test-unit:
	$(GO) test ./...

test-race:
	$(GO) test -race ./...

vet:
	$(GO) vet ./...

fmt:
	$(GO) fmt ./...

# Full integration suite driving the real binary on real HTTP traffic.
test-full: $(BIN)
	bash tests/test_http11_server.sh
