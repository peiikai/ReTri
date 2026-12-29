// Exercise the soft page write tracking (runtime/platform/soft_tracking.h: mprotect + a fault handler), the Linux
// host's write tracking over the guest heap as driver memory (RADV, e.g. the Steam Deck). Needs 4K pages: Linux x86-64,
// or macOS as x86-64 under Rosetta (clang -arch x86_64).
//   clang -O2 -pthread tools/test_soft_tracking.c -o build/test-soft-tracking && build/test-soft-tracking
// 1. LAS Recomp #883: a write faults on a page another thread is opening; before it sees the page open, a query arms
//    it again. The write must open the page itself, not be taken for a real fault (the game crashed).
// 2. A write faults on a page that reads open yet is still protected: a query armed it, a write that had faulted on
//    its last arming opened it, then the query's protection landed. The write must open it again (it looped, faulting
//    for good, until a query came: the test's stress run hung in CI once its queries had stopped).
// 3. The pages are mapped anew while protected (plat_reset_guest: an in-place reboot): every page counts as written, and
//    later writes are seen again (armed pages were never protected again, so the vertex cache kept old data).
// 4. The kernel's limit of mappings: a page can't be opened alone (its write opens the whole run, and is not lost or
//    faulting for good), or can't be protected (a query keeps reporting it as written).
// 5. Writers on a few pages and a thread querying them, for a while: every fault is ours, every write lands.
#define _GNU_SOURCE
#include <sys/mman.h>
static int g_fail_single, g_fail_ro;  // (the kernel's mapping limit, made up: single pages can't be opened, none protected)
static int test_mprotect(void *a, size_t n, int prot) {
    if ((prot & PROT_WRITE) ? g_fail_single && n == 4096 : g_fail_ro) return -1;
    return mprotect(a, n, prot);
}
#define mprotect test_mprotect
#include "../runtime/platform/soft_tracking.h"
#undef mprotect
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#define NPAGES 8
static volatile uint32_t *g_mem;
static _Atomic int g_in_handler;

static void handler(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)ctx;
    atomic_store(&g_in_handler, 1);
    if (soft_fault((uint64_t)(uintptr_t)si->si_addr)) return;
    static const char msg[] = "FAIL: a write to a tracked page was taken for a real fault\n";
    write(2, msg, sizeof msg - 1);
    _exit(1);
}

static void *write_page0(void *unused) {
    (void)unused;
    g_mem[0] = 0x883;
    return NULL;
}

static void rearmed_while_opening(void) {
    uint64_t lo = (uint64_t)(uintptr_t)g_mem, pages[NPAGES];
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);  // (arms and protects every page)
    // Another thread has taken page 0 and is opening it: the page is still protected.
    atomic_store(&g_soft_state[0], SOFT_RELEASING);
    pthread_t t;
    pthread_create(&t, NULL, write_page0, NULL);
    while (!atomic_load(&g_in_handler)) sched_yield();
    usleep(50000);  // (the writer now waits for the page to open)
    // That thread opened it and a query armed it again (and protected it), all before the writer looked again.
    atomic_store(&g_soft_state[0], SOFT_ARMED);
    pthread_join(t, NULL);
    assert(g_mem[0] == 0x883);
    assert(atomic_load(&g_soft_state[0]) == SOFT_OPEN);
    int n = soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    assert(n == 1 && pages[0] == lo);
    printf("ok: a page armed again while a write waited for it to open\n");
}

static void *write_page1(void *unused) {
    (void)unused;
    g_mem[SOFT_PAGE / 4] = 0x151;
    return NULL;
}

static void open_but_protected(void) {
    uint64_t lo = (uint64_t)(uintptr_t)g_mem, pages[NPAGES];
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);  // (arms and protects every page)
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);  // (no marks left)
    atomic_store(&g_soft_state[1], SOFT_OPEN);  // (the race's end: open, its mark already taken, still protected)
    pthread_t t;
    pthread_create(&t, NULL, write_page1, NULL);
    uint64_t end = plat_now_ns() + 2000000000ull;
    while (g_mem[SOFT_PAGE / 4] != 0x151 && plat_now_ns() < end) sched_yield();
    if (g_mem[SOFT_PAGE / 4] != 0x151) {
        fprintf(stderr, "FAIL: a write to a page open yet protected faults for good\n");
        _exit(1);
    }
    pthread_join(t, NULL);
    int n = soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    assert(n == 1 && pages[0] == lo + SOFT_PAGE);  // (the write is reported)
    printf("ok: a page open yet still protected\n");
}

static void mapped_anew(void) {
    uint64_t lo = (uint64_t)(uintptr_t)g_mem, hi = lo + NPAGES * SOFT_PAGE, pages[NPAGES];
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);  // (arms and protects every page)
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);  // (no marks left)
    void *m = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    assert(m == (void *)(uintptr_t)lo);
    soft_reset(lo, hi);
    assert(soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES) == NPAGES);
    assert(soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES) == 0);
    g_mem[2 * SOFT_PAGE / 4] = 0x371;
    int n = soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    assert(n == 1 && pages[0] == lo + 2 * SOFT_PAGE);
    printf("ok: pages mapped anew while protected\n");
}

static void at_the_limit(void) {
    uint64_t lo = (uint64_t)(uintptr_t)g_mem, pages[NPAGES];
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);  // (all protected, no marks)
    g_fail_single = 1;
    alarm(5);  // (looping on the fault ends the test)
    g_mem[4 * SOFT_PAGE / 4] = 0x65530;
    alarm(0);
    g_fail_single = 0;
    assert(g_mem[4 * SOFT_PAGE / 4] == 0x65530);
    for (int i = 0; i < NPAGES; i++) assert(atomic_load(&g_soft_state[i]) == SOFT_OPEN);
    for (int i = 0; i < 3; i++) assert(soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES) == NPAGES);  // (stopped)
    atomic_store(&g_soft_stopped, 0);
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    soft_reset(lo, lo + NPAGES * SOFT_PAGE);
    mprotect((void *)(uintptr_t)lo, NPAGES * SOFT_PAGE, PROT_READ | PROT_WRITE);
    g_fail_ro = 1;
    for (int i = 0; i < 3; i++) {  // (never protected: a write is reported although it doesn't fault)
        g_mem[0] = (uint32_t)i;
        assert(soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES) == NPAGES);
    }
    g_fail_ro = 0;
    atomic_store(&g_soft_stopped, 0);  // (the game never starts it again; the pages' states are off: as mapped anew)
    soft_reset(lo, lo + NPAGES * SOFT_PAGE);
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    assert(soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES) == 0);  // (back to normal)
    g_mem[0] = 4;
    assert(soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES) == 1);
    printf("ok: the kernel's limit of mappings\n");
}

static _Atomic int g_stop;
static void *writer(void *arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg, i = 0;
    while (!atomic_load(&g_stop)) {
        uint32_t w = (i++ % 3) * (SOFT_PAGE / 4) + id;  // (pages 0-2, each writer its own word)
        g_mem[w] = i;
        assert(g_mem[w] == i);
    }
    return NULL;
}

static void stress(void) {
    enum { WRITERS = 8 };
    uint64_t lo = (uint64_t)(uintptr_t)g_mem, pages[NPAGES];
    pthread_t t[WRITERS];
    for (int i = 0; i < WRITERS; i++) pthread_create(&t[i], NULL, writer, (void *)(uintptr_t)(i + 1));
    uint64_t end = plat_now_ns() + 2000000000ull, queries = 0, written = 0;
    while (plat_now_ns() < end) {
        int n = soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
        assert(n >= 0 && n <= 3);
        written += (uint64_t)n, queries++;
    }
    atomic_store(&g_stop, 1);
    for (int i = 0; i < WRITERS; i++) pthread_join(t[i], NULL);
    assert(written > 0);
    printf("ok: %d writers and a querying thread for 2 s (%llu queries, %llu pages written)\n", WRITERS,
           (unsigned long long)queries, (unsigned long long)written);
}

int main(void) {
    if (sysconf(_SC_PAGESIZE) != SOFT_PAGE) {
        fprintf(stderr, "needs 4K pages (page size %ld)\n", sysconf(_SC_PAGESIZE));
        return 1;
    }
    void *m = mmap(NULL, NPAGES * SOFT_PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(m != MAP_FAILED);
    g_mem = m;
    struct sigaction sa = {0};
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);  // (macOS)
    plat_soft_write_tracking((uint64_t)(uintptr_t)m, (uint64_t)(uintptr_t)m + NPAGES * SOFT_PAGE);
    assert(g_soft_state);
    setvbuf(stdout, NULL, _IONBF, 0);  // (each step's line shows at once: CI showed none before its hang)
    rearmed_while_opening();
    open_but_protected();
    mapped_anew();
    at_the_limit();
    stress();
    return 0;
}
