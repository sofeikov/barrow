/* The thread pool: calls from several threads with parts inside of parts, and how many threads it makes
 * and wakes. */
#include "internal.h"

#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

static atomic_int failures;

#define CHECK(cond, ...) do { \
        if (!(cond) && atomic_fetch_add(&failures, 1) < 20) { printf("%s:%d: %s: ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

/* ---- how many threads ---- */

static int threads_now(void)
{
    int n = 0;
#if defined(__APPLE__)
    thread_act_array_t list;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count) == KERN_SUCCESS) vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof *list);
    n = (int)count;
#else
    DIR *d = opendir("/proc/self/task");
    for (struct dirent *e; d && (e = readdir(d));) n += e->d_name[0] != '.';
    if (d) closedir(d);
#endif
    return n;
}

static void short_task(void *ctx, size_t task, int worker) { for (volatile int i = 0; i < 20000; i++) {} }
static void parts_task(void *ctx, size_t task, int worker) { brw_share(40, short_task, NULL); }

static long switches(void)
{
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return r.ru_nvcsw + r.ru_nivcsw;
}

/* A thread that has nothing to do costs time, when it is made and each time it is woken. */
static void test_few_threads(void)
{
    enum { JOBS = 500 };
    int before = threads_now();
    brw_parallel(16, 3, short_task, NULL);
    int few = threads_now() - before;
    brw_parallel(16, 2, parts_task, NULL);
    int many = threads_now() - before;
    /* ThreadSanitizer adds one of its own. */
    CHECK(few == 2 || few == 3, "%d more threads for 3 tasks", few);
    CHECK(many == 15 || many == 16, "%d more threads for 2 tasks with many parts", many);
    long count = switches();
    for (int i = 0; i < JOBS; i++) brw_parallel(16, 2, short_task, NULL);
    count = switches() - count;
    CHECK(count < 8 * JOBS, "%.1f switches between threads for each job with 2 tasks", (double)count / JOBS);
}

/* ---- calls and parts at random ---- */

/* A call of brw_parallel. */
typedef struct call call;
struct call {
    call *outer;                   /* the one that it is nested in, or NULL */
    int ask, most;                 /* how many threads it asks for, and may use */
    atomic_int busy;               /* those that work for it now, for its parts and for calls nested in it */
    atomic_uintptr_t holder[16];   /* the thread that has each number */
};

/* Tasks or parts that are made at once. */
typedef struct {
    call *c;
    int depth;
    uint32_t seed;
    atomic_int done[20];
} level;

static void enter(call *c) { for (; c; c = c->outer) CHECK(atomic_fetch_add(&c->busy, 1) < c->most, "more than %d threads", c->most); }
static void leave(call *c) { for (; c; c = c->outer) atomic_fetch_sub(&c->busy, 1); }

static void run_level(call *c, int depth, uint32_t seed, bool nested);

static void random_task(void *ctx, size_t task, int worker)
{
    level *l = ctx;
    call *c = l->c;
    uint32_t h = (uint32_t)brw_mix(l->seed * UINT64_C(1000003) + task);
    uintptr_t me = (uintptr_t)pthread_self();
    CHECK(worker >= 0 && worker < c->most, "worker %d of %d", worker, c->most);
    /* A thread keeps its number while it waits for parts of its task. */
    uintptr_t was = atomic_exchange(&c->holder[worker % 16], me);
    CHECK(was == 0 || was == me, "two threads with the number %d", worker);
    atomic_fetch_add(&l->done[task], 1);
    enter(c);
    if (h % 8 == 0) for (volatile uint32_t i = 0; i < (h >> 8) % 20000; i++) {}
    if (h % 8 == 1) sched_yield();
    if (h % 8 == 2) usleep((h >> 8) % 200);
    leave(c);
    if (l->depth > 0 && h % 3 != 0) run_level(c, l->depth - 1, h, true);
    if (l->depth > 0 && h % 5 == 0) {
        call in = { .outer = c, .ask = 8, .most = brw_min(8, c->most) };
        run_level(&in, l->depth - 1, h, false);
    }
    atomic_store(&c->holder[worker % 16], was);
}

/* A call with one task runs without a job, and its parts and nested calls may use all threads it has. */
static void run_level(call *c, int depth, uint32_t seed, bool nested)
{
    level l = { .c = c, .depth = depth, .seed = seed };
    uint64_t h = brw_mix(seed + 77);
    size_t n = nested ? h % (depth ? 6 : 12) : h % 3 == 0 ? 1 : 8 + h % 6;
    if (!nested) brw_parallel(c->ask, n, random_task, &l);
    else if (seed % 2) brw_share(n, random_task, &l);
    else brw_share_late(n, seed % 4 == 0, random_task, &l);
    for (size_t i = 0; i < 20; i++) CHECK(atomic_load(&l.done[i]) == (i < n), "task %zu of %zu ran %d times", i, n, atomic_load(&l.done[i]));
}

static int rounds = 300;       /* the first argument of the program */

static void *caller(void *seed)
{
    static const int MOST[] = { 1, 2, 3, 4, 8, 16 };
    for (int i = 0; i < rounds; i++) {
        uint32_t h = (uint32_t)brw_mix((uintptr_t)seed * 1000000 + (uintptr_t)i);
        call c = { .ask = MOST[h % 6], .most = MOST[h % 6] };
        run_level(&c, 2, h, false);
        CHECK(atomic_load(&c.busy) == 0, "threads that did not leave");
    }
    return NULL;
}

static void test_random(void)
{
    pthread_t t[6];
    for (uintptr_t i = 0; i < 6; i++) CHECK(pthread_create(&t[i], NULL, caller, (void *)(i + 1)) == 0, "a thread");
    for (int i = 0; i < 6; i++) pthread_join(t[i], NULL);
}

/* ---- who helps ---- */

typedef struct {
    int tasks;
    atomic_bool begun;
    atomic_uintptr_t owner;        /* the thread that has the last task */
    atomic_int by[2];              /* parts that it did, and that others did */
} help;

static void slow_part(void *ctx, size_t part, int worker)
{
    help *h = ctx;
    atomic_fetch_add(&h->by[(uintptr_t)pthread_self() != atomic_load(&h->owner)], 1);
    usleep(200);
}

/* The last task has parts, twice, and counts those of the second time: who has helped can help again.
 * Another task ends before. */
static void help_task(void *ctx, size_t task, int worker)
{
    help *h = ctx;
    if (task + 1 < (size_t)h->tasks) { while (!atomic_load(&h->begun)) usleep(20); return; }
    atomic_store(&h->owner, (uintptr_t)pthread_self());
    atomic_store(&h->begun, true);
    brw_share(4, slow_part, h);
    atomic_store(&h->by[0], 0);
    atomic_store(&h->by[1], 0);
    brw_share(20, slow_part, h);
}

/* A thread of the pool helps with the only task of a call. With two tasks, the caller mostly takes the
 * first, and then helps the thread of the pool with the other. */
static void test_help(void)
{
    for (int tasks = 1; tasks <= 2; tasks++) {
        int alone = 0;              /* also happens when a thread gets no processor for so long */
        for (int i = 0; i < 40; i++) {
            help h = { .tasks = tasks };
            brw_parallel(2, (size_t)tasks, help_task, &h);
            CHECK(atomic_load(&h.by[0]) + atomic_load(&h.by[1]) == 20, "%d and %d parts", atomic_load(&h.by[0]), atomic_load(&h.by[1]));
            alone += !atomic_load(&h.by[0]) || !atomic_load(&h.by[1]);
        }
        CHECK(alone <= 20, "%d tasks: no help in %d of 40 calls", tasks, alone);
    }
}

/* ---- parts that need something made first ---- */

typedef struct {
    size_t parts, until;           /* the other thread comes when so many of them have begun */
    bool again, helped;            /* what is right */
    atomic_size_t begun;
    atomic_int threads;            /* that did a part */
    atomic_bool ready[2];          /* what each of them makes at its first part */
} making;

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static void part_with_start(void *ctx, size_t part, int worker)
{
    making *m = ctx;
    bool first = !atomic_exchange(&m->ready[worker], true);
    atomic_fetch_add(&m->begun, 1);
    atomic_fetch_add(&m->threads, first);
    for (uint64_t end = now_us() + (first ? 1000 : 20); now_us() < end;) {}
}

static void making_task(void *ctx, size_t task, int worker)
{
    making *m = ctx;
    if (task == 0) while (atomic_load(&m->begun) < m->until) usleep(20);
    else brw_share_late(m->parts, m->again, part_with_start, m);
}

/* The start takes as long as 50 parts. That is too long for 40 parts, or for the last 100 of 400. It does
 * not matter where nothing is made again. */
static void test_start(void)
{
    static const making CASES[] = { { .parts = 40, .again = true }, { .parts = 400, .until = 300, .again = true },
                                    { .parts = 2000, .again = true, .helped = true }, { .parts = 150, .helped = true } };
    for (int k = 0; k < 4; k++) {
        int good = 0;              /* a thread that has to wait for a processor measures wrong */
        for (int i = 0; i < 20; i++) {
            making m = CASES[k];
            brw_parallel(2, 2, making_task, &m);
            good += m.helped == (atomic_load(&m.threads) > 1);
        }
        CHECK(good >= 5, "case %d: %d of 20 calls had the right number of threads", k, good);
    }
}

/* ---- a fork while a job is open ---- */

static pid_t parent;
static atomic_int begun, strangers;    /* tasks of the parent: that wait, and that ran in the child */
static atomic_bool go_on;

static void wait_task(void *ctx, size_t task, int worker)
{
    if (getpid() != parent) { atomic_fetch_add(&strangers, 1); return; }
    atomic_fetch_add(&begun, 1);
    while (!atomic_load(&go_on)) usleep(100);
}
static void *wait_with(void *threads) { brw_parallel((int)(intptr_t)threads, 16, wait_task, NULL); return NULL; }
static void add_task(void *ctx, size_t task, int worker) { atomic_fetch_add((atomic_int *)ctx, 1); usleep(100); }

/* The first call keeps all threads of the pool, so that the second is still open at the fork. The child
 * does its own tasks only. */
static void test_fork(void)
{
    pthread_t t[2];
    parent = getpid();
    pthread_create(&t[0], NULL, wait_with, (void *)16);
    while (atomic_load(&begun) < 16) usleep(100);
    pthread_create(&t[1], NULL, wait_with, (void *)2);
    while (atomic_load(&begun) < 17) usleep(100);
    pid_t child = fork();
    if (child == 0) {
        atomic_int n = 0;
        for (int i = 0; i < 20; i++) brw_parallel(8, 20, add_task, &n);
        _exit(atomic_load(&n) != 400 ? 1 : atomic_load(&strangers) ? 2 : 0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child ended with status %#x%s", status, status == 2 << 8 ? ": it ran tasks of its parent" : "");
    atomic_store(&go_on, true);
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
}

int main(int argc, char **argv)
{
    if (argc > 1) rounds = atoi(argv[1]);
    test_few_threads();        /* first: the pool never gets smaller */
    test_help();
    test_start();
    test_fork();
    test_random();
    printf("%d failures\n", atomic_load(&failures));
    return atomic_load(&failures) != 0;
}
