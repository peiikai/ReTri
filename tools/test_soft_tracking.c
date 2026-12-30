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
// 5. A query comes while a write waits for its page to open: the write hasn't landed, so what is read after that query is
//    old, and the next query must report the page (the mark was gone: the vertex cache kept old data).
// 6. A query protects the destination again right before a file read (plat_pread): the read goes on, whole; a file's end
//    stays a short count and a bad file an error.
// 7. Writers on a few pages and a thread querying them, for a while: every fault is ours, every write lands.
// 8. The same in short rounds, copying only the pages reported: after each round the copy is whole. A thread reads a file
//    into two of the pages meanwhile.
#define _GNU_SOURCE
#include <sys/mman.h>
#include <sched.h>
#include <stdatomic.h>
#include <unistd.h>
static _Atomic int g_block_open;  // (1: the next page to open waits in its mprotect, 2: one waits there, 0: go on)
static int g_fail_single, g_fail_ro;  // (the kernel's mapping limit, made up: single pages can't be opened, none protected)
static int test_mprotect(void *a, size_t n, int prot) {
    if ((prot & PROT_WRITE) ? g_fail_single && n == 4096 : g_fail_ro) return -1;
    int one = 1;
    if ((prot & PROT_WRITE) && atomic_compare_exchange_strong(&g_block_open, &one, 2))
        while (atomic_load(&g_block_open)) sched_yield();
    return mprotect(a, n, prot);
}
static void (*g_before_pread)(void);
static ssize_t test_pread(int fd, void *b, size_t n, off_t off) {
    if (g_before_pread) g_before_pread();
    return pread(fd, b, n, off);
}
#define mprotect test_mprotect
#define pread test_pread
#include "../runtime/platform/soft_tracking.h"
#undef mprotect
#undef pread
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

static void *write_page5(void *unused) {
    (void)unused;
    g_mem[5 * SOFT_PAGE / 4] = 0x371;
    return NULL;
}

static void queried_while_opening(void) {
    uint64_t lo = (uint64_t)(uintptr_t)g_mem, pages[NPAGES];
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);  // (all protected, no marks)
    atomic_store(&g_block_open, 1);
    pthread_t t;
    pthread_create(&t, NULL, write_page5, NULL);
    while (atomic_load(&g_block_open) != 2) sched_yield();  // (the writer is in the handler)
    soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    assert(g_mem[5 * SOFT_PAGE / 4] != 0x371);  // (what a copy made now would hold)
    atomic_store(&g_block_open, 0);
    pthread_join(t, NULL);
    assert(g_mem[5 * SOFT_PAGE / 4] == 0x371);
    int n = soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    if (n != 1 || pages[0] != lo + 5 * SOFT_PAGE) { fprintf(stderr, "FAIL: a write that waited during a query is never reported\n"); _exit(1); }
    assert(soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES) == 0);
    printf("ok: a query while a write waited for its page to open\n");
}

static int g_file, g_protects_left;
static void protect_again(void) {
    uint64_t pages[NPAGES];
    if (g_protects_left > 0) g_protects_left--, soft_written_pages((uint64_t)(uintptr_t)g_mem, NPAGES * SOFT_PAGE, pages, NPAGES);
}

static void file_read(void) {
    uint64_t lo = (uint64_t)(uintptr_t)g_mem, pages[NPAGES];
    static uint32_t want[4 * SOFT_PAGE / 4];
    char name[1024];
    snprintf(name, sizeof name, "%s/soft-tracking-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    g_file = mkstemp(name);
    assert(g_file >= 0);
    unlink(name);
    for (uint32_t i = 0; i < sizeof want / 4; i++) want[i] = i * 2654435761u + 1;
    assert(write(g_file, want, sizeof want) == (ssize_t)sizeof want);
    g_before_pread = protect_again;
    for (int k = 1; k <= 8; k++) {  // (k tries in a row meet protected pages)
        memset((void *)(uintptr_t)lo, 0, NPAGES * SOFT_PAGE);
        g_protects_left = k;
        if (plat_pread(g_file, (void *)(uintptr_t)(lo + 100), sizeof want, 0) != (ssize_t)sizeof want ||
            memcmp((void *)(uintptr_t)(lo + 100), want, sizeof want)) {
            fprintf(stderr, "FAIL: a file read into pages protected again is cut short\n");
            _exit(1);
        }
        int n = soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
        assert(n >= 5 && pages[0] == lo && pages[4] == lo + 4 * SOFT_PAGE);  // (all it wrote is reported)
    }
    g_protects_left = 1;
    assert(plat_pread(g_file, (void *)(uintptr_t)lo, 2 * SOFT_PAGE, 3 * SOFT_PAGE) == (ssize_t)SOFT_PAGE);  // (the file's end)
    assert(plat_pread(g_file, (void *)(uintptr_t)lo, SOFT_PAGE, 9 * SOFT_PAGE) == 0);
    assert(plat_pread(-1, (void *)(uintptr_t)lo, SOFT_PAGE, 0) == -1 && errno == EBADF);
    assert(plat_pread(g_file, (void *)8, SOFT_PAGE, 0) == -1 && errno == EFAULT);  // (nowhere to read to: not for good)
    assert(!atomic_load(&g_soft_hold));
    g_before_pread = NULL;
    printf("ok: file reads into pages protected again\n");
}

static _Atomic int g_round, g_ready;
static void *round_writer(void *arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    for (int r = 1;; r++) {
        while (atomic_load(&g_round) < r) sched_yield();
        if (atomic_load(&g_stop)) return NULL;
        if (id == 7) assert(plat_pread(g_file, (void *)(uintptr_t)&g_mem[4 * SOFT_PAGE / 4], 2 * SOFT_PAGE, (r & 1) * SOFT_PAGE) == 2 * (ssize_t)SOFT_PAGE);
        else for (uint32_t k = 0; k < 6; k++) g_mem[(k % 3) * (SOFT_PAGE / 4) + id] = (uint32_t)r * 8 + k;
        atomic_fetch_add(&g_ready, 1);
    }
}

static void copy_reported(uint8_t *copy) {
    uint64_t lo = (uint64_t)(uintptr_t)g_mem, pages[NPAGES];
    int n = soft_written_pages(lo, NPAGES * SOFT_PAGE, pages, NPAGES);
    for (int i = 0; i < n; i++) memcpy(copy + (pages[i] - lo), (void *)(uintptr_t)pages[i], SOFT_PAGE);
}

static void copies_whole(void) {
    enum { WRITERS = 7 };
    static uint8_t copy[NPAGES * SOFT_PAGE];
    pthread_t t[WRITERS];
    copy_reported(copy);
    memcpy(copy, (void *)(uintptr_t)g_mem, sizeof copy);
    atomic_store(&g_stop, 0);
    for (int i = 0; i < WRITERS; i++) pthread_create(&t[i], NULL, round_writer, (void *)(uintptr_t)(i + 1));
    uint64_t end = plat_now_ns() + 4000000000ull;
    int rounds = 0, bad = 0;
    while (plat_now_ns() < end) {
        atomic_store(&g_ready, 0);
        atomic_fetch_add(&g_round, 1);
        while (atomic_load(&g_ready) < WRITERS) copy_reported(copy);
        copy_reported(copy);
        rounds++;
        if (memcmp(copy, (void *)(uintptr_t)g_mem, sizeof copy)) bad++, memcpy(copy, (void *)(uintptr_t)g_mem, sizeof copy);
    }
    atomic_store(&g_stop, 1);
    atomic_fetch_add(&g_round, 1);
    for (int i = 0; i < WRITERS; i++) pthread_join(t[i], NULL);
    if (bad) { fprintf(stderr, "FAIL: %d of %d rounds left old data in the copy\n", bad, rounds); _exit(1); }
    printf("ok: a copy of the reported pages alone stays whole (%d rounds)\n", rounds);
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
    int only = getenv("ONLY") ? atoi(getenv("ONLY")) : 0;  // (one of the steps below: 5 to 8)
    if (!only || only == 5) queried_while_opening();
    if (!only || only == 6 || only == 8) file_read();
    if (!only || only == 7) stress();
    if (!only || only == 8) copies_whole();
    return 0;
}
