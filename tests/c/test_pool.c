/* The thread pool: calls from several threads with parts inside of parts, and how many threads it makes
 * and wakes. */
#include "internal.h"

#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/resource.h>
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

/* A call of brw_parallel: the threads that work for it at this moment, with all of its parts. */
typedef struct {
    atomic_int busy;
    int most;
} call;

typedef struct {
    call *c;
    int depth;
    uint32_t seed;
    atomic_int done[20];
    atomic_bool used[16];      /* numbers of workers that are in a task */
} level;

static void enter(call *c) { CHECK(atomic_fetch_add(&c->busy, 1) < c->most, "more than %d threads", c->most); }
static void leave(call *c) { atomic_fetch_sub(&c->busy, 1); }

static void run_level(call *c, int depth, uint32_t seed, bool nested);

static void random_task(void *ctx, size_t task, int worker)
{
    level *l = ctx;
    uint32_t h = (uint32_t)brw_mix(l->seed * UINT64_C(1000003) + task);
    enter(l->c);
    CHECK(worker >= 0 && worker < l->c->most && !atomic_exchange(&l->used[worker], true), "worker %d of %d", worker, l->c->most);
    atomic_fetch_add(&l->done[task], 1);
    if (h % 8 == 0) for (volatile uint32_t i = 0; i < (h >> 8) % 20000; i++) {}
    if (h % 8 == 1) sched_yield();
    if (h % 8 == 2) usleep((h >> 8) % 200);
    leave(l->c);
    if (l->depth > 0 && h % 3 != 0) run_level(l->c, l->depth - 1, h, true);
    atomic_store(&l->used[worker], false);
}

static void run_level(call *c, int depth, uint32_t seed, bool nested)
{
    level l = { .c = c, .depth = depth, .seed = seed };
    size_t n = brw_mix(seed + 77) % (depth ? 6 : 12) + (nested ? 0 : 8);
    if (nested) brw_share(n, random_task, &l);
    else brw_parallel(c->most, n, random_task, &l);
    for (size_t i = 0; i < 20; i++) CHECK(atomic_load(&l.done[i]) == (i < n), "task %zu of %zu ran %d times", i, n, atomic_load(&l.done[i]));
}

static int rounds = 300;       /* the first argument of the program */

static void *caller(void *seed)
{
    static const int MOST[] = { 1, 2, 3, 4, 8, 16 };
    for (int i = 0; i < rounds; i++) {
        uint32_t h = (uint32_t)brw_mix((uintptr_t)seed * 1000000 + (uintptr_t)i);
        call c = { .most = MOST[h % 6] };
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

int main(int argc, char **argv)
{
    if (argc > 1) rounds = atoi(argv[1]);
    test_few_threads();        /* first: the pool never gets smaller */
    test_random();
    printf("%d failures\n", atomic_load(&failures));
    return atomic_load(&failures) != 0;
}
