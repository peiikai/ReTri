// Soft page write tracking for the Linux host layer (linux.c), on its own so tools/test_soft_tracking.c can run it
// (also on macOS: only mprotect and a fault handler). Included once, by linux.c.
#pragma once
#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

uint64_t plat_now_ns(void);  // (runtime/platform.h; not included: off Linux it stubs plat_os_write for the test)

// ---- soft page write tracking: mprotect + SIGSEGV, where the kernel's can't run (LARECOMP_SOFT_WRITE_TRACKING=0: off)
// The guest heap as driver memory (exec.c guest_heap_dmabuf: RADV) is no anonymous memory, so userfaultfd can't watch
// it; there a query instead protects the pages it covered read-only, and the CPU's first write to one faults:
// crash_handler (soft_fault) records the page and gives it its write access back. The GPU's own mapping of the memory
// is not the CPU's page table, so the GPU never notices. Only pages a query covered ever fault, and each at most once
// between two queries. The OS's own writes (file reads into the heap) would fail on a protected page instead of
// faulting: plat_os_write unprotects first.
// Page states: 0 never protected (not ours), 1 protected, 2 being given back, 3 writable again (was ours).
enum { SOFT_NONE, SOFT_ARMED, SOFT_RELEASING, SOFT_OPEN };
static _Atomic uint8_t *g_soft_state, *g_soft_written;  // one byte per 4K page of [g_soft_lo, g_soft_hi)
static uint64_t g_soft_lo, g_soft_hi;
static _Atomic uint64_t g_soft_faults, g_soft_queries, g_soft_protects;
#define SOFT_PAGE 4096ull
// Every separate run of protected pages is a mapping of its own to the kernel, which allows a process 65530 in all
// (vm.max_map_count): there a protection change that splits a mapping fails, and so do the driver's and malloc's own
// mappings. Past SOFT_MAX_RUNS runs (looked at every 5 s), or once protecting a page has failed, tracking stops: every
// page is opened again and queries report all they cover as written, always.
#define SOFT_MAX_RUNS 24000
static _Atomic int g_soft_stopped;
static _Atomic int g_soft_slow;  // (a lock: one thread at a time in soft_open_run)

void plat_soft_write_tracking(uint64_t lo, uint64_t hi) {
    const char *e = getenv("LARECOMP_SOFT_WRITE_TRACKING");
    if ((e && !atoi(e)) || g_soft_state) return;
    uint64_t n = (hi - lo) / SOFT_PAGE;
    g_soft_state = calloc(n, 1), g_soft_written = calloc(n, 1);  // (untouched parts of these cost nothing either)
    if (!g_soft_state || !g_soft_written) { free((void *)g_soft_state), free((void *)g_soft_written); g_soft_state = NULL; return; }
    g_soft_lo = lo, g_soft_hi = hi;
    fprintf(stderr, "[plat] soft page write tracking on (page protection) over %llx-%llx\n", (unsigned long long)lo,
            (unsigned long long)hi);
}

// Give page p its write access back and count it written (the fault handler and plat_os_write). False: not ours.
// An open page is taken too: it can still be protected. A query arms open pages and then protects them; a write that
// faulted on the page's last arming can open it between the two, and the query's protection lands after. Taking that
// as "open: the write retries" looped the write on its fault until some query armed the page again (for good when none
// did: the test's stress run hung in CI). Opening it again costs one more mprotect and marks it written: the safe side.
static void soft_open_run(uint64_t p);
static bool soft_release(uint64_t p) {
    for (;;) {
        uint8_t st = atomic_load(&g_soft_state[p]);
        if (st == SOFT_NONE) return false;  // (a real fault)
        if (st == SOFT_RELEASING) {
            // Another thread opens it: wait, then look again. If this thread is descheduled meanwhile, a query can arm
            // the page again before it sees it open; then it's armed (and protected) and this thread opens it. Taking
            // that for "not ours" crashed the game on a write the game was allowed to make (LAS Recomp #883: a Steam
            // Deck, RADV).
            while (atomic_load(&g_soft_state[p]) == SOFT_RELEASING) {}
            continue;
        }
        if (atomic_compare_exchange_strong(&g_soft_state[p], &st, SOFT_RELEASING)) {  // (armed or open)
            atomic_store(&g_soft_written[p], 1);  // (before the page opens: a query that sees it open sees it written)
            if (mprotect((void *)(uintptr_t)(g_soft_lo + p * SOFT_PAGE), SOFT_PAGE, PROT_READ | PROT_WRITE)) {
                // (no room to split the mapping: still protected, so the write would fault for good. Its whole run opens)
                atomic_store(&g_soft_stopped, 1);
                atomic_store(&g_soft_state[p], SOFT_ARMED);
                soft_open_run(p);
                if (atomic_load(&g_soft_state[p]) != SOFT_OPEN) continue;
                atomic_fetch_add(&g_soft_faults, 1);
                return true;
            }
            atomic_store(&g_soft_state[p], SOFT_OPEN);
            atomic_fetch_add(&g_soft_faults, 1);
            return true;
        }
    }
}

// Open page p together with every protected page around it, all counted written: a whole mapping changes, which needs no
// split and so works at the kernel's limit too. Also in the fault handler: only atomics and mprotect.
static void soft_open_run(uint64_t p) {
    const uint64_t n = (g_soft_hi - g_soft_lo) / SOFT_PAGE;
    while (atomic_exchange(&g_soft_slow, 1)) sched_yield();
    uint64_t a = p, b = p;  // [a, b): taken by this thread
    for (uint8_t st = SOFT_ARMED; b < n && atomic_compare_exchange_strong(&g_soft_state[b], &st, SOFT_RELEASING); b++, st = SOFT_ARMED)
        atomic_store(&g_soft_written[b], 1);
    if (b > p)
        for (uint8_t st = SOFT_ARMED; a > 0 && atomic_compare_exchange_strong(&g_soft_state[a - 1], &st, SOFT_RELEASING); a--, st = SOFT_ARMED)
            atomic_store(&g_soft_written[a - 1], 1);
    if (b > a) {
        int bad = mprotect((void *)(uintptr_t)(g_soft_lo + a * SOFT_PAGE), (b - a) * SOFT_PAGE, PROT_READ | PROT_WRITE);
        for (uint64_t i = a; i < b; i++) atomic_store(&g_soft_state[i], bad ? SOFT_ARMED : SOFT_OPEN);
    }
    atomic_store(&g_soft_slow, 0);
    // (failed: another thread was opening a page of the same run. The caller looks again)
}

// The pages of [lo, hi) were mapped anew (plat_reset_guest: an in-place reboot): writable, whatever was protected before.
// A page left as armed here would never be protected again, so its writes would go unseen. All count as written.
static void soft_reset(uint64_t lo, uint64_t hi) {
    if (!g_soft_state || hi <= g_soft_lo || lo >= g_soft_hi) return;
    if (lo < g_soft_lo) lo = g_soft_lo;
    if (hi > g_soft_hi) hi = g_soft_hi;
    for (uint64_t p = (lo - g_soft_lo) / SOFT_PAGE; p < (hi - g_soft_lo) / SOFT_PAGE; p++)
        if (atomic_load(&g_soft_state[p]) != SOFT_NONE) {
            atomic_store(&g_soft_written[p], 1);
            atomic_store(&g_soft_state[p], SOFT_OPEN);
        }
}

static bool soft_fault(uint64_t fa) {
    if (!g_soft_state || fa < g_soft_lo || fa >= g_soft_hi) return false;
    return soft_release((fa - g_soft_lo) / SOFT_PAGE);
}

void plat_os_write(uint64_t addr, uint64_t size) {
    if (!g_soft_state || !size || addr >= g_soft_hi || addr + size <= g_soft_lo) return;
    uint64_t a = addr < g_soft_lo ? g_soft_lo : addr, b = addr + size > g_soft_hi ? g_soft_hi : addr + size;
    for (uint64_t p = (a - g_soft_lo) / SOFT_PAGE; p <= (b - 1 - g_soft_lo) / SOFT_PAGE; p++)
        if (atomic_load(&g_soft_state[p]) == SOFT_ARMED) soft_release(p);
}

// The kernel driver about to pin [addr, addr+size) for writing (a host-pointer import: Mali's kbase pins with write
// access, which fails on a page soft tracking protected read-only - the whole import is refused). Queries stop
// protecting (they report every page they cover as written meanwhile: the safe side), the ones already running are
// waited out, and the range's protected pages are opened (counted written). plat_os_write_end: queries protect again.
// The whole range is made writable, not only the pages that read protected: one can read open or being opened and still
// be protected (soft_release).
static _Atomic int g_soft_hold, g_soft_inflight;
void plat_os_write_begin(uint64_t addr, uint64_t size) {
    if (!g_soft_state) return;
    atomic_fetch_add(&g_soft_hold, 1);
    while (atomic_load(&g_soft_inflight)) sched_yield();
    plat_os_write(addr, size);
    if (!size || addr >= g_soft_hi || addr + size <= g_soft_lo) return;
    uint64_t a = (addr < g_soft_lo ? g_soft_lo : addr) & ~(SOFT_PAGE - 1), b = addr + size > g_soft_hi ? g_soft_hi : addr + size;
    mprotect((void *)(uintptr_t)a, (b - a + SOFT_PAGE - 1) & ~(SOFT_PAGE - 1), PROT_READ | PROT_WRITE);
}
void plat_os_write_end(void) {
    if (g_soft_state) atomic_fetch_sub(&g_soft_hold, 1);
}

// A file read into guest memory. A query can protect a page again between plat_os_write and the read's end, for a range
// that shares the page: the read then stops there (a short count, or EFAULT). It goes on from where it stopped, and
// holds queries off once it got nowhere, so reads don't stop the tracking as a rule. Returns as pread; short: the file's end.
ssize_t plat_pread(int fd, void *buf, size_t n, off_t off) {
    size_t done = 0;
    bool hold = false;
    for (;;) {
        uint64_t at = (uint64_t)(uintptr_t)buf + done;
        if (hold) plat_os_write_begin(at, n - done);
        else plat_os_write(at, n - done);
        ssize_t r = pread(fd, (char *)buf + done, n - done, off + (off_t)done);
        int error = errno;
        if (hold) plat_os_write_end();
        if (r > 0) done += (size_t)r;
        if (r == 0 || done == n) return (ssize_t)done;
        if (r < 0 && error == EFAULT && !hold && g_soft_state) { hold = true; continue; }
        if (r < 0 && error != EINTR) { errno = error; return done ? (ssize_t)done : -1; }
        hold = false;
    }
}

// plat_written_pages over soft tracking: protect the range's open pages first, then take the written marks, so a write
// between the two is either already marked or faults after the protection. A mark is used up only on a page that reads
// protected after it was taken. Otherwise a write that faulted is still waiting for the page to open, or the page
// opened since: what the caller reads now may be from before that write, so the mark stays for the next query (which
// reports the page once more: the safe side). It was lost before, with every write up to the next query.
static int soft_written_pages_(uint64_t addr, uint64_t size, uint64_t *pages, int max);
static int soft_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max) {
    if (addr < g_soft_lo || addr + size > g_soft_hi || max <= 0) return -1;
    atomic_fetch_add(&g_soft_inflight, 1);
    int n;
    if (atomic_load(&g_soft_hold) || atomic_load(&g_soft_stopped)) {  // (an import is pinning pages, or tracking stopped: protect nothing, every page counts as written)
        // The marks stay set: the pages stay open meanwhile, so a CPU write to one now neither faults nor marks it; the
        // first query after the hold arms the page and must still report it (once more: the safe side).
        uint64_t first = (addr - g_soft_lo) / SOFT_PAGE, last = (addr + size - 1 - g_soft_lo) / SOFT_PAGE;
        n = 0;
        for (uint64_t p = first; p <= last && n < max; p++) { atomic_store(&g_soft_written[p], 1); pages[n++] = g_soft_lo + p * SOFT_PAGE; }
    } else n = soft_written_pages_(addr, size, pages, max);
    atomic_fetch_sub(&g_soft_inflight, 1);
    return n;
}
static int soft_written_pages_(uint64_t addr, uint64_t size, uint64_t *pages, int max) {
    uint64_t first = (addr - g_soft_lo) / SOFT_PAGE, last = (addr + size - 1 - g_soft_lo) / SOFT_PAGE;
    for (uint64_t p = first; p <= last;) {  // runs of pages not protected: one mprotect each
        uint64_t q = p;
        for (; q <= last; q++) {  // (exchanged, not stored: a write may be opening the page since it was looked at)
            uint8_t st = atomic_load(&g_soft_state[q]);
            if (st == SOFT_ARMED || st == SOFT_RELEASING || !atomic_compare_exchange_strong(&g_soft_state[q], &st, SOFT_ARMED)) break;
        }
        if (q == p) { p++; continue; }
        if (mprotect((void *)(uintptr_t)(g_soft_lo + p * SOFT_PAGE), (q - p) * SOFT_PAGE, PROT_READ)) {
            // (some of them may be protected, some not: writes to those would go unseen. Marked for good, below)
            atomic_store(&g_soft_stopped, 1);
            static int warned;
            if (warned++ < 5)
                fprintf(stderr, "[plat] soft tracking: mprotect %llx +%llu pages failed: %s\n",
                        (unsigned long long)(g_soft_lo + p * SOFT_PAGE), (unsigned long long)(q - p), strerror(errno));
        }
        atomic_fetch_add(&g_soft_protects, 1);
        p = q;
    }
    int n = 0;
    if (atomic_load(&g_soft_stopped)) {
        for (uint64_t p = first; p <= last; p++, n++) {
            atomic_store(&g_soft_written[p], 1);
            if (n < max) pages[n] = g_soft_lo + p * SOFT_PAGE;
        }
        return n < max ? n : max;
    }
    for (uint64_t p = first; p <= last; p++)
        if (atomic_load(&g_soft_written[p]) && atomic_exchange(&g_soft_written[p], 0)) {
            if (atomic_load(&g_soft_state[p]) != SOFT_ARMED) atomic_store(&g_soft_written[p], 1);
            if (n < max) pages[n] = g_soft_lo + p * SOFT_PAGE;
            n++;
        }
    uint64_t q = atomic_fetch_add(&g_soft_queries, 1);
    static uint64_t last_log;
    uint64_t now = plat_now_ns();
    if (now - last_log > 5000000000ull) {
        uint64_t runs = 0, np = (g_soft_hi - g_soft_lo) / SOFT_PAGE;
        for (uint64_t p = 0, was = 0; p < np; p++) {
            uint64_t is = atomic_load_explicit(&g_soft_state[p], memory_order_relaxed) == SOFT_ARMED;
            runs += is && !was, was = is;
        }
        fprintf(stderr, "[plat] soft tracking, last 5 s: %llu queries, %llu protects, %llu faults, %llu runs protected\n",
                    (unsigned long long)q, (unsigned long long)atomic_exchange(&g_soft_protects, 0),
                    (unsigned long long)atomic_exchange(&g_soft_faults, 0), (unsigned long long)runs);
        atomic_store(&g_soft_queries, 0);
        last_log = now;
        if (runs > SOFT_MAX_RUNS) {
            fprintf(stderr, "[plat] soft tracking stopped: too many separate protected runs\n");
            atomic_store(&g_soft_stopped, 1);
            for (uint64_t p = 0; p < np; p++)
                if (atomic_load(&g_soft_state[p]) == SOFT_ARMED) soft_open_run(p);
        }
    }
    return n < max ? n : max;
}
