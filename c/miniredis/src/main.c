/*
 * main.c — wiring ONLY: signals, init order, listener, client I/O
 * handlers, protocol sniffing, timers, graceful shutdown (see AGENTS.md
 * §3: "main = CLI/menu ONLY, everything else testable").
 *
 * Per-client state: input sds buffer (accumulated TCP bytes), output
 * sds buffer with a flush offset (WRITE event toggled on demand),
 * RESP3 flag (set by HELLO 3), last-access clock for idle timeouts.
 * All buffers are zmalloc-backed (sds) so client memory is honestly
 * counted in used_memory.
 *
 * Protocol multiplexing (data port): the FIRST byte of a connection
 * decides the protocol: '*' -> RESP (with inline fallback), 'G'/'P'/'D'
 * starting a verb token+space -> HTTP (handled in-loop; one request,
 * Connection: close). The sniff waits for up to 7 bytes so "GETTEXT"
 * can't be mistaken for GET.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "bio/bio.h"
#include "cmd/commands.h"
#include "config.h"
#include "ds/sds.h"
#include "evict/evict.h"
#include "ds/skiplist.h"
#include "expire/expire.h"
#include "mem/mem.h"
#include "net/ae.h"
#include "persist/aof.h"
#include "persist/aof_rewrite.h"
#include "persist/rdb.h"
#include "persist/rdb_scheduler.h"
#include "resp/resp.h"
#include "stats/stats.h"
#include "web/http_api.h"

static volatile sig_atomic_t g_signal_received = 0;
static volatile sig_atomic_t g_signal_count = 0;
static ae_event_loop_t *g_el = NULL;
static int g_listen_fd = -1;

/* Process-wide compat engine (cmd_execute path) + eviction engine,
 * bound once at startup from config; see cmd_engine_init/http_api_bind. */
static cmd_engine_t g_cmd_engine;
static evict_engine_t g_evict_engine;

/* --- Eviction store adapter over the live keyspace (main thread) --- */

static size_t main_key_count(void *ctx)
{
    (void)ctx;
    return dict_size(g_db.dict);
}

static size_t main_sample_keys(void *ctx, evict_candidate_t *out,
                               size_t count, int volatile_only,
                               uint64_t *rng_state)
{
    size_t got = 0, guard = 0;
    (void)ctx;
    (void)rng_state; /* dict_random_entry owns its PRNG state */
    while (got < count && guard < count * 20) {
        dict_entry_t *e = dict_random_entry(g_db.dict);
        robj_t *o;
        int64_t ttl;
        guard++;
        if (!e)
            break;
        ttl = expire_get(g_db.expires, (sds)e->key);
        if (volatile_only && ttl < 0)
            continue;
        o = (robj_t *)e->value;
        out[got].key = (const char *)e->key;
        out[got].lru_clock = o->lru_clock & 0x00FFFFFFu;
        out[got].lfu_counter = o->lfu_counter & 0xFFFFu;
        out[got].insert_seq = o->fifo_seq;
        out[got].ttl_ms = ttl;
        out[got].has_ttl = (ttl >= 0) ? 1 : 0;
        got++;
    }
    return got;
}

static int main_delete_key(void *ctx, const char *key)
{
    (void)ctx;
    db_delete_entry(g_db.dict, g_db.expires, (sds)key);
    return 1;
}

static uint32_t main_lru_clock(void *ctx)
{
    (void)ctx;
    return lru_clock();
}

static const evict_store_ops_t g_evict_store_ops = {
    .ctx = NULL,
    .key_count = main_key_count,
    .sample_keys = main_sample_keys,
    .delete_key = main_delete_key,
    .lru_clock = main_lru_clock,
};

/* --- Background AOF rewrite (fork-COW child + delta buffer) --- */

static aof_rewrite_state_t g_aof_rewrite;
static rdb_scheduler_t g_rdb_scheduler;

/* Snapshot of live entries taken at trigger time (parent fills it
 * before fork, child reads its COW copy — no iterator invalidation). */
typedef struct {
    sds key;
    robj_t *o;
} rewrite_entry_t;
static rewrite_entry_t *g_rewrite_entries = NULL;
static size_t g_rewrite_count = 0;

static size_t rewrite_count_cb(void *ctx)
{
    (void)ctx;
    return g_rewrite_count;
}

/* Borrowed-view record builder for one snapshot entry. Allocations for
 * elems/fields arrays are process malloc (child-local, freed before
 * _exit by the serialize path's caller pattern — here we leak-free by
 * allocating per-record scratch that the child frees via free()). */
static int rewrite_get_at_cb(void *ctx, size_t index, aof_live_record_t *out)
{
    rewrite_entry_t *e;
    robj_t *o;
    (void)ctx;
    if (index >= g_rewrite_count)
        return -1;
    e = &g_rewrite_entries[index];
    o = e->o;
    memset(out, 0, sizeof(*out));
    out->key = e->key;
    out->expire_ms = expire_get(g_db.expires, e->key);
    switch (o->type) {
    case VAL_STRING:
        out->type = AOF_CMD_STRING;
        out->str_ptr = (const char *)o->ptr;
        out->str_len = sdslen((sds)o->ptr);
        break;
    case VAL_LIST: {
        list_obj_t *l = (list_obj_t *)o->ptr;
        list_node_t *n;
        size_t i = 0;
        out->type = AOF_CMD_LIST;
        out->elems = (const char **)calloc(
            l->len ? l->len : 1, sizeof(char *));
        out->elem_lens = (size_t *)calloc(
            l->len ? l->len : 1, sizeof(size_t));
        if (!out->elems || !out->elem_lens)
            return -1;
        for (n = l->head; n && i < l->len; n = n->next, i++) {
            out->elems[i] = n->elem;
            out->elem_lens[i] = sdslen(n->elem);
        }
        out->elem_count = i;
        break;
    }
    case VAL_SET: {
        dict_t *d = (dict_t *)o->ptr;
        dict_iterator_t *it = dict_get_iterator(d);
        dict_entry_t *de;
        size_t cap = dict_size(d) ? dict_size(d) : 1, i = 0;
        out->type = AOF_CMD_SET;
        out->elems = (const char **)calloc(cap, sizeof(char *));
        out->elem_lens = (size_t *)calloc(cap, sizeof(size_t));
        if (!out->elems || !out->elem_lens) {
            dict_release_iterator(it);
            return -1;
        }
        while ((de = dict_next(it)) != NULL && i < cap) {
            out->elems[i] = (sds)de->key;
            out->elem_lens[i] = sdslen((sds)de->key);
            i++;
        }
        out->elem_count = i;
        dict_release_iterator(it);
        break;
    }
    case VAL_HASH: {
        dict_t *d = (dict_t *)o->ptr;
        dict_iterator_t *it = dict_get_iterator(d);
        dict_entry_t *de;
        size_t cap = dict_size(d) ? dict_size(d) : 1, i = 0;
        out->type = AOF_CMD_HASH;
        out->fields = (const char **)calloc(cap, sizeof(char *));
        out->vals = (const char **)calloc(cap, sizeof(char *));
        out->val_lens = (size_t *)calloc(cap, sizeof(size_t));
        if (!out->fields || !out->vals || !out->val_lens) {
            dict_release_iterator(it);
            return -1;
        }
        while ((de = dict_next(it)) != NULL && i < cap) {
            out->fields[i] = (sds)de->key;
            out->vals[i] = (sds)de->value;
            out->val_lens[i] = sdslen((sds)de->value);
            i++;
        }
        out->pair_count = i;
        dict_release_iterator(it);
        break;
    }
    case VAL_ZSET: {
        zset_t *z = (zset_t *)o->ptr;
        skiplist_node_t *x;
        size_t cap = zset_card(z) ? zset_card(z) : 1, i = 0;
        out->type = AOF_CMD_ZSET;
        out->fields = (const char **)calloc(cap, sizeof(char *));
        out->scores = (double *)calloc(cap, sizeof(double));
        if (!out->fields || !out->scores)
            return -1;
        for (x = z->zsl->header->level[0].forward; x && i < cap;
             x = x->level[0].forward) {
            out->fields[i] = x->member;
            out->scores[i] = x->score;
            i++;
        }
        out->pair_count = i;
        break;
    }
    default:
        return -1;
    }
    return 0;
}

static void rewrite_snapshot_collect(void)
{
    dict_iterator_t *it = dict_get_iterator(g_db.dict);
    dict_entry_t *e;
    size_t cap = 64, n = 0;
    g_rewrite_entries = (rewrite_entry_t *)zrealloc(
        g_rewrite_entries, sizeof(rewrite_entry_t) * cap);
    while ((e = dict_next(it)) != NULL) {
        if (expire_is_expired(g_db.expires, (sds)e->key))
            continue;
        if (n == cap) {
            cap *= 2;
            g_rewrite_entries = (rewrite_entry_t *)zrealloc(
                g_rewrite_entries, sizeof(rewrite_entry_t) * cap);
        }
        g_rewrite_entries[n].key = sdsdup((sds)e->key);
        g_rewrite_entries[n].o = (robj_t *)e->value;
        n++;
    }
    dict_release_iterator(it);
    g_rewrite_count = n;
}

static void rewrite_snapshot_free(void)
{
    size_t i;
    for (i = 0; i < g_rewrite_count; i++)
        sdsfree(g_rewrite_entries[i].key);
    g_rewrite_count = 0;
}

/** @brief BGREWRITEAOF trigger (registered with the rewrite module). */
static int main_rewrite_trigger(void)
{
    aof_rewrite_ops_t ops;
    if (!server_config.appendonly || g_aof_rewrite.active)
        return -1;
    rewrite_snapshot_collect();
    memset(&ops, 0, sizeof(ops));
    ops.count = rewrite_count_cb;
    ops.get_at = rewrite_get_at_cb;
    if (aof_rewrite_background(&g_aof_rewrite, &ops) != 0) {
        rewrite_snapshot_free();
        return -1;
    }
    return 0;
}

typedef enum { PROTO_UNDECIDED = 0, PROTO_RESP, PROTO_HTTP } client_proto_t;

typedef struct client {
    int fd;
    sds inbuf;    /* unconsumed input bytes */
    sds outbuf;   /* pending output bytes */
    size_t out_sent; /* bytes already flushed from outbuf */
    int resp3;    /* set by HELLO 3 */
    int proto;    /* client_proto_t */
    int http_done; /* HTTP request fully handled; close after flush */
    uint64_t last_access_ms;
} client_t;

/** @brief Signal handler: set flags only (async-signal-safe). */
static void handle_signal(int sig)
{
    (void)sig;
    g_signal_received = 1;
    g_signal_count++;
    if (g_signal_count >= 2)
        _exit(1); /* second signal: immediate exit (documented) */
}

/** @brief Put a socket/fd into non-blocking mode. */
static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 ? 0 : -1;
}

/** @brief Close a client and free its buffers (loop thread only). */
static void close_client(ae_event_loop_t *el, client_t *c)
{
    ae_delete_file_event(el, c->fd, AE_READABLE | AE_WRITABLE);
    close(c->fd);
    sdsfree(c->inbuf);
    sdsfree(c->outbuf);
    zfree(c);
}

/** @brief Write handler (declared here; defined below). */
void client_write_handler(ae_event_loop_t *el, int fd, void *client_data,
                          int mask);

/** @brief Toggle WRITE interest based on whether outbuf has pending bytes. */
static void update_write_interest(ae_event_loop_t *el, client_t *c)
{
    int want_write = (sdslen(c->outbuf) > c->out_sent) ? 1 : 0;
    if (want_write) {
        (void)ae_create_file_event(el, c->fd, AE_WRITABLE,
                                   client_write_handler, c);
    } else {
        ae_delete_file_event(el, c->fd, AE_WRITABLE);
    }
}

/** @brief Try a non-blocking flush; returns bytes sent or -1 on error. */
static ssize_t flush_client(client_t *c)
{
    ssize_t n;
    if (sdslen(c->outbuf) <= c->out_sent)
        return 0;
    n = send(c->fd, c->outbuf + c->out_sent,
             sdslen(c->outbuf) - c->out_sent, 0);
    if (n > 0) {
        c->out_sent += (size_t)n;
        if (c->out_sent >= sdslen(c->outbuf)) {
            c->outbuf = sdsclear(c->outbuf);
            c->out_sent = 0;
        }
    }
    return n;
}

/** @brief Append a reply and try to flush immediately (low latency). */
static void queue_reply(ae_event_loop_t *el, client_t *c)
{
    (void)flush_client(c);
    update_write_interest(el, c);
}

/** @brief Decide HTTP vs RESP from the first bytes of a new connection. */
static int sniff_is_http(const char *buf, size_t len)
{
    /* token + space with correct guards (blueprint POST bug fixed):
     * GET needs 4 ("GET "), POST 5 ("POST "), DELETE 7 ("DELETE "). */
    if (len >= 4 && memcmp(buf, "GET ", 4) == 0)
        return 1;
    if (len >= 5 && memcmp(buf, "POST ", 5) == 0)
        return 1;
    if (len >= 7 && memcmp(buf, "DELETE ", 7) == 0)
        return 1;
    if (len >= 5 && memcmp(buf, "HEAD ", 5) == 0)
        return 1;
    if (len < 7) {
        /* ambiguous prefix ("G", "GE", "GET", ...) — wait for more,
         * unless the first byte already rules HTTP out */
        if (len > 0 && buf[0] != 'G' && buf[0] != 'P' && buf[0] != 'D' &&
            buf[0] != 'H' && buf[0] != '*')
            return 0; /* inline RESP */
        if (len > 0 && (buf[0] == 'G' || buf[0] == 'P' || buf[0] == 'D' ||
                        buf[0] == 'H'))
            return -1; /* undecided: need more bytes (or a timeout) */
        return 0;
    }
    return 0;
}

/**
 * @brief Process all complete commands currently in c->inbuf (RESP mode).
 *
 * Drives the compat pipeline resp_parse_array() -> cmd_execute()
 * (cmd_engine_t bound at startup; full argv forwards to
 * execute_command). Partial frames stay buffered — pipelining is
 * preserved by the explicit consumed count. HELLO pre-scan keeps
 * per-connection RESP3 selection working on this path.
 * @return 1 to keep the client alive, 0 to close it.
 */
static int process_resp_input(client_t *c)
{
    while (sdslen(c->inbuf) > 0) {
        resp_cmd_t parsed;
        size_t consumed = 0;
        resp_status_t st = resp_parse_array(c->inbuf, sdslen(c->inbuf),
                                            &parsed, &consumed);
        if (st == RESP_STATUS_INCOMPLETE)
            return 1;
        if (st == RESP_STATUS_ERR) {
            c->outbuf = resp_error(c->outbuf,
                                   "ERR Protocol error");
            return 0;
        }
        if (parsed.argc >= 1 &&
            sds_case_equal(parsed.items[0].ptr, parsed.items[0].len,
                           "HELLO", 5)) {
            long long proto = 2;
            if (parsed.argc == 2 && parsed.items[1].len >= 1 &&
                parsed.items[1].ptr[0] >= '0' &&
                parsed.items[1].ptr[0] <= '9')
                proto = parsed.items[1].ptr[0] - '0';
            if (proto == 3)
                c->resp3 = 1;
        }
        {
            resp_buf_t reply;
            resp_buf_init(&reply);
            /* cmd_execute forwards RESP2 framing; RESP3 map replies
             * (HELLO/MEMORY/HGETALL) are produced inside via
             * execute_command's resp3 flag — honour it by seeding
             * the engine path: temporarily flip via a direct call
             * when resp3 is set. */
            if (c->resp3) {
                sds *argv = (sds *)zcalloc(sizeof(sds) * parsed.argc);
                size_t i;
                for (i = 0; i < parsed.argc; i++)
                    argv[i] = sdsnewlen(parsed.items[i].ptr,
                                        parsed.items[i].len);
                {
                    sds rout = sdsempty();
                    execute_command(&rout, (int)parsed.argc, argv, 1, 0);
                    resp_buf_append(&reply, rout, sdslen(rout));
                    sdsfree(rout);
                }
                for (i = 0; i < parsed.argc; i++)
                    sdsfree(argv[i]);
                zfree(argv);
            } else {
                (void)cmd_execute(&g_cmd_engine, &parsed, &reply);
            }
            c->outbuf = sdscatlen(c->outbuf, reply.data, reply.len);
            resp_buf_free(&reply);
        }
        resp_cmd_free(&parsed);
        c->inbuf = resp_consume(c->inbuf, consumed);
    }
    return 1;
}

/** @brief Read handler (ae file proc): recv loop, then process. */
void client_read_handler(ae_event_loop_t *el, int fd, void *client_data,
                         int mask)
{
    client_t *c = (client_t *)client_data;
    (void)mask;
    for (;;) {
        char buf[65536];
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            c->last_access_ms = unix_ms();
            c->inbuf = sdscatlen(c->inbuf, buf, (size_t)n);
            if ((size_t)n < sizeof(buf))
                break;
            continue;
        }
        if (n == 0) {
            close_client(el, c);
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
        close_client(el, c);
        return;
    }
    if (sdslen(c->inbuf) == 0)
        return;

    if (c->proto == PROTO_UNDECIDED) {
        int sniff = sniff_is_http(c->inbuf, sdslen(c->inbuf));
        if (sniff < 0)
            return; /* ambiguous prefix: wait for more bytes */
        c->proto = sniff ? PROTO_HTTP : PROTO_RESP;
    }

    if (c->proto == PROTO_HTTP) {
        /* Wait until the full request (headers + Content-Length body)
         * is buffered: clients may split headers/body across segments,
         * and dispatching a partial body yields spurious 400s. */
        if (!http_request_complete(c->inbuf, sdslen(c->inbuf))) {
            if (sdslen(c->inbuf) > (size_t)(4 * 1024 * 1024))
                close_client(el, c); /* runaway request: drop it */
            return;
        }
        /* one request per connection (Connection: close) */
        if (http_handle_request(&c->outbuf, c->inbuf, sdslen(c->inbuf)))
            c->http_done = 1;
        /* drop the request bytes; close after flush */
        c->inbuf = sdsclear(c->inbuf);
        queue_reply(el, c);
        if (sdslen(c->outbuf) == c->out_sent) {
            close_client(el, c);
        }
        return;
    }

    if (!process_resp_input(c)) {
        queue_reply(el, c);
        if (sdslen(c->outbuf) > c->out_sent) {
            /* best-effort flush then close */
            (void)flush_client(c);
        }
        close_client(el, c);
        return;
    }
    queue_reply(el, c);
}

/** @brief Write handler (ae file proc): flush pending output. */
void client_write_handler(ae_event_loop_t *el, int fd, void *client_data,
                          int mask)
{
    client_t *c = (client_t *)client_data;
    ssize_t n;
    (void)fd;
    (void)mask;
    n = flush_client(c);
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        close_client(el, c);
        return;
    }
    if (sdslen(c->outbuf) == 0 && c->http_done) {
        close_client(el, c);
        return;
    }
    update_write_interest(el, c);
}

/** @brief Accept handler (listener READABLE): drain pending connections. */
static void accept_handler(ae_event_loop_t *el, int fd, void *client_data,
                           int mask)
{
    (void)client_data;
    (void)mask;
    for (;;) {
        struct sockaddr_in addr;
        socklen_t alen = sizeof(addr);
        int cfd = accept(fd, (struct sockaddr *)&addr, &alen);
        client_t *c;
        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            /* EAGAIN: backlog drained */
            break;
        }
        (void)set_nonblocking(cfd);
        {
            int one = 1;
            (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        }
        c = (client_t *)zcalloc(sizeof(client_t));
        c->fd = cfd;
        c->inbuf = sdsempty();
        c->outbuf = sdsempty();
        c->out_sent = 0;
        c->resp3 = 0;
        c->proto = PROTO_UNDECIDED;
        c->http_done = 0;
        c->last_access_ms = unix_ms();
        if (ae_create_file_event(el, cfd, AE_READABLE, client_read_handler,
                                 c) != AE_OK) {
            close(cfd);
            sdsfree(c->inbuf);
            sdsfree(c->outbuf);
            zfree(c);
            continue;
        }
        /* Also register WRITE proc slot without enabling the event:
         * update_write_interest enables it on demand. Registering with
         * mask AE_WRITABLE here would busy-spin on writable sockets,
         * so we only create the READ registration above. */
        stats_on_connect();
    }
}

/** @brief Active-expiry + AOF/RDB periodic timer (100 ms). */
static int server_cron(ae_event_loop_t *el, long long id, void *client_data)
{
    int bg_status = 0;
    int rewrite_rc;
    (void)el;
    (void)id;
    (void)client_data;
    expire_cycle(g_db.expires, g_db.dict, db_delete_for_expire);
    (void)aof_sync_tick();
    (void)rdb_poll_child2(&bg_status);
    /* Background AOF rewrite: trigger past the configured threshold
     * (default 64 MiB), then poll to finalize (delta drain + atomic
     * rename, then aof_reopen so appends land on the new inode). */
    if (server_config.appendonly && !g_aof_rewrite.active &&
        aof_bytes_written() > server_config.aof_rewrite_min_bytes) {
        (void)main_rewrite_trigger();
    }
    rewrite_rc = aof_rewrite_poll(&g_aof_rewrite, NULL);
    if (rewrite_rc == 1) {
        (void)aof_reopen();
        rewrite_snapshot_free();
    } else if (rewrite_rc < 0) {
        rewrite_snapshot_free();
    }
    evict_stats_refresh(g_db.dict, g_db.expires);
    return 100;
}

/** @brief Create the listening socket (SO_REUSEADDR, backlog 511). */
static int create_listener(int port, const char *bind_addr)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    int one = 1;
    if (fd < 0)
        return -1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (bind_addr && bind_addr[0] &&
        strcmp(bind_addr, "0.0.0.0") != 0 &&
        strcmp(bind_addr, "*") != 0) {
        if (inet_pton(AF_INET, bind_addr, &addr.sin_addr) != 1) {
            close(fd);
            return -1;
        }
    } else {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 511) != 0) {
        close(fd);
        return -1;
    }
    (void)set_nonblocking(fd);
    return fd;
}

/** @brief Simple daemonize: fork, parent exits, child continues. */
static int daemonize(void)
{
    pid_t pid = fork();
    if (pid < 0)
        return 0;
    if (pid > 0)
        _exit(0);
    if (setsid() < 0)
        return 0;
    /* detach stdio to /dev/null (keep stderr for fatal errors only via
     * reopening: simplest is to leave fds; documented simplification) */
    (void)chdir("/");
    return 1;
}

/** @brief Print the readiness banner. */
static void print_banner(void)
{
    printf("miniredis 1.0.0 is ready to accept connections\n");
    printf("The server is now ready to accept connections on port %d\n",
           server_config.port);
    fflush(stdout);
}

/**
 * @brief Entry point: config -> mem/stats/db init -> RDB load -> AOF
 *        open+replay -> BIO -> listener -> ae loop -> graceful shutdown.
 */
int main(int argc, char **argv)
{
    config_defaults();
    if (!config_parse_cli(argc, argv)) {
        fprintf(stderr, "Error: failed to parse configuration\n");
        return EXIT_FAILURE;
    }

    /* ignore SIGPIPE (writes to closed clients return EPIPE instead) */
    (void)signal(SIGPIPE, SIG_IGN);

    mem_init();
    mem_set_max((size_t)server_config.maxmemory);
    lru_clock_init();
    stats_init();
    db_init();
    rdb_scheduler_init(&g_rdb_scheduler);

    /* Bind the compat engines once (RESP via cmd_execute, HTTP via
     * http_api_bind). Policy/samples come from config so
     * --policy/--samples/--maxmemory-policy all take effect;
     * gate_oom() re-reads config per call, so CONFIG SET stays live. */
    evict_init(&g_evict_engine, (evict_policy_t)server_config.maxmemory_policy,
               evict_is_volatile_policy(server_config.maxmemory_policy),
               (size_t)server_config.maxmemory_samples);
    {
        cmd_db_ops_t zero_cmd_ops;
        http_db_ops_t zero_http_ops;
        memset(&zero_cmd_ops, 0, sizeof(zero_cmd_ops));
        memset(&zero_http_ops, 0, sizeof(zero_http_ops));
        cmd_engine_init(&g_cmd_engine, zero_cmd_ops, &g_evict_engine,
                        &g_evict_store_ops);
        /* Zeroed HTTP ops: http_api.c lazily installs its default
         * keyspace adapter on first use (same g_db), while the bound
         * eviction engine/ops here drive POST budget checks. */
        http_api_bind(zero_http_ops, &g_evict_engine, &g_evict_store_ops);
    }

    if (server_config.dir[0] && strcmp(server_config.dir, ".") != 0) {
        /* ensure dir exists (best effort; failure surfaces later as an
         * RDB/AOF open error with a clear message) */
        (void)mkdir(server_config.dir, 0755);
    }

    /* RDB load first (missing file = successful empty start), then AOF
     * replay on top. A corrupt snapshot either aborts startup
     * (rdb-fail-on-error yes) or warns and continues so AOF replay can
     * still recover the keyspace (default). */
    if (!rdb_load(server_config.dir, server_config.dbfilename, g_db.dict,
                  g_db.expires)) {
        char rdb_full[1024];
        int saved_errno = errno;
        snprintf(rdb_full, sizeof(rdb_full), "%s/%s", server_config.dir,
                 server_config.dbfilename);
        fprintf(stderr,
                "Error: rdb_load failed for '%s' (errno=%d: %s)\n",
                rdb_full, saved_errno,
                saved_errno ? strerror(saved_errno)
                            : "corrupt or invalid snapshot");
        if (server_config.rdb_fail_on_error) {
            fprintf(stderr,
                    "Error: aborting startup due to rdb-fail-on-error=yes\n");
            return EXIT_FAILURE;
        }
        fprintf(stderr,
                "Warning: continuing startup without RDB snapshot "
                "(AOF replay will run if enabled)\n");
    }
    if (!aof_open(server_config.dir, server_config.appendfilename,
                  server_config.appendonly, server_config.appendfsync)) {
        fprintf(stderr, "Error: failed to open AOF; aborting\n");
        return EXIT_FAILURE;
    }
    {
        char aof_full[1024];
        snprintf(aof_full, sizeof(aof_full), "%s/%s", server_config.dir,
                 server_config.appendfilename);
        aof_rewrite_init(&g_aof_rewrite, aof_full);
        aof_rewrite_set_hook(&g_aof_rewrite);
        aof_rewrite_set_trigger(main_rewrite_trigger);
    }
    if (server_config.appendonly) {
        (void)aof_load(execute_command);
    }

    if (!bio_init()) {
        fprintf(stderr, "Error: failed to start BIO thread\n");
        return EXIT_FAILURE;
    }

    g_el = ae_create();
    if (!g_el) {
        fprintf(stderr, "Error: failed to create event loop\n");
        return EXIT_FAILURE;
    }

    g_listen_fd = create_listener(server_config.port, server_config.bind);
    if (g_listen_fd < 0) {
        fprintf(stderr, "Error: cannot bind to port %d\n",
                server_config.port);
        ae_delete(g_el);
        return EXIT_FAILURE;
    }
    if (ae_create_file_event(g_el, g_listen_fd, AE_READABLE, accept_handler,
                             NULL) != AE_OK) {
        fprintf(stderr, "Error: cannot register listener\n");
        close(g_listen_fd);
        ae_delete(g_el);
        return EXIT_FAILURE;
    }
    (void)ae_create_timer_event(g_el, 100, server_cron, NULL);
    (void)rdb_scheduler_attach(&g_rdb_scheduler, g_el);

    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
    }

    if (server_config.daemonize) {
        if (!daemonize())
            fprintf(stderr, "Warning: daemonize fork failed; continuing\n");
    }

    print_banner();

    while (!g_signal_received && !ae_stop_flag(g_el)) {
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 100000; /* 100 ms tick (timers also bound the wait) */
        (void)ae_poll(g_el, &tv);
    }

    /* Graceful shutdown: save when save points are configured and the
     * keyspace is dirty (documented rule). Close listener, BIO drain. */
    if (g_listen_fd >= 0) {
        ae_delete_file_event(g_el, g_listen_fd, AE_READABLE);
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    if (server_config.rdb_enabled && server_config.save_count > 0 &&
        config_dirty() > 0 && config_should_snapshot()) {
        (void)rdb_save_sync(server_config.dir, server_config.dbfilename,
                            g_db.dict, g_db.expires);
    }
    bio_shutdown();
    aof_close();
    ae_delete(g_el);
    g_el = NULL;
    db_shutdown();
    return EXIT_SUCCESS;
}
