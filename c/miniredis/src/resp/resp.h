#ifndef MINIRedis_RESP_H
#define MINIRedis_RESP_H

#include <stddef.h>

#include "ds/sds.h"

/*
 * resp — RESP2/RESP3 incremental parser + serializer.
 *
 * Parser contract: resp_parse() consumes ONE complete command (a RESP
 * array of bulk strings) from the head of the client's input buffer.
 * It returns:
 *   RESP_OK        — argc/argv filled; caller must consume `consumed`
 *                    bytes (resp_consume) — pipelined commands remain.
 *   RESP_INCOMPLETE— not enough bytes yet; wait for more TCP data.
 *   RESP_ERR       — protocol error; caller closes the connection.
 * Partial reads can never lose pipelined commands because parsing is a
 * pure function of the accumulated buffer (no streaming state to lose).
 * Bulk lengths are taken from the header (binary-safe); the parser
 * verifies `len` bytes + CRLF are present before copying.
 *
 * Serializer: appends replies to the client's output sds.
 */
#define RESP_OK 0
#define RESP_INCOMPLETE 1
#define RESP_ERR (-1)

/* --- Compatibility API: explicit-consumed array parser + growable buffer ---
 * resp_parse_array() is the buffer-oriented form of resp_parse(): it
 * parses one RESP array of bulk strings from buf[0..len) WITHOUT copying
 * until a full frame is present (partial TCP reads return
 * RESP_INCOMPLETE with nothing copied), and reports the exact consumed
 * byte count so pipelined commands stay intact. resp_cmd_t items are
 * plain (ptr,len) bulk strings (zmalloc copies, NUL-terminated for
 * convenience but binary-safe via len). resp_buf_t is a growable
 * zmalloc-backed reply buffer with write_* helpers mirroring the sds
 * serializers below. The sds-based resp_parse()/resp_* serializers
 * remain the server's primary path (main.c, aof.c); these wrap them. */
typedef enum {
    RESP_STATUS_OK = RESP_OK,
    RESP_STATUS_INCOMPLETE = RESP_INCOMPLETE,
    RESP_STATUS_ERR = RESP_ERR
} resp_status_t;

typedef struct {
    char *ptr;
    size_t len;
} resp_bulk_t;

typedef struct {
    resp_bulk_t *items;
    size_t argc;
} resp_cmd_t;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} resp_buf_t;

resp_status_t resp_parse_array(const char *buf, size_t len, resp_cmd_t *out,
                               size_t *consumed);
void resp_cmd_free(resp_cmd_t *cmd);

void resp_buf_init(resp_buf_t *b);
void resp_buf_free(resp_buf_t *b);
int resp_write_simple_string(resp_buf_t *b, const char *s);
int resp_write_error(resp_buf_t *b, const char *msg);
int resp_write_integer(resp_buf_t *b, long long val);
int resp_write_bulk(resp_buf_t *b, const char *data, size_t len);
int resp_write_null_bulk(resp_buf_t *b);
int resp_buf_append(resp_buf_t *b, const char *data, size_t len);

typedef struct resp_argv {
    sds *argv;   /* malloc'ed array of sds (NULL-terminated by parser) */
    int argc;
} resp_argv_t;

int resp_parse(const char *buf, size_t len, resp_argv_t *out, size_t *consumed);
void resp_argv_free(resp_argv_t *a);
sds resp_consume(sds buf, size_t consumed);

/* Inline RESP (telnet-style space-separated) fallback: real Redis accepts
 * inline commands too; parse one line into argv when the first byte is
 * not '*'. Returns RESP_OK/INCOMPLETE/ERR like resp_parse. */
int resp_parse_inline(const char *buf, size_t len, resp_argv_t *out,
                      size_t *consumed);

/* Serializers (append to `out`, return it). */
sds resp_simple(sds out, const char *s);
sds resp_error(sds out, const char *s);
sds resp_integer(sds out, long long v);
sds resp_bulk(sds out, const char *data, size_t len);
sds resp_bulk_sds(sds out, const sds s);
sds resp_null(sds out);
sds resp_array_len(sds out, long long n);
sds resp_map_len(sds out, long long n);
sds resp_double(sds out, double v);

#endif /* MINIRedis_RESP_H */
