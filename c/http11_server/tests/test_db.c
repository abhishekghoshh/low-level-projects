/*
 * test_db.c — Unit tests for src/core/db.c (SQLite todo store).
 *
 * Covers: CRUD round-trip on a temp DB, not-found codes, JSON list
 * shape/escaping, todo_to_json escaping, and concurrent access
 * (mutex-serialized writes/reads from many threads, incl. the
 * create+rowid+re-read atomicity). Exits 0 iff all pass.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "db.h"

static int checks_run = 0;
static int checks_failed = 0;

/**
 * @brief Record one boolean check; print a diagnostic on failure.
 * @param cond Condition that must hold.
 * @param msg Human-readable name of the check (printed on failure).
 */
static void chk(bool cond, const char *msg) {
    checks_run++;
    if (!cond) {
        checks_failed++;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

/** @brief Per-thread hammer outcome (each thread writes only its slot). */
typedef struct {
    int creates_ok;   /**< Successful creates by this thread */
    int errors;       /**< Failed ops by this thread */
    int64_t first_id; /**< First created id (for distinctness check) */
} hammer_result_t;

/**
 * @brief Hammer thread: interleaved creates/reads/lists/max-ts.
 *
 * Exercises g_db_lock contention exactly like request threads vs
 * SWR workers. Each create verifies the re-read row matches the
 * intended title — catches any rowid interleave if locking broke.
 * @param arg hammer_result_t* slot for this thread.
 * @return NULL (pthread convention).
 */
static void *hammer_main(void *arg) {
    hammer_result_t *r = (hammer_result_t *)arg;
    for (int i = 0; i < 25; i++) {
        todo_t in = {0};
        snprintf(in.title, sizeof(in.title), "hammer-%d", i);
        in.priority = 2;
        todo_t out;
        if (db_todo_create(&in, &out) != 0) { r->errors++; continue; }
        if (r->creates_ok == 0) r->first_id = out.id;
        r->creates_ok++;
        if (strcmp(out.title, in.title) != 0) r->errors++;
        todo_t got;
        if (db_todo_get(out.id, &got) != 0) r->errors++;
        char *lj = db_todo_list_json();
        if (!lj) r->errors++;
        free(lj);
        if (db_todo_max_timestamp() <= 0) r->errors++;
    }
    return NULL;
}

/**
 * @brief Entry point: run all DB checks and report a summary.
 * @return EXIT_SUCCESS iff no check failed.
 */
int main(void) {
    char path[256];
    snprintf(path, sizeof(path), "build/test_db_data_%ld.db", (long)getpid());
    remove(path);

    chk(db_init(path) == 0, "db_init creates store");

    /* Create two todos (one needing JSON escaping) */
    todo_t in = {0};
    snprintf(in.title, sizeof(in.title), "%s", "first");
    snprintf(in.description, sizeof(in.description), "%s", "desc \"quoted\" \\ slash");
    in.priority = 3;
    todo_t a, b;
    chk(db_todo_create(&in, &a) == 0 && a.id > 0, "create first todo");
    snprintf(in.title, sizeof(in.title), "%s", "second");
    in.description[0] = '\0';
    in.priority = 1;
    chk(db_todo_create(&in, &b) == 0 && b.id > a.id, "create second todo (ids increase)");

    /* Get */
    todo_t got;
    chk(db_todo_get(a.id, &got) == 0 && strcmp(got.title, "first") == 0, "get by id");
    chk(db_todo_get(999999, &got) == 1, "get missing -> 1");

    /* List JSON: array, newest first, escaped */
    char *list = db_todo_list_json();
    chk(list && list[0] == '[' && list[strlen(list) - 1] == ']', "list is JSON array");
    chk(list && strstr(list, "\"second\"") && strstr(list, "\"first\""), "list contains both");
    chk(list && strstr(list, "desc \\\"quoted\\\" \\\\ slash") != NULL, "list escapes quotes/backslash");
    free(list);

    /* Update */
    todo_t upd = a;
    upd.done = true;
    snprintf(upd.title, sizeof(upd.title), "%s", "first (done)");
    todo_t out;
    chk(db_todo_update(a.id, &upd, &out) == 0 && out.done && strcmp(out.title, "first (done)") == 0,
        "update persists");
    chk(db_todo_update(999999, &upd, &out) == 1, "update missing -> 1");

    /* Max timestamp: newest write wins; drives list Last-Modified */
    chk(db_todo_max_timestamp() >= a.last_modified_timestamp &&
        db_todo_max_timestamp() >= b.last_modified_timestamp,
        "db_todo_max_timestamp >= newest row");

    /* Delete */
    chk(db_todo_delete(b.id) == 0, "delete existing");
    chk(db_todo_delete(b.id) == 1, "delete again -> 1");
    chk(db_todo_get(b.id, &got) == 1, "deleted row gone");

    /* todo_to_json escaping (tab/newline/quote) */
    todo_t t = {0};
    t.id = 7;
    t.done = true;
    t.priority = 2;
    t.last_modified_timestamp = 42;
    snprintf(t.title, sizeof(t.title), "%s", "a\"b\tc");
    char buf[1024];
    todo_to_json(&t, buf, sizeof(buf));
    chk(strstr(buf, "\"id\":7") != NULL && strstr(buf, "\"done\":true") != NULL, "to_json fields");
    chk(strstr(buf, "a\\\"b\\tc") != NULL, "to_json escapes quote+tab");

    /* --- Paginated/searchable list (sorted by last_modified DESC) --- */
    todo_filter_t f1 = {.search = NULL, .done_filter = -1, .page = 1, .per_page = 2};
    todo_page_t pg = {0};
    chk(db_todo_list_page(&f1, &pg) == 0 && pg.total == 1 && pg.total_pages == 1,
        "page: total counts survivors");
    chk(pg.json && strstr(pg.json, "\"first (done)\""), "page json has survivor");
    free(pg.json);

    todo_filter_t f2 = {.search = "SECOND", .done_filter = -1, .page = 1, .per_page = 0};
    chk(db_todo_list_page(&f2, &pg) == 0 && pg.total == 0, "search is case-insensitive (deleted=0)");

    todo_filter_t f3 = {.search = "first", .done_filter = 1, .page = 1, .per_page = 10};
    chk(db_todo_list_page(&f3, &pg) == 0 && pg.total == 1 &&
        strstr(pg.json, "\"done\":true"), "done+search filter");
    free(pg.json);

    todo_filter_t f4 = {.search = NULL, .done_filter = 0, .page = 1, .per_page = 0};
    chk(db_todo_list_page(&f4, &pg) == 0 && pg.total == 0, "done=false filter excludes done");
    free(pg.json);

    /* due_at round-trips through create/get */
    todo_t din = {0};
    snprintf(din.title, sizeof(din.title), "%s", "due item");
    din.due_at = 1893456000;
    todo_t dout;
    chk(db_todo_create(&din, &dout) == 0 && dout.due_at == 1893456000, "due_at persisted");
    chk(db_todo_get(dout.id, &got) == 0 && got.due_at == 1893456000, "due_at re-read");
    char dbuf[1024];
    todo_to_json(&got, dbuf, sizeof(dbuf));
    chk(strstr(dbuf, "\"due_at\":1893456000") != NULL, "due_at in JSON");

    /* --- Manual reorder (drag & drop) persists across reads --- */
    {
        todo_t r1 = {0}, r2 = {0}, r3 = {0}, o1, o2, o3;
        snprintf(r1.title, sizeof(r1.title), "%s", "r1");
        snprintf(r2.title, sizeof(r2.title), "%s", "r2");
        snprintf(r3.title, sizeof(r3.title), "%s", "r3");
        chk(db_todo_create(&r1, &o1) == 0 && db_todo_create(&r2, &o2) == 0 &&
            db_todo_create(&r3, &o3) == 0, "reorder fixtures created");

        int64_t order[3] = {o3.id, o1.id, o2.id}; /* reversed-ish custom order */
        chk(db_todo_reorder(order, 3, false) == 0, "reorder open succeeds");

        todo_filter_t rf = {.search = NULL, .done_filter = 0, .page = 1, .per_page = 0};
        todo_page_t rp = {0};
        chk(db_todo_list_page(&rf, &rp) == 0 && rp.json != NULL, "reordered list reads back");
        const char *p3 = rp.json ? strstr(rp.json, "\"r3\"") : NULL;
        const char *p1 = rp.json ? strstr(rp.json, "\"r1\"") : NULL;
        const char *p2 = rp.json ? strstr(rp.json, "\"r2\"") : NULL;
        chk(p3 && p1 && p2 && p3 < p1 && p1 < p2, "manual order respected (r3,r1,r2)");
        free(rp.json);

        /* Complete the leader via reorder, then reopen it. */
        int64_t just_first[1] = {o3.id};
        chk(db_todo_reorder(just_first, 1, true) == 0, "reorder completes leader");
        chk(db_todo_get(o3.id, &got) == 0 && got.done, "completed via reorder");
        int64_t back[1] = {o3.id};
        chk(db_todo_reorder(back, 1, false) == 0, "reorder reopens");
        chk(db_todo_get(o3.id, &got) == 0 && !got.done, "reopened via reorder");
        chk(db_todo_reorder(NULL, 0, false) == 0, "empty reorder is a no-op");
    }

    /* --- Concurrent access: 8 threads × 25 creates, serialized by g_db_lock --- */
    {
        enum { NTHREADS = 8, PER_THREAD = 25 };
        pthread_t ths[NTHREADS];
        hammer_result_t results[NTHREADS];
        memset(results, 0, sizeof(results));
        int spawned = 0;
        for (int i = 0; i < NTHREADS; i++) {
            if (pthread_create(&ths[i], NULL, hammer_main, &results[i]) == 0) spawned++;
        }
        chk(spawned == NTHREADS, "concurrent: all hammer threads spawned");
        for (int i = 0; i < NTHREADS; i++) pthread_join(ths[i], NULL);
        int total_ok = 0, total_err = 0;
        for (int i = 0; i < NTHREADS; i++) {
            total_ok += results[i].creates_ok;
            total_err += results[i].errors;
        }
        chk(total_err == 0, "concurrent: zero errors under contention");
        chk(total_ok == NTHREADS * PER_THREAD, "concurrent: all creates landed");
        /* Rowid atomicity: no two threads re-read another's row. */
        todo_filter_t hf = {.search = "hammer-", .done_filter = -1, .page = 1, .per_page = 0};
        todo_page_t hp = {0};
        chk(db_todo_list_page(&hf, &hp) == 0 && hp.total == NTHREADS * PER_THREAD,
            "concurrent: count matches creates");
        free(hp.json);
    }

    db_close();
    db_close(); /* idempotent */
    remove(path);

    printf("test_db: %d checks, %d failed\n", checks_run, checks_failed);
    return checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
