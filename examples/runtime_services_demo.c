/* runtime_services_demo.c -- exercises the portable OS services in
 * stride_runtime.h (v1.17): arena allocator, atomics, locks, thread
 * pool, filesystem helpers, dynamic loading, TCP/UDP loopback
 * networking, and JSON parse/dump. No display needed.
 *
 * Build: gcc -O2 -std=c11 -I runtime examples/runtime_services_demo.c \
 *          -o runtime_services_demo -lm -pthread -lX11
 * With a shared library path as argv[1] it also verifies dynamic
 * loading (e.g. a --shared build of examples/ffi.stride's helper):
 *   gcc -shared -fPIC examples/ffi_helper.c -o /tmp/libffi.so
 *   ./runtime_services_demo /tmp/libffi.so
 */
#include "stride_runtime.h"  /* first: it sets feature-test macros */
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, name) do { \
    if (cond) printf("  [ok] %s\n", name); \
    else { printf("  [FAIL] %s\n", name); failures++; } \
} while (0)

typedef struct { StrideAtomicI64 *counter; StrideMutex *mu; long *guarded; int n; } CounterTask;
static void counter_task(void *arg) {
    CounterTask *t = (CounterTask *)arg;
    for (int i = 0; i < t->n; i++) {
        stride_atomic_fetch_add_i64(t->counter, 1);
        stride_mutex_lock(t->mu);
        (*t->guarded)++;
        stride_mutex_unlock(t->mu);
    }
}
typedef struct { int id; } NoopTask;
static void noop_task(void *arg) { (void)arg; }

int main(int argc, char **argv) {
    /* arena */
    StrideArena arena;
    CHECK(stride_arena_init(&arena, 4096), "arena init");
    char *s1 = stride_arena_strdup(&arena, "blockhaven");
    int *aligned = (int *)stride_arena_alloc(&arena, sizeof(int) * 4, 64);
    CHECK(s1 && strcmp(s1, "blockhaven") == 0, "arena strdup");
    CHECK(aligned && ((uintptr_t)aligned % 64) == 0, "arena 64-byte aligned alloc");
    CHECK(stride_arena_used(&arena) > 0 && stride_arena_used(&arena) <= 4096,
          "arena used tracking");
    stride_arena_reset(&arena);
    CHECK(stride_arena_used(&arena) == 0 &&
          stride_arena_alloc(&arena, 8, 8) != NULL, "arena reset + reuse");
    stride_arena_free(&arena);

    /* atomics + mutex + thread pool */
    StrideAtomicI64 counter;
    stride_atomic_init_i64(&counter, 0);
    StrideMutex mu;
    stride_mutex_init(&mu);
    long guarded = 0;
    StridePool *pool = stride_pool_create(4);
    CHECK(pool != NULL, "pool create");
    CounterTask tasks[8];
    for (int i = 0; i < 8; i++) {
        tasks[i].counter = &counter;
        tasks[i].mu = &mu;
        tasks[i].guarded = &guarded;
        tasks[i].n = 250;
        CHECK(stride_pool_submit(pool, counter_task, &tasks[i]) >= 1, "pool submit");
    }
    stride_pool_wait(pool);
    CHECK(stride_atomic_load_i64(&counter) == 2000, "atomics: 8x250 fetch_add == 2000");
    CHECK(guarded == 2000, "mutex-guarded counter == 2000");
    stride_pool_destroy(pool);
    stride_mutex_destroy(&mu);
    /* CAS smoke */
    long long expected = 2000;
    CHECK(stride_atomic_cas_i64(&counter, &expected, 2001) &&
          stride_atomic_load_i64(&counter) == 2001, "atomic CAS");

    /* rwlock smoke */
    StrideRWLock rw;
    stride_rwlock_init(&rw);
    stride_rwlock_wrlock(&rw);
    int shared = 41;
    stride_rwlock_unlock(&rw);
    int reads_ok = 1;
    for (int i = 0; i < 10; i++) {
        stride_rwlock_rdlock(&rw);
        if (shared != 41) reads_ok = 0;
        stride_rwlock_unlock(&rw);
    }
    CHECK(reads_ok, "rwlock write-then-read x10");
    stride_rwlock_destroy(&rw);

    /* sleep sanity (should not hang; >= ~15ms for a 20ms sleep) */
    double t0 = stride_now_seconds();
    stride_sleep_ms(20);
    CHECK(stride_now_seconds() - t0 >= 0.015, "sleep_ms(20) actually sleeps");

    /* JSON parse */
    const char *cfg =
        "{\"name\":\"haven\",\"version\":3,\"gravity\":-9.8,"
        "\"flags\":[true,false],\"nested\":{\"spawn\":[1,2,3],"
        "\"label\":\"a\\n\\u00e9b\"},\"empty\":null}";
    StrideJson *j = stride_json_parse(cfg);
    CHECK(j != NULL, "json parse");
    if (j) {
        CHECK(strcmp(stride_json_as_str(stride_json_obj_get(j, "name"), "?"), "haven") == 0,
              "json string field");
        CHECK(stride_json_as_num(stride_json_obj_get(j, "version"), 0) == 3, "json num field");
        CHECK(stride_json_as_num(stride_json_obj_get(j, "gravity"), 0) == -9.8, "json negative num");
        StrideJson *flags = stride_json_obj_get(j, "flags");
        CHECK(flags && stride_json_len(flags) == 2 &&
              stride_json_as_bool(stride_json_at(flags, 0), 0) == 1 &&
              stride_json_as_bool(stride_json_at(flags, 1), 1) == 0, "json bool array");
        StrideJson *nested = stride_json_obj_get(j, "nested");
        StrideJson *spawn = nested ? stride_json_obj_get(nested, "spawn") : NULL;
        CHECK(spawn && stride_json_len(spawn) == 3 &&
              stride_json_as_num(stride_json_at(spawn, 2), 0) == 3, "json nested array");
        const char *label = nested ? stride_json_as_str(stride_json_obj_get(nested, "label"), "?") : "?";
        CHECK(strcmp(label, "a\n\xc3\xa9" "b") == 0, "json escapes + \\u00e9 -> UTF-8");
        CHECK(stride_json_obj_get(j, "empty") &&
              stride_json_obj_get(j, "empty")->type == STRIDE_JSON_NULL, "json null");
        CHECK(stride_json_parse("{\"a\":}") == NULL, "json rejects malformed input");
        CHECK(stride_json_parse("[1,2") == NULL, "json rejects truncated input");
        stride_json_free(j);
    }
    /* JSON build + dump + reparse round-trip */
    StrideJson *out = stride_json_new_obj();
    stride_json_obj_set(out, "title", stride_json_new_str("Blockhaven \"quoted\""));
    stride_json_obj_set(out, "count", stride_json_new_num(42.5));
    StrideJson *arr = stride_json_new_arr();
    stride_json_arr_push(arr, stride_json_new_num(1));
    stride_json_arr_push(arr, stride_json_new_str("two"));
    stride_json_arr_push(arr, stride_json_new_bool(1));
    stride_json_obj_set(out, "items", arr);
    char dump[512];
    size_t need = stride_json_dump(out, dump, sizeof dump);
    CHECK(need < sizeof dump && strstr(dump, "\"count\":42.5") != NULL, "json dump compact");
    StrideJson *back = stride_json_parse(dump);
    CHECK(back && stride_json_as_num(stride_json_obj_get(back, "count"), 0) == 42.5 &&
          strcmp(stride_json_as_str(stride_json_obj_get(back, "title"), "?"),
                 "Blockhaven \"quoted\"") == 0, "json dump/reparse round-trip");
    stride_json_free(back);
    stride_json_free(out);

    /* filesystem */
    CHECK(stride_mkdir_p("stride_svc_tmp/sub"), "mkdir_p creates nested dirs");
    CHECK(stride_is_dir("stride_svc_tmp/sub"), "is_dir on created path");
    FILE *f = fopen("stride_svc_tmp/sub/hello.txt", "wb");
    CHECK(f != NULL, "create test file");
    if (f) { fputs("hello", f); fclose(f); }
    CHECK(stride_path_exists("stride_svc_tmp/sub/hello.txt"), "path_exists");
    char **names = NULL;
    size_t nnames = 0;
    int listed = stride_list_dir("stride_svc_tmp/sub", &names, &nnames);
    int found_hello = 0;
    for (size_t i = 0; i < nnames; i++)
        if (strcmp(names[i], "hello.txt") == 0) found_hello = 1;
    CHECK(listed && found_hello, "list_dir finds created file");
    stride_free_str_list(names, nnames);
    CHECK(stride_rename_file("stride_svc_tmp/sub/hello.txt",
                             "stride_svc_tmp/sub/world.txt"), "rename_file");
    CHECK(stride_remove_file("stride_svc_tmp/sub/world.txt"), "remove_file");
    remove("stride_svc_tmp/sub");
    remove("stride_svc_tmp");

    /* dynamic loading (optional argv[1]) */
    if (argc > 1) {
        StrideLibHandle lib = stride_lib_open(argv[1]);
        CHECK(lib != NULL, "lib_open");
        if (lib) {
            float (*dbl)(float) = (float (*)(float))stride_lib_sym(lib, "dbl");
            CHECK(dbl != NULL && dbl(21.0f) == 42.0f, "lib_sym dbl(21)==42");
            CHECK(stride_lib_close(lib), "lib_close");
        }
    } else {
        printf("  [skip] dll test (no argv[1] library path)\n");
    }

    /* hostname resolution (POSIX: numeric quad or gethostbyname) */
    {
        StrideSockAddr la;
        CHECK(stride_sock_resolve("localhost", 9, SOCK_DGRAM, &la) && la.port == 9,
              "resolve hostname localhost");
        CHECK(stride_sock_resolve("127.0.0.1", 9, SOCK_DGRAM, &la) && la.port == 9,
              "resolve numeric 127.0.0.1");
        CHECK(!stride_sock_resolve("no.such.host.invalid", 9, SOCK_DGRAM, &la),
              "resolve unknown host fails cleanly");
    }

    /* TCP loopback: listen on an ephemeral port, connect, ping/pong */
    StrideSocket listener = stride_tcp_listen("127.0.0.1", 0);
    CHECK(listener >= 0, "tcp listen (ephemeral)");
    int port = stride_sock_local_port(listener);
    CHECK(port > 0, "tcp local ephemeral port known");
    StrideSocket client = stride_tcp_connect("127.0.0.1", port);
    CHECK(client >= 0, "tcp connect loopback");
    StrideSocket server = stride_tcp_accept(listener, NULL);
    CHECK(server >= 0, "tcp accept loopback");
    if (client >= 0 && server >= 0) {
        CHECK(stride_sock_send_all(client, "ping", 4) == 4, "tcp send_all");
        char buf[8] = {0};
        CHECK(stride_sock_recv_exact(server, buf, 4) == 4 &&
              memcmp(buf, "ping", 4) == 0, "tcp recv_exact");
        CHECK(stride_sock_set_blocking(client, 0) == 1, "set nonblocking");
        CHECK(stride_sock_send_all(server, "pong!", 5) == 5, "tcp reply");
        /* nonblocking client: poll until readable, then recv */
        int ready = 0;
        for (int i = 0; i < 100 && !ready; i++) {
            int pr = stride_sock_poll_read(client, 10);
            if (pr == 1) ready = 1;
            else if (pr < 0) break;
        }
        CHECK(ready, "poll_read observes reply");
        stride_sock_set_blocking(client, 1);
        CHECK(stride_sock_recv_exact(client, buf, 5) == 5 &&
              memcmp(buf, "pong!", 5) == 0, "recv_exact after poll completes payload");
    }
    stride_sock_close(client);
    stride_sock_close(server);
    stride_sock_close(listener);

    /* UDP loopback */
    StrideSocket rx = stride_udp_open("127.0.0.1", 0);
    StrideSocket tx = stride_udp_open("127.0.0.1", 0);
    CHECK(rx >= 0 && tx >= 0, "udp open ephemeral x2");
    int rxport = stride_sock_local_port(rx);
    StrideSockAddr dst;
    CHECK(rxport > 0 && stride_sock_resolve("127.0.0.1", rxport, SOCK_DGRAM, &dst),
          "udp resolve target");
    if (tx >= 0 && rx >= 0) {
        CHECK(stride_udp_send(tx, &dst, "udp!", 4) == 4, "udp send");
        CHECK(stride_sock_poll_read(rx, 1000) == 1, "udp poll readable");
        StrideSockAddr src;
        char ubuf[16] = {0};
        int n = stride_udp_recv(rx, &src, ubuf, sizeof ubuf);
        CHECK(n == 4 && memcmp(ubuf, "udp!", 4) == 0, "udp recv payload");
        CHECK(src.port == stride_sock_local_port(tx), "udp sender port reported");
    }
    stride_sock_close(tx);
    stride_sock_close(rx);

#if defined(STRIDE_HAVE_ZLIB)
    /* zlib compression round-trip (build with -DSTRIDE_HAVE_ZLIB -lz) */
    {
        static unsigned char raw[100000];
        unsigned int st = 12345;
        for (size_t i = 0; i < sizeof raw; i++) {
            st = st * 1664525u + 1013904223u;
            raw[i] = (unsigned char)((st >> 24) & 0x3f);
        }
        unsigned char *comp = NULL, *back = NULL;
        size_t cn = 0, bn = 0;
        CHECK(stride_zlib_compress(raw, sizeof raw, &comp, &cn), "zlib compress 100KB");
        CHECK(comp && cn < sizeof raw, "zlib compress shrinks compressible data");
        CHECK(comp && stride_zlib_decompress(comp, cn, &back, &bn) &&
              bn == sizeof raw && memcmp(back, raw, sizeof raw) == 0,
              "zlib decompress round-trip identical");
        CHECK(comp && stride_zlib_decompress(comp, cn / 2, &back, &bn) == 0,
              "zlib truncated input rejected");
        free(comp);
        free(back);
    }
#endif

    printf("runtime_services_demo: %s (%d failures)\n",
           failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
