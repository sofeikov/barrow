/* Reading zstd frames in places that are not friendly to threads: a child that was forked while other
 * threads were busy or used the library for the first time, and a process that has no key left for data
 * of its threads. */
#include "internal.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "open_writer.h"

enum { N = 40000, RG = 16384 };

static int failures;
static char PATH[600];         /* a file next to this program */
static uint64_t SUM;           /* what it holds */

#define CHECK(cond, ...) do { \
        if (!(cond)) { failures++; printf("%s:%d: %s: ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)
#define NEED(cond, ...) do { \
        if (!(cond)) { printf("%s:%d: %s: ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); exit(1); } \
    } while (0)

static uint64_t sum_of(const int32_t *off, const uint8_t *text, size_t n) { return brw_xxh64(text, (size_t)off[n], (uint64_t)off[n / 2]); }

/* One column of text in three row groups with some frames each. */
static void write_text(void)
{
    char *text = malloc(N * 100);
    int32_t *off = malloc((N + 1) * 4);
    NEED(text && off, "memory");
    off[0] = 0;
    for (size_t i = 0; i < N; i++) {
        size_t part = i % 777;
        off[i + 1] = off[i] + snprintf(text + off[i], 100, "%zu %016llx%016llx%016llx", i, (unsigned long long)brw_mix(part),
                                       (unsigned long long)brw_mix(part + 1000), (unsigned long long)brw_mix(part + 2000));
    }
    struct ArrowSchema type = { .format = "u", .name = "s" }, *types = &type, schema = { .format = "+s", .n_children = 1, .children = &types };
    brw_write_opts o = { .rg_rows = RG, .max_depth = -1, .disable = 1u << BRW_ENC_DICT | 1u << BRW_ENC_FSST, .text = BRW_TEXT_SMALL };
    brw_writer *w = open_writer(PATH, &schema, &o);
    NEED(w, "%s", brw_last_error());
    for (size_t at = 0; at < N; at += RG) {
        size_t n = brw_min(N - at, RG);
        int32_t *rel = malloc((n + 1) * 4);
        NEED(rel, "memory");
        for (size_t i = 0; i <= n; i++) rel[i] = off[at + i] - off[at];
        const void *buffers[] = { NULL, rel, text + off[at] }, *none = NULL;
        struct ArrowArray a = { .length = (int64_t)n, .n_buffers = 3, .buffers = buffers }, *kids = &a;
        struct ArrowArray batch = { .length = (int64_t)n, .n_buffers = 1, .buffers = &none, .n_children = 1, .children = &kids };
        NEED(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
        SUM += sum_of(rel, (const uint8_t *)text + off[at], n);
        free(rel);
    }
    NEED(brw_writer_close(w) == 0, "%s", brw_last_error());
    brw_file *f = brw_open(PATH, 0);
    char is[100];
    NEED(f && brw_describe(f, 0, 0, is, sizeof is) > 0 && strncmp(is, "zstd", 4) == 0, "%s", brw_last_error());
    brw_close(f);
    free(text);
    free(off);
}

/* Read everything. 0 when it is right. */
static int read_all(brw_file *shared, int threads)
{
    brw_file *f = shared ? shared : brw_open(PATH, 0);
    struct ArrowArrayStream st;
    struct ArrowArray a;
    uint64_t sum = 0;
    if (!f || brw_scan(f, NULL, -1, NULL, 0, BRW_STR_UTF8, threads, &st)) return 1;
    int bad;
    while (!(bad = st.get_next(&st, &a)) && a.release) {
        sum += sum_of(a.children[0]->buffers[1], a.children[0]->buffers[2], (size_t)a.length);
        a.release(&a);
    }
    st.release(&st);
    /* This way of reading decompresses into the chunk. */
    int64_t rows[3] = { 5, N / 2, N - 1 };
    struct ArrowSchema s;
    if (bad || sum != SUM || brw_take(f, NULL, -1, rows, 3, BRW_STR_VIEW, threads, &a, &s)) return 2;
    a.release(&a);
    s.release(&s);
    if (!shared) brw_close(f);
    return 0;
}

/* Wait for a child. */
static int result_of(pid_t child)
{
    int st;
    waitpid(child, &st, 0);
    return WIFSIGNALED(st) ? -WTERMSIG(st) : WEXITSTATUS(st);
}

/* Run one of the two below in a process of its own, in which nobody has used the library yet. */
static void test_alone(char *self, char *name)
{
    char sum[30];
    snprintf(sum, sizeof sum, "%llu", (unsigned long long)SUM);
    pid_t child = fork();
    if (child == 0) {
        execl(self, self, name, PATH, sum, NULL);
        _exit(99);
    }
    int st = result_of(child);
    CHECK(st == 0, "\"%s\" ended with %d", name, st);
}

static int no_keys(void)
{
    pthread_key_t k;
    while (pthread_key_create(&k, NULL) == 0) {}
    alarm(60);
    return read_all(NULL, 1) || read_all(NULL, 8);
}

static atomic_int here;
static atomic_bool met;

/* Two of these meet only when each has a thread. */
static void meet(void *ctx, size_t task, int worker)
{
    atomic_fetch_add(&here, 1);
    for (int i = 0; i < 5000 && atomic_load(&here) < 2; i++) usleep(1000);
    if (task == 0) atomic_store(&met, atomic_load(&here) == 2);
}

static atomic_bool was_read;
static void *read_first(void *unused)
{
    atomic_store(&was_read, read_all(NULL, 4) == 0);
    return unused;
}

/* fork calls this before it looks at what the library wants to do. The first use comes just then. */
static void in_fork(void)
{
    pthread_t t;
    NEED(pthread_create(&t, NULL, read_first, NULL) == 0, "a thread");
    pthread_detach(t);
    for (int i = 0; i < 3000 && !atomic_load(&was_read); i++) usleep(1000);
}

static int first_use(void)
{
    pthread_atfork(in_fork, NULL, NULL);
    pid_t child = fork();
    if (child == 0) {
        alarm(30);
        brw_parallel(2, 2, meet, NULL);
        _exit(atomic_load(&met) ? read_all(NULL, 8) : 3);
    }
    int st = result_of(child);
    return atomic_load(&was_read) ? st : 4;
}

/* The allocator of AddressSanitizer does not work in a child of a process with threads. */
#if defined(__SANITIZE_ADDRESS__)
#define WITH_FORK 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WITH_FORK 0
#endif
#endif
#ifndef WITH_FORK
#define WITH_FORK 1
#endif

static atomic_bool stop;
static brw_file *file;

static void *keep_reading(void *threads)
{
    while (!atomic_load(&stop)) NEED(read_all(NULL, *(int *)threads) == 0, "%s", brw_last_error());
    return NULL;
}

/* The first look at a column of a file has a lock, too, for a very short time. */
static void *keep_opening(void *unused)
{
    while (!atomic_load(&stop)) {
        brw_file *f = brw_open(PATH, 0);
        NEED(f && strcmp(brw_col_name(f, 0), "s") == 0, "%s", brw_last_error());
        brw_close(f);
    }
    return unused;
}

static void test_fork(int forks, void *(*busy)(void *))
{
    pthread_t t[4];
    int threads[4] = { 1, 1, 1, 4 }, hung = 0;
    NEED((file = brw_open(PATH, 0)), "%s", brw_last_error());
    atomic_store(&stop, false);
    for (int i = 0; i < 4; i++) NEED(pthread_create(&t[i], NULL, busy, &threads[i]) == 0, "a thread");
    for (int i = 0; i < forks && hung < 3; i++) {
        usleep((useconds_t)(300 + 41 * (i % 20)));
        pid_t child = fork();
        if (child == 0) {
            alarm(30);
            _exit(read_all(i % 2 ? file : NULL, i % 4 < 2 ? 1 : 8));
        }
        int st = result_of(child);
        hung += st == -SIGALRM;
        CHECK(st == 0, "child %d ended with %d", i, st);
    }
    atomic_store(&stop, true);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    CHECK(read_all(file, 8) == 0, "the parent: %s", brw_last_error());
    brw_close(file);
}

int main(int argc, char **argv)
{
    if (argc == 4) {
        snprintf(PATH, sizeof PATH, "%s", argv[2]);
        SUM = strtoull(argv[3], NULL, 10);
        return strcmp(argv[1], "no keys") == 0 ? no_keys() : first_use();
    }
    snprintf(PATH, sizeof PATH, "%s.%d.brw", argv[0], (int)getpid());
    write_text();
    test_alone(argv[0], "no keys");
    if (WITH_FORK) test_alone(argv[0], "first use");
    int forks = WITH_FORK ? argc > 1 ? atoi(argv[1]) : 100 : 0;
    test_fork(forks, keep_reading);
    test_fork(forks, keep_opening);
    unlink(PATH);
    printf("%d failures\n", failures);
    return failures != 0;
}
