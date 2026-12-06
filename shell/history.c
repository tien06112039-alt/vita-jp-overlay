/* In-overlay history: the last HIST_N translations (English + Vietnamese).
 * The network thread adds each finished translation; the control thread
 * reads entries when L/R is pressed in the overlay. One mutex covers both. */
#include <string.h>

#include <psp2/kernel/threadmgr.h>

#include "shell.h"

#define HIST_N       30
#define HIST_SRC_MAX 384
#define HIST_VI_MAX  640

typedef struct {
    char src[HIST_SRC_MAX];
    char vi[HIST_VI_MAX];
} HistEntry;

static HistEntry hist[HIST_N];
static int hist_count; /* stored entries, up to HIST_N */
static int hist_head;  /* next slot to write */
static SceUID hist_lock = -1;

/* Copies s into dst (cap bytes), cut at a UTF-8 character boundary. */
static void copy_cut(char *dst, int cap, const char *s)
{
    int n = (int)strlen(s);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80)
            n--;
    }
    memcpy(dst, s, (size_t)n);
    dst[n] = '\0';
}

/* Is the stored (possibly cut) text the same as s? */
static int same_text(const char *stored, int cap, const char *s)
{
    return strlen(s) < (size_t)cap && !strcmp(stored, s);
}

int vjo_hist_init(void)
{
    hist_count = hist_head = 0;
    hist_lock = sceKernelCreateMutex("VjoHist", 0, 0, NULL);
    return hist_lock < 0 ? hist_lock : 0;
}

void vjo_hist_fini(void)
{
    if (hist_lock >= 0)
        sceKernelDeleteMutex(hist_lock);
    hist_lock = -1;
    hist_count = hist_head = 0;
}

void vjo_hist_add(const char *src, const char *vi)
{
    HistEntry *e;
    if (hist_lock < 0 || !src || !vi || !*src || !*vi)
        return;
    sceKernelLockMutex(hist_lock, 1, NULL);
    /* the same sentence again right after itself is not a new entry */
    if (hist_count > 0 && same_text(hist[(hist_head + HIST_N - 1) % HIST_N].src, HIST_SRC_MAX, src)) {
        sceKernelUnlockMutex(hist_lock, 1);
        return;
    }
    e = &hist[hist_head];
    copy_cut(e->src, HIST_SRC_MAX, src);
    copy_cut(e->vi, HIST_VI_MAX, vi);
    hist_head = (hist_head + 1) % HIST_N;
    if (hist_count < HIST_N)
        hist_count++;
    sceKernelUnlockMutex(hist_lock, 1);
}

int vjo_hist_count(void)
{
    int n;
    if (hist_lock < 0)
        return 0;
    sceKernelLockMutex(hist_lock, 1, NULL);
    n = hist_count;
    sceKernelUnlockMutex(hist_lock, 1);
    return n;
}

int vjo_hist_get(int k, char *src, int srcn, char *vi, int vin)
{
    const HistEntry *e;
    if (hist_lock < 0)
        return -1;
    sceKernelLockMutex(hist_lock, 1, NULL);
    if (k < 0 || k >= hist_count) {
        sceKernelUnlockMutex(hist_lock, 1);
        return -1;
    }
    e = &hist[(hist_head - hist_count + k + 2 * HIST_N) % HIST_N];
    copy_cut(src, srcn, e->src);
    copy_cut(vi, vin, e->vi);
    sceKernelUnlockMutex(hist_lock, 1);
    return 0;
}

int vjo_hist_newest_is(const char *vi)
{
    int same = 0;
    if (hist_lock < 0 || !vi)
        return 0;
    sceKernelLockMutex(hist_lock, 1, NULL);
    if (hist_count > 0)
        same = same_text(hist[(hist_head + HIST_N - 1) % HIST_N].vi, HIST_VI_MAX, vi);
    sceKernelUnlockMutex(hist_lock, 1);
    return same;
}
