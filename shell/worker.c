/* Control thread (kernel events, overlay state, auto/on-press policy) and
 * network thread (capture -> JPEG -> Lens -> dictionary). */
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/ctrl.h>

#include "../core/regions.h"
#include "../core/vntext.h"
#include "shell.h"

/* Memory: two result arenas (the overlay shows one while the network thread
 * fills the other) and the network thread's kept connections (Lens and the
 * dictionary) in one memblock allocated while a game runs, plus a small
 * static scratch arena (control thread only) for config/region/messages. */
#define RESULT_ARENA_SIZE (384 * 1024)
#define SCRATCH_SIZE      (24 * 1024)
#define POOL_SLOTS        2 /* Lens and the dictionary */
#define POOL_SIZE         ((vjo_net_pool_size(POOL_SLOTS) + 15) & ~(size_t)15)
#define MEM_SIZE          (2 * RESULT_ARENA_SIZE + POOL_SIZE)
/* Well within the servers' (jiten closes an idle connection after 3
 * minutes, Lens after 4), and short enough that one a network dropped
 * silently (a hotspot's NAT) is rarely met: that costs a read timeout. */
#define NET_IDLE_US       (60 * 1000 * 1000)
/* Connections are readied when the region starts changing (for this long),
 * this often at most: a region that never settles readies them once. */
#define WARM_WINDOW_MS    3000u
#define WARM_GAP_US       2000000LL
#define WARM_CONNECT_US   5000000

#define POLL_TIMEOUT_US   50000
#define BACKOFF_MIN_US    2000000LL
#define BACKOFF_MAX_US    60000000LL
#define JPEG_QUALITY      80
#define SUBTITLE_GAP_US   ((int64_t)cfg.subtitle_gap_ms * 1000) /* between subtitle jobs (config.ini) */
#define AUTO_DELAY_US     ((int64_t)cfg.auto_delay_ms * 1000)     /* settled this long before a background job (config.ini) */
#define UNSETTLED_US      ((int64_t)cfg.subtitle_refresh_ms * 1000) /* subtitles: a region that keeps changing is recognized this often (config.ini) */

VjoView g_view;

static SceUID view_lock = -1;
static SceUID cmd_lock = -1;
static SceUID ctl_thread = -1, net_thread = -1;
static int threads_started;
static int anki_started; /* optional: the overlay runs without it */
static SceUID net_evf = -1;
static volatile int running = 1;

static SceUID mem_uid = -1;
static VjoArena results[2];
static VjoArena scratch; /* static; control thread only */
static uint8_t scratch_mem[SCRATCH_SIZE];
static int active = -1;               /* results[] index shown/cached */
static uint32_t cache_scene; /* VjoState.scene of the cached result, 0 = unknown */
static uint32_t cache_seq;   /* VjoState.region_seq of its capture */
static int cache_ok;
static int cache_dictionary; /* the cached lookup's VJO_DICT_* */
static VjoOverlayData cache_data[2];

/* In-overlay history (history.c): which entry the overlay shows, -1 = the
 * live result. The list and its text live here while shown. */
#define HIST_SRC_BUF 384
#define HIST_VI_BUF  640
static int hist_view = -1;
static char hist_src_buf[HIST_SRC_BUF], hist_vi_buf[HIST_VI_BUF], hist_hdr[HIST_SRC_BUF + 24];
static VjoEntryList hist_list;

static VjoConfig cfg;      /* control thread */
static VjoConfig job_cfg;  /* snapshot used by the network thread */
static VjoPlatform plat;
static VjoNetPool pool; /* plat's; network thread only, except mem_free while it idles */
static char title_id[12];   /* set while a game is active ("" otherwise) */

/* Control-thread state. The overlay and the network job are independent: an
 * auto job runs while the overlay is closed, the overlay can open while a
 * job runs, and a result can be shown while the next job runs.
 *   overlay: OV_CLOSED, OV_OPEN, or OV_OPEN_OLD_JOB (opened while a job was
 *            already running: its result may be for an earlier screen, which
 *            is checked when it ends)
 *   job:     job_running (set here, finished via job_done from the network
 *            thread)
 *   subtitles: on/off (the strip shows each job's sentence while the
 *            overlay is closed)
 * plus inputs to the background policy: stable_pending (a REGION_STABLE
 * or REGION_QUIET not acted on yet) and the error backoffs, one per stage (a
 * failing dictionary does not stop the subtitles, which need only OCR).
 * Each event has one handler below (on_*). */
enum { OV_CLOSED, OV_OPEN, OV_OPEN_OLD_JOB };
static int ov = OV_CLOSED;
static int subtitles; /* written by set_subtitles only */
/* The three ways to use it; the subtitle button cycles them (config modes):
 * 1 = auto (the subtitles), 2 = the overlay panel (it takes the game's buttons
 * while open), 3 = a tap translates into the strip at the top (the game keeps
 * its buttons). Written by set_mode only. */
static int mode = 2;
static int tap_mode;             /* mode 3 */
static int job_for_strip;        /* the running job was started by a tap in mode 3 */
static int64_t strip_hold_until; /* the strip shows a tap's result or a mode notice until then */
#define TAP_NOTICE_US 2500000LL
#define TAP_HOLD_US   ((int64_t)cfg.tap_hold_ms * 1000)
static int stable_pending;
static int64_t stable_event_us; /* when stable_pending was set: auto_delay counts from here */
/* The overlay waits for the running job ("Recognizing…"), or shows its
 * sentence before the lookup: job_text_list, in the job's arena, which
 * must not be shown once another job starts in it. */
static int view_waiting, view_job_text;
static VjoEntryList job_text_list;
typedef struct {
    int64_t until, us;
} Backoff;
static Backoff ocr_backoff, dict_backoff;
static void block_note(int rc); /* below, with the background policy */
static int64_t job_started_us;

/* network job */
#define NET_EV_JOB  1u
#define NET_EV_QUIT 2u
#define NET_EV_WARM 4u
static volatile int job_running;
static volatile int job_done;
static volatile int job_idx;
static volatile int job_rc;
static volatile int job_lookup;     /* the job looks the words up (else OCR only) */
/* The cached result's text when the job started (NULL: no usable lookup).
 * Its arena is not touched while the job runs (the job fills the other). */
static const char *job_cached_text;
/* The job's text is job_cached_text: no lookup, the cached result stays
 * (and is now for the job's screen). */
static volatile int job_same_text;
/* The job's capture is done (job_capture_scene, job_capture_seq: its
 * VjoState.capture_scene and region_seq). */
static volatile int job_captured;
static volatile uint32_t job_capture_scene, job_capture_seq;
/* The job is for an earlier screen: its requests were aborted, its result
 * is dropped. */
static volatile int job_cancelled;
static VjoNetCancel net_cancel = {-1, -1, 0}; /* the network thread's requests */
/* The network thread opens the connections for the next job (warm_dictionary:
 * VJO_DICT_*, or -1 for Lens only). */
static volatile int warm_running;
static volatile int warm_dictionary;
static int64_t warm_asked_us;
/* cache_data[job_idx].sentence is ready (the lookup may still run): the
 * net thread only appends to the arena, so the control thread may read it */
static volatile int job_text_ready;

static volatile int pending_cmd;
static VjoRect pending_rect;

void vjo_view_lock(void)
{
    sceKernelLockMutex(view_lock, 1, NULL);
}

void vjo_view_unlock(void)
{
    sceKernelUnlockMutex(view_lock, 1);
}

void vjo_post_command(int cmd, const VjoRect *rect)
{
    sceKernelLockMutex(cmd_lock, 1, NULL);
    pending_cmd = cmd;
    if (rect)
        pending_rect = *rect;
    sceKernelUnlockMutex(cmd_lock, 1);
}

static int64_t now_us(void)
{
    return (int64_t)sceKernelGetProcessTimeWide();
}

/* Does a result for scene `a` show the current scene `b`? */
static int same_scene(uint32_t a, uint32_t b)
{
    return a != 0 && a == b;
}

/* Does a result for `scene`, from region capture `seq`, show the screen in
 * st? Its scene is the current one, or its capture still shows the screen
 * (checked now): an icon that kept changing when it was taken got masked
 * since, or is all that changes. */
static int shows_screen(uint32_t scene, uint32_t seq, const VjoState *st)
{
    return same_scene(scene, st->scene) ||
           (seq && seq == st->region_seq && same_scene(st->region_scene, st->scene));
}

/* ---------------- memory ---------------- */

static int mem_alloc(void)
{
    void *base = NULL;
    uint8_t *p;
    if (mem_uid >= 0)
        return 0;
    mem_uid = sceKernelAllocMemBlock("VjoShellMem", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                     (MEM_SIZE + 0xFFF) & ~0xFFF, NULL);
    if (mem_uid < 0) {
        vjo_log("shell memblock (%d KiB) failed 0x%08X", MEM_SIZE >> 10, mem_uid);
        return mem_uid;
    }
    sceKernelGetMemBlockBase(mem_uid, &base);
    p = (uint8_t *)base;
    vjo_arena_init(&results[0], p, RESULT_ARENA_SIZE);
    vjo_arena_init(&results[1], p + RESULT_ARENA_SIZE, RESULT_ARENA_SIZE);
    vjo_net_pool_init(&pool, p + 2 * RESULT_ARENA_SIZE, POOL_SIZE, NET_IDLE_US);
    active = -1;
    cache_ok = 0;
    return 0;
}

/* Not while the network thread works (net_busy). */
static void mem_free(void)
{
    if (mem_uid >= 0) {
        vjo_view_lock();
        g_view.list = NULL;
        vjo_view_unlock();
        vjo_net_pool_close(&plat);
        vjo_net_pool_init(&pool, NULL, 0, NET_IDLE_US);
        sceKernelFreeMemBlock(mem_uid);
    }
    mem_uid = -1;
    vjo_arena_init(&results[0], NULL, 0);
    vjo_arena_init(&results[1], NULL, 0);
    active = -1;
    cache_ok = 0;
}

/* ---------------- view ---------------- */

static void view_publish(int open, const VjoEntryList *list, const char *status, int is_error)
{
    hist_view = -1; /* a new list is the live one; history_step sets it after */
    vjo_view_lock();
    __atomic_store_n(&g_view.open, open, __ATOMIC_RELEASE); /* also read unlocked (overlay frame) */
    g_view.list = list;
    g_view.list_seq++;
    g_view.anki_enabled = anki_started && cfg.anki_host[0] != '\0';
    g_view.anki_status[0] = '\0'; /* the pre-check of a new list reports again */
    sceClibSnprintf(g_view.status, sizeof(g_view.status), "%s", status ? status : "");
    g_view.status_is_error = is_error;
    g_view.font_size_ja = cfg.font_size_ja;
    g_view.font_size_en = cfg.font_size_en;
    g_view.n_warnings = cfg.n_warnings;
    sceClibMemcpy(g_view.warnings, cfg.warnings, sizeof(g_view.warnings));
    g_view.version++;
    vjo_view_unlock();
}

static void view_show_cache(void)
{
    view_waiting = view_job_text = 0;
    VjoOverlayData *d = &cache_data[active];
    size_t mark = vjo_arena_mark(&scratch);
    const char *err = d->err.rc ? vjo_err_text(&scratch, d->failed_stage, &d->err) : NULL;
    view_publish(1, &d->list, err, err != NULL);
    vjo_arena_release(&scratch, mark);
    if (anki_started && cfg.anki_host[0] && d->list.n_entries > 0) {
        unsigned seq;
        vjo_view_lock();
        seq = g_view.list_seq;
        vjo_view_unlock();
        vjo_anki_post_check(seq);
    }
}

/* ---------------- network thread ---------------- */

typedef struct {
    const uint8_t *data;
} MemJpeg;

static int mem_jpeg_read(void *ud, uint32_t off, void *dst, uint32_t len)
{
    sceClibMemcpy(dst, ((MemJpeg *)ud)->data + off, len);
    return 0;
}

static int run_job(VjoArena *a, VjoOverlayData *out)
{
    VjoState st;
    VjoJpegSource src;
    VjoBuf jb;
    MemJpeg mem;

    sceClibMemset(out, 0, sizeof(*out));
    out->list.header = "";
    vjo_buf_init(&jb, a);
    st.capture_scene = 0;
    if ((out->err.rc = vjo_capture_jpeg(a, 0, JPEG_QUALITY, &jb, &st)) != VJO_OK) {
        out->failed_stage = VJO_STAGE_OCR;
        return out->err.rc;
    }
    job_capture_scene = st.capture_scene;
    job_capture_seq = st.region_seq;
    __sync_synchronize(); /* the scene is visible before job_captured */
    job_captured = 1;
    sceClibMemset(&src, 0, sizeof(src));
    src.width = st.width;
    src.height = st.height;
    mem.data = jb.data;
    src.ud = &mem;
    src.read = mem_jpeg_read;
    src.size = (uint32_t)jb.len;
    if (vjo_overlay_ocr(a, &plat, &job_cfg, &src, out))
        return out->err.rc;
    /* The screen changed only in pixels (a mark, a cursor, an effect):
     * the cached lookup is this text's. */
    job_same_text = job_cached_text && out->filtered && !sceClibStrcmp(out->filtered, job_cached_text);
    __sync_synchronize(); /* the sentence is visible before job_text_ready */
    job_text_ready = 1;
    return job_lookup && !job_same_text ? vjo_overlay_lookup(a, &plat, &job_cfg, out) : VJO_OK;
}

static int net_main(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    while (running) {
        unsigned int bits = 0;
        sceKernelWaitEventFlag(net_evf, NET_EV_JOB | NET_EV_WARM | NET_EV_QUIT,
                               SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR_PAT, &bits, NULL);
        if (bits & NET_EV_QUIT)
            break;
        if ((bits & NET_EV_WARM) && !(bits & NET_EV_JOB)) /* a job opens them itself */
            vjo_overlay_warm(&plat, warm_dictionary, WARM_CONNECT_US);
        if (bits & NET_EV_WARM) {
            __sync_synchronize();
            warm_running = 0;
        }
        if (bits & NET_EV_JOB) {
            int idx = job_idx;
            int64_t t0 = now_us();
            vjo_arena_reset(&results[idx]);
            job_rc = run_job(&results[idx], &cache_data[idx]);
            if (job_rc == VJO_OK && cache_data[idx].sentence && cache_data[idx].list.translation) {
                vjo_hist_add(cache_data[idx].sentence, cache_data[idx].list.translation);
                if (job_cfg.history)
                    vjo_history_append(cache_data[idx].sentence, cache_data[idx].list.translation);
            }
            vjo_log("job %d done rc=%d in %d ms, arena peak %u", idx, job_rc,
                    (int)((now_us() - t0) / 1000), (unsigned)results[idx].peak);
            __sync_synchronize(); /* results are visible before job_done */
            job_done = 1;
        }
    }
    return 0;
}

/* The network thread is at work (its memory must stay). */
static int net_busy(void)
{
    __sync_synchronize();
    return job_running || warm_running;
}

/* lookup = 0: OCR only (the subtitles' sentence). */
static void start_job(const char *why, int lookup)
{
    if (job_running || mem_uid < 0)
        return;
    vjo_log("job start (%s)%s", why, lookup ? "" : ", OCR only");
    job_lookup = lookup;
    job_idx = active == 0 ? 1 : 0;
    job_cfg = cfg; /* the control thread may reload cfg while the job runs */
    job_cached_text = cache_ok && cache_dictionary == cfg.dictionary ? cache_data[active].filtered : NULL;
    job_same_text = 0;
    job_captured = 0;
    job_capture_scene = 0;
    job_capture_seq = 0;
    job_cancelled = 0;
    vjo_net_cancel_clear(&net_cancel);
    if (view_job_text) { /* its arena may be the new job's */
        view_job_text = 0;
        view_publish(1, NULL, "", 0); /* the panel waits without a text */
    }
    job_done = 0;
    job_text_ready = 0;
    job_running = 1;
    job_started_us = now_us();
    __sync_synchronize();
    sceKernelSetEventFlag(net_evf, NET_EV_JOB);
    if (subtitles || job_for_strip) /* a tap's job (mode 3) shows as the subtitles do */
        vjo_strip_set_busy(1);
}

/* ---------------- control thread ---------------- */

static void apply_config(void)
{
    vjo_config_load(&cfg, &scratch);
    vjo_log_configure(&cfg);
    vjo_vn_set_format(cfg.text_image == 3 ? 0 : cfg.text_image);
    vjo_vn_set_native(cfg.text_image == 3);
    vjo_strip_configure(subtitles || tap_mode || strip_hold_until != 0, &cfg);
    vjo_anki_configure(&cfg);
    if (vjoSetTriggers(cfg.toggle_button, cfg.subtitle_button) < 0)
        vjo_log("kernel refused the buttons: keeping the previous ones");
    for (int i = 0; i < cfg.n_warnings; i++)
        vjo_log("config warning: %s", cfg.warnings[i]);
}

static void push_region(void)
{
    VjoRect r;
    int found = vjo_region_load(title_id, &r, &scratch);
    vjoSetRegion(found && r.w ? &r : NULL);
    vjo_log("region: %s%s", found == VJO_REGION_GAME ? "this game's" : found ? "all games'" : "none",
            found && r.w ? "" : ", full screen");
}

static int game_active(void)
{
    return title_id[0] != '\0';
}

/* The running job captured another screen than the one settled now: it is
 * abandoned (Lens and the dictionary take seconds), so the job for this
 * screen can start at once. Returns 1 if it was. */
static int cancel_outdated_job(const VjoState *st)
{
    __sync_synchronize(); /* pairs with the network thread's barrier */
    if (!job_running || job_cancelled || !job_captured || !(st->stable || st->quiet) ||
        shows_screen(job_capture_scene, job_capture_seq, st))
        return 0;
    job_cancelled = 1;
    vjo_net_cancel(&net_cancel);
    vjo_log("job cancelled: the screen changed since its capture");
    return 1;
}

/* Is the cached result for the screen in st? If so it is retagged with
 * st's scene, which stays valid through later captures. */
static int claim_cache_for(const VjoState *st)
{
    if (!cache_ok || active < 0 || !shows_screen(cache_scene, cache_seq, st))
        return 0;
    if (cache_scene != st->scene) {
        vjo_view_lock();
        cache_scene = st->scene;
        vjo_view_unlock();
    }
    return 1;
}

static void open_overlay(void)
{
    VjoState st;
    ov = OV_OPEN;
    vjoSetInputBlock(1);
    if (mem_uid < 0 && mem_alloc() < 0) {
        view_publish(1, NULL, "Not enough memory for the overlay", 1);
        return;
    }
    apply_config(); /* settings are re-read on every open */
    if (!vjo_config_api_key(&cfg)[0]) {
        VjoErr e = {VJO_E_NO_KEY, 0, 0, NULL, cfg.dictionary};
        size_t mark = vjo_arena_mark(&scratch);
        view_publish(1, NULL, vjo_err_text(&scratch, VJO_STAGE_DICT, &e), 1);
        vjo_arena_release(&scratch, mark);
        return;
    }
    st.size = sizeof(st);
    vjoGetState(&st);
    if (st.alloc_status == VJO_ALLOC_FAIL) {
        view_publish(1, NULL, "Not enough memory to capture the screen", 1);
        return;
    }
    if (claim_cache_for(&st)) { /* a background job's, or the subtitles' */
        vjo_log("open: background result");
        view_show_cache();
        return;
    }
    /* Why the background result can't be used (tuning). */
    vjo_log("open: %s (stable %u, quiet %u)",
            job_running ? "background job still running"
            : !cache_ok || active < 0 ? "no background result"
                                      : "screen changed since the background result",
            st.stable, st.quiet);
    view_publish(1, NULL, "", 0); /* the panel waits without a text */
    view_waiting = 1;
    if (job_running) {
        ov = OV_OPEN_OLD_JOB; /* a cancelled one is followed by a new one */
        cancel_outdated_job(&st);
    } else {
        start_job("overlay opened", 1);
    }
}

static void close_overlay(void)
{
    if (ov == OV_CLOSED)
        return;
    ov = OV_CLOSED;
    hist_view = -1;
    view_waiting = view_job_text = 0;
    vjoSetInputBlock(0);
    vjo_view_lock();
    __atomic_store_n(&g_view.open, 0, __ATOMIC_RELEASE);
    /* The next job may reuse the shown arena; an open republishes it. */
    g_view.list = NULL;
    g_view.version++;
    vjo_view_unlock();
}

static void backoff_note(Backoff *b, int failed)
{
    if (!failed) {
        b->us = 0;
        b->until = 0;
        return;
    }
    b->us = b->us ? b->us * 2 : BACKOFF_MIN_US;
    if (b->us > BACKOFF_MAX_US)
        b->us = BACKOFF_MAX_US;
    b->until = now_us() + b->us;
}

/* The lookup of the finished job's text: the cached result's when it was
 * the same text (which needs a usable cache: active is set), else its own
 * if it made one. NULL if none. */
static const VjoEntryList *job_words(const VjoOverlayData *d)
{
    if (job_same_text)
        return &cache_data[active].list;
    return job_lookup && d->err.rc == VJO_OK ? &d->list : NULL;
}

/* The strip for a finished job: its sentence with its readings, else its
 * error. */
static void strip_show_result(const VjoOverlayData *d)
{
    size_t mark = vjo_arena_mark(&scratch);
    if (d->sentence) {
        const VjoEntryList *words = job_words(d);
        vjo_strip_show(words && words->translation ? words->translation : d->sentence, VJO_STRIP_SENTENCE, 0);
    } else {
        vjo_strip_show(vjo_err_text(&scratch, d->failed_stage, &d->err), VJO_STRIP_ERROR, 0);
    }
    vjo_arena_release(&scratch, mark);
}

/* The overlay was opened while the job ran: is the result for the screen
 * shown now, with its lookup? Else a new job. Returns 1 if one started. */
static int restart_old_job(int has_lookup)
{
    VjoState st;
    if (ov != OV_OPEN_OLD_JOB)
        return 0;
    ov = OV_OPEN;
    st.size = sizeof(st);
    vjoGetState(&st);
    if (shows_screen(job_capture_scene, job_capture_seq, &st) && has_lookup)
        return 0;
    start_job(has_lookup ? "result was for an earlier screen" : "the running job was OCR only", 1);
    return 1;
}

/* The network thread finished the job. */
static void on_job_done(void)
{
    int idx = job_idx, ocr_failed;
    VjoOverlayData *d = &cache_data[idx];
    __sync_synchronize(); /* pairs with the network thread's barrier */
    job_running = 0;
    job_done = 0;
    job_text_ready = 0;
    if (job_cancelled) {
        job_cancelled = 0;
        if (ov != OV_CLOSED) { /* the overlay waits for this screen's */
            ov = OV_OPEN;
            start_job("the screen changed during the last one", 1);
        } else {
            stable_pending = 1; /* auto_prefetch: the screen settled now */
            stable_event_us = now_us();
            if (job_for_strip) /* a tap's: the newest screen is recognized instead */
                start_job("the screen changed during the last one", vjo_config_api_key(&cfg)[0] && now_us() >= dict_backoff.until);
            else if (subtitles)
                vjo_strip_set_busy(0);
        }
        return;
    }
    ocr_failed = d->failed_stage == VJO_STAGE_OCR;
    backoff_note(&ocr_backoff, ocr_failed);
    if (subtitles || job_for_strip)
        strip_show_result(d);
    if (job_for_strip) { /* a tap's result stays a while */
        job_for_strip = 0;
        strip_hold_until = cfg.tap_hold_ms > 0 ? now_us() + TAP_HOLD_US : 0;
    }
    if (job_same_text) {
        /* The cached result's text: that result (its arena stays active)
         * is this screen's. A region change meanwhile cleared cache_ok, but
         * the lookup depends on the text only. */
        vjo_log("same text as the cached result: kept for this screen");
        vjo_view_lock();
        cache_ok = 1;
        cache_scene = job_capture_scene;
        cache_seq = job_capture_seq;
        vjo_view_unlock();
        if (ov == OV_OPEN && !job_lookup)
            return; /* OCR only: the overlay already shows a result */
        if (!restart_old_job(1) && ov != OV_CLOSED)
            view_show_cache();
        return;
    }
    if (!ocr_failed && job_lookup) {
        backoff_note(&dict_backoff, d->err.rc != VJO_OK);
        block_note(d->err.rc);
    }
    if (!job_lookup && ov == OV_OPEN) {
        /* OCR only, while the overlay shows a result or an error: that stays
         * (and its arena stays active); the strip took the sentence */
        return;
    }
    /* Publish the new arena; the old one becomes the next job's target. */
    vjo_view_lock();
    active = idx;
    cache_ok = d->err.rc == VJO_OK && job_lookup; /* the overlay needs the lookup */
    cache_dictionary = job_cfg.dictionary;
    cache_scene = job_capture_scene;
    cache_seq = job_capture_seq;
    vjo_view_unlock();
    if (!restart_old_job(job_lookup) && ov != OV_CLOSED)
        view_show_cache();
}

/* Does a job started now look the words up? Yes when they are shown: the
 * overlay is open, or opens from the background result (auto, and on press
 * while it shows the screen), or the subtitles show their readings. */
static int want_lookup(void)
{
    return vjo_config_api_key(&cfg)[0] && (ov != OV_CLOSED || cfg.ocr_mode == VJO_OCR_AUTO || subtitles) &&
           now_us() >= dict_backoff.until;
}

/* The network thread posted the job's sentence (before its lookup). */
static void on_job_text(void)
{
    const char *sentence;
    __sync_synchronize(); /* pairs with the network thread's barrier */
    sentence = cache_data[job_idx].sentence;
    job_text_ready = 0;
    if (job_cancelled)
        return; /* for an earlier screen */
    vjo_log("subtitle text ready in %d ms", (int)((now_us() - job_started_us) / 1000));
    if ((subtitles || job_for_strip) && sentence) {
        /* the same text again: its translation stays, no flash of English */
        const char *vi = job_same_text && active >= 0 ? cache_data[active].list.translation : NULL;
        vjo_strip_show(vi ? vi : sentence, VJO_STRIP_SENTENCE, 1);
    }
    /* The overlay waits for this job: the sentence now, the words after
     * the lookup (if the job is for the screen shown). */
    if (ov != OV_CLOSED && view_waiting && job_lookup && !job_same_text && sentence) {
        VjoState st;
        st.size = sizeof(st);
        vjoGetState(&st);
        if (shows_screen(job_capture_scene, job_capture_seq, &st)) {
            job_text_list.header = sentence;
            job_text_list.entries = NULL;
            job_text_list.n_entries = 0;
            job_text_list.translation = NULL;
            view_publish(1, &job_text_list, " ", 0); /* not empty: that would say "No text found." */
            view_job_text = 1;
        }
    }
}

static void set_subtitles(int on)
{
    VjoState st;
    const VjoOverlayData *d = active >= 0 ? &cache_data[active] : NULL;
    subtitles = on;
    vjo_strip_configure(on, &cfg);
    vjo_log("subtitles %s", on ? "on" : "off");
    if (!on) {
        vjo_strip_show("", VJO_STRIP_SENTENCE, 0);
        return;
    }
    if (mem_uid < 0 && mem_alloc() < 0) {
        vjo_strip_show("Not enough memory for subtitles", VJO_STRIP_ERROR, 0);
        return;
    }
    apply_config(); /* settings are re-read, as when the overlay opens */
    st.size = sizeof(st);
    vjoGetState(&st);
    if (st.alloc_status == VJO_ALLOC_FAIL) {
        vjo_strip_show("Not enough memory to capture the screen", VJO_STRIP_ERROR, 0);
        return;
    }
    if (!job_running && d && d->sentence && shows_screen(cache_scene, cache_seq, &st)) {
        vjo_strip_show(cache_ok && d->list.translation ? d->list.translation : d->sentence, VJO_STRIP_SENTENCE, 0);
        return;
    }
    vjo_strip_show("Recognizing…", VJO_STRIP_STATUS, 1);
    start_job("subtitles on", want_lookup()); /* if one runs, its result comes */
}

/* A line in the strip for a moment (a mode, an error). */
static void strip_notice(const char *text, int kind)
{
    vjo_strip_configure(1, &cfg);
    vjo_strip_show(text, kind, 0);
    strip_hold_until = now_us() + TAP_NOTICE_US;
}

/* The mode label in the top left corner for a moment; the strip says it
 * instead if the label's page is missing (an old vitajpoverlay.rco). */
static int64_t toast_until;

static void mode_notice(const char *text)
{
    if (__atomic_load_n(&g_view.toast_bad, __ATOMIC_ACQUIRE)) {
        strip_notice(text, VJO_STRIP_STATUS);
        return;
    }
    vjo_toast_show(text);
    toast_until = now_us() + TAP_NOTICE_US;
}

/* Hides what the strip shows once its time is up (not the subtitles', they own it). */
static void strip_tick(void)
{
    if (toast_until && now_us() >= toast_until) {
        toast_until = 0;
        vjo_toast_show("");
    }
    if (!strip_hold_until || job_for_strip || now_us() < strip_hold_until)
        return;
    strip_hold_until = 0;
    if (subtitles)
        return;
    if (!tap_mode)
        vjo_strip_configure(0, &cfg);
    vjo_strip_show("", VJO_STRIP_SENTENCE, 0);
}

static void set_mode(int m, int notice)
{
    if (m == mode)
        return;
    if (subtitles)
        set_subtitles(0);
    if (tap_mode) {
        tap_mode = 0;
        job_for_strip = 0;
        strip_hold_until = 0;
        vjo_strip_configure(0, &cfg);
        vjo_strip_show("", VJO_STRIP_SENTENCE, 0);
    }
    mode = m;
    vjo_log("mode %d", m);
    if (m == 1) {
        set_subtitles(1);
        if (notice)
            mode_notice("Chế độ auto");
    } else if (m == 3) {
        tap_mode = 1;
        vjo_strip_configure(1, &cfg);
        if (notice)
            mode_notice("Chế độ vừa chơi vừa dịch");
    } else if (notice) {
        mode_notice("Chế độ bình thường");
    }
}

static int next_mode(void)
{
    for (int i = 0; i < cfg.n_modes; i++)
        if (cfg.modes[i] == mode)
            return cfg.modes[(i + 1) % cfg.n_modes];
    return cfg.n_modes > 0 ? cfg.modes[0] : 2;
}

/* Mode 3: the tap translates into the strip. */
static void tap_translate(void)
{
    VjoState st;
    const VjoOverlayData *d = active >= 0 ? &cache_data[active] : NULL;
    if (job_running) /* it is recognizing already */
        return;
    if (mem_uid < 0 && mem_alloc() < 0) {
        strip_notice("Không đủ bộ nhớ", VJO_STRIP_ERROR);
        return;
    }
    apply_config();
    st.size = sizeof(st);
    vjoGetState(&st);
    if (st.alloc_status == VJO_ALLOC_FAIL) {
        strip_notice("Không đủ bộ nhớ để chụp màn hình", VJO_STRIP_ERROR);
        return;
    }
    strip_hold_until = 0;
    if (d && d->sentence && cache_ok && d->list.translation && shows_screen(cache_scene, cache_seq, &st)) {
        vjo_strip_show(d->list.translation, VJO_STRIP_SENTENCE, 0); /* this screen is translated already */
        strip_hold_until = cfg.tap_hold_ms > 0 ? now_us() + TAP_HOLD_US : 0;
        return;
    }
    job_for_strip = 1; /* shown as the subtitles are: the last text stays, a spinner, the sentence, the translation */
    start_job("tap, strip", vjo_config_api_key(&cfg)[0] && now_us() >= dict_backoff.until);
}

/* subtitle_button: through the modes (config modes); from the full overlay,
 * everything closes. */
static void on_subtitle(void)
{
    if (!game_active())
        return;
    if (ov != OV_CLOSED) {
        close_overlay();
        set_mode(2, 0);
    } else {
        apply_config(); /* modes may have changed */
        set_mode(next_mode(), 1);
    }
}

/* The subtitle button's buttons; 0 for a tap trigger (no long press there). */
static uint32_t subtitle_mask(void)
{
    switch (cfg.subtitle_button) {
    case VJO_TRIGGER_SELECT:
        return SCE_CTRL_SELECT;
    case VJO_TRIGGER_START:
        return SCE_CTRL_START;
    case VJO_TRIGGER_L_R:
        return SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER;
    case VJO_TRIGGER_SELECT_L:
        return SCE_CTRL_SELECT | SCE_CTRL_LTRIGGER;
    case VJO_TRIGGER_SELECT_R:
        return SCE_CTRL_SELECT | SCE_CTRL_RTRIGGER;
    default:
        return 0;
    }
}

static int sub_pending;      /* the subtitle button went down: a short or a long press? */
static int64_t sub_press_us;

/* The subtitle button went down. Over a game it waits to see whether it is
 * held (a long press: mode 3), else the short press acts when it is let go. */
static void on_subtitle_press(void)
{
    if (ov != OV_CLOSED || !game_active()) {
        on_subtitle();
        return;
    }
    apply_config(); /* long_press may have changed */
    if (cfg.long_press_ms > 0 && subtitle_mask()) {
        sub_pending = 1;
        sub_press_us = now_us();
    } else {
        on_subtitle();
    }
}

static void sub_poll(void)
{
    VjoInput in;
    uint32_t want = subtitle_mask();
    if (!sub_pending)
        return;
    if (want && vjoPollInput(&in) >= 0 && (in.buttons & want) == want) {
        if (now_us() - sub_press_us >= (int64_t)cfg.long_press_ms * 1000) {
            sub_pending = 0; /* held: mode 3 on, or off again */
            set_mode(tap_mode ? 2 : 3, 1);
        }
        return;
    }
    sub_pending = 0; /* let go early: a short press */
    on_subtitle();
}

/* L/R in the overlay: an earlier/later translation. From the live result, L
 * goes to the newest entry (or the one before it if the live result is that
 * entry); past the newest, R goes back to the live result. */
static void history_step(int dir)
{
    int count, idx;
    if (ov == OV_CLOSED)
        return;
    count = vjo_hist_count();
    if (count == 0)
        return;
    if (hist_view < 0) {
        const char *live = active >= 0 ? cache_data[active].list.translation : NULL;
        if (dir > 0)
            return; /* already on the live result */
        idx = count - 1;
        if (idx > 0 && live && vjo_hist_newest_is(live))
            idx--;
    } else {
        idx = hist_view + dir;
        if (idx < 0)
            return;
        if (idx >= count) {
            if (active >= 0)
                view_show_cache();
            return;
        }
    }
    if (vjo_hist_get(idx, hist_src_buf, sizeof(hist_src_buf), hist_vi_buf, sizeof(hist_vi_buf)) < 0)
        return;
    view_waiting = view_job_text = 0;
    sceClibSnprintf(hist_hdr, sizeof(hist_hdr), "[%d/%d] %s", idx + 1, count, hist_src_buf);
    hist_list.header = hist_hdr;
    hist_list.entries = NULL;
    hist_list.n_entries = 0;
    hist_list.source = NULL;
    hist_list.translation = hist_vi_buf;
    view_publish(1, &hist_list, NULL, 0);
    hist_view = idx;
    vjo_log("history: showing %d/%d", idx + 1, count);
}

/* A command from the overlay (paf main thread). */
static void on_command(void)
{
    int cmd;
    VjoRect r;
    sceKernelLockMutex(cmd_lock, 1, NULL);
    cmd = pending_cmd;
    r = pending_rect;
    pending_cmd = VJO_CMD_NONE;
    sceKernelUnlockMutex(cmd_lock, 1);

    switch (cmd) {
    case VJO_CMD_CLOSED:
        close_overlay();
        break;
    case VJO_CMD_HISTORY_PREV:
        history_step(-1);
        break;
    case VJO_CMD_HISTORY_NEXT:
        history_step(1);
        break;
    case VJO_CMD_SET_REGION:
    case VJO_CMD_CLEAR_REGION:
        if (!game_active()) { /* the game exited meanwhile */
            close_overlay();
            break;
        }
        if (cmd == VJO_CMD_SET_REGION)
            vjo_log("region set for %s: %u,%u,%u,%u", title_id, r.x, r.y, r.w, r.h);
        else
            vjo_log("region for %s: full screen", title_id);
        if (vjo_region_save(title_id, cmd == VJO_CMD_SET_REGION ? &r : NULL, &scratch) < 0)
            vjo_log("region.ini: write failed");
        push_region();
        cache_ok = 0;
        close_overlay();
        if (subtitles)
            start_job("region changed", want_lookup());
        break;
    }
}

/* ---- is the new foreground process a game? ----
 * Its title ID is often not readable right when the process starts, so the
 * lookup is retried for a few seconds. Unknown after that = a game. */
#define CLASSIFY_TIMEOUT_US 3000000

static SceUID pending_pid;
static int64_t pending_since;

static void activate_game(SceUID pid, const char *tid, int mode)
{
    char name[128];
    sceClibSnprintf(title_id, sizeof(title_id), "%s", tid);
    vjo_title_name(pid, tid, name, sizeof(name)); /* "" for an unreadable title */
    vjo_anki_set_game(name);
    apply_config();
    push_region();
    backoff_note(&ocr_backoff, 0);
    backoff_note(&dict_backoff, 0);
    vjoSetGameActive(pid, mode);
    vjo_log("game %s started: dictionary %s (key %s), trigger %s, subtitles %s, ocr_mode %s", title_id,
            vjo_dict_name(cfg.dictionary), vjo_config_api_key(&cfg)[0] ? "set" : "MISSING",
            vjo_trigger_name(cfg.toggle_button), vjo_trigger_name(cfg.subtitle_button),
            cfg.ocr_mode == VJO_OCR_AUTO ? "auto" : "on_press");
}

static void classify_pending(void)
{
    char tid[32];
    SceUID pid = pending_pid;
    int ret = vjo_title_id(pid, tid, sizeof(tid));
    if (ret == 0) {
        pending_pid = 0;
        int mode = vjo_title_game_mode(tid);
        if (mode == VJO_GAME_NONE) {
            vjo_log("%s: system app, not a game", tid);
            vjoSetGameActive(pid, VJO_GAME_NONE);
        } else {
            activate_game(pid, tid, mode);
        }
    } else if (now_us() - pending_since > CLASSIFY_TIMEOUT_US) {
        pending_pid = 0;
        vjo_log("no title ID for 0x%X (0x%08X): treating it as a game", pid, ret);
        activate_game(pid, "GAME", VJO_GAME);
    }
}

static void on_game_exit(void)
{
    pending_pid = 0;
    close_overlay();
    set_mode(2, 0);
    /* Free memory unless the network thread still uses it. */
    if (!net_busy())
        mem_free();
    title_id[0] = '\0';
    vjo_anki_set_game("");
}

/* A new foreground process: classified by classify_pending. */
static void on_game_start(void)
{
    VjoState st;
    stable_pending = 0;
    set_mode(2, 0); /* over a game, without its exit: the strip goes */
    st.size = sizeof(st);
    vjoGetState(&st);
    title_id[0] = '\0';
    pending_pid = st.game_pid;
    pending_since = now_us();
}

static void on_trigger(void)
{
    if (ov != OV_CLOSED)
        close_overlay();
    else if (game_active() && tap_mode)
        tap_translate();
    else if (game_active())
        open_overlay();
}

/* A background job for a settled screen: the auto prefetch (for an instant
 * overlay) and the subtitles' refresh (whatever ocr_mode says). */
static int background_wanted(void)
{
    return subtitles || (cfg.ocr_mode == VJO_OCR_AUTO && want_lookup());
}

/* The start times of the last background jobs (auto_limit a minute and an hour). */
#define BG_RING 512
static int64_t bg_starts[BG_RING];
/* HTTP status errors (a block page, 429): long pauses that double, so a
 * blocked IP is not asked again and again (the block lasts longer then). */
static Backoff block_backoff;

static int background_over_limit(void)
{
    int64_t t = now_us();
    int n_min = 0, n_hour = 0;
    static int64_t logged_us; /* the log gets this at most once a minute */
    int over;
    for (int i = 0; i < BG_RING; i++) {
        int64_t age = t - bg_starts[i];
        if (!bg_starts[i] || age >= 3600000000LL)
            continue;
        n_hour++;
        if (age < 60000000LL)
            n_min++;
    }
    over = (cfg.auto_limit > 0 && n_min >= cfg.auto_limit) || (cfg.auto_limit_hour > 0 && n_hour >= cfg.auto_limit_hour);
    if (over && (!logged_us || t - logged_us >= 60000000LL)) {
        vjo_log("background recognition paused: %d in the last minute, %d in the last hour (auto_limit, auto_limit_hour)", n_min, n_hour);
        logged_us = t;
    }
    return over;
}

static void start_background_job(const char *why, int lookup)
{
    static int next;
    bg_starts[next] = now_us();
    next = (next + 1) % BG_RING;
    start_job(why, lookup);
}

/* A job's result: a status error doubles the pause (1 min up to 30 min), a good lookup ends it. */
static void block_note(int rc)
{
    if (rc == -106) { /* VJO_E_STATUS: a non-2xx HTTP status */
        block_backoff.us = block_backoff.us ? block_backoff.us * 2 : 60000000LL;
        if (block_backoff.us > 1800000000LL)
            block_backoff.us = 1800000000LL;
        block_backoff.until = now_us() + block_backoff.us;
        vjo_log("background recognition paused for %d s: HTTP status error", (int)(block_backoff.us / 1000000));
    } else if (rc == 0) {
        block_backoff.us = 0;
        block_backoff.until = 0;
    }
}

static int background_throttled(void)
{
    int64_t t = now_us();
    return t < ocr_backoff.until || t < block_backoff.until || t < job_started_us + SUBTITLE_GAP_US || background_over_limit();
}

/* A stable event that arrives while busy (or throttled) is kept, so the
 * newest screen is still recognized afterwards. With subtitles, a region
 * that never settles (a video behind the text) is recognized every
 * UNSETTLED_US anyway. */
static void auto_prefetch(void)
{
    VjoState st;
    int unsettled_due;
    if (ov != OV_CLOSED || job_running || !game_active() || !background_wanted() || background_throttled())
        return;
    unsettled_due = subtitles && now_us() - job_started_us >= UNSETTLED_US;
    if (!stable_pending && !unsettled_due)
        return;
    st.size = sizeof(st);
    vjoGetState(&st);
    if (stable_pending) {
        if (!(st.stable || st.quiet)) {
            stable_pending = 0; /* it changed again: the next settle counts */
        } else if (now_us() - stable_event_us < AUTO_DELAY_US) {
            return; /* settled, not for long enough yet: looked at again in a moment */
        } else {
            stable_pending = 0;
            if (!claim_cache_for(&st))
                start_background_job(st.stable ? "auto: screen settled" : "auto: screen quiet", want_lookup());
        }
    } else if (st.unsettled_ms >= UNSETTLED_US / 1000) {
        start_background_job("subtitles: screen keeps changing", want_lookup()); /* the same text is not translated again */
    }
}

/* When the region starts changing, the network thread readies the next
 * job's connections (keeping usable ones), so its requests skip the
 * handshakes. */
static void warm_connections(void)
{
    VjoState st;
    int lookup;
    if (!game_active() || mem_uid < 0 || net_busy() || now_us() - warm_asked_us < WARM_GAP_US)
        return;
    lookup = vjo_config_api_key(&cfg)[0] != '\0';
    if (!lookup && !subtitles)
        return;
    st.size = sizeof(st);
    vjoGetState(&st);
    if (!st.unsettled_ms || st.unsettled_ms > WARM_WINDOW_MS)
        return;
    warm_asked_us = now_us();
    warm_dictionary = lookup ? cfg.dictionary : -1;
    vjo_net_cancel_clear(&net_cancel);
    warm_running = 1;
    __sync_synchronize();
    sceKernelSetEventFlag(net_evf, NET_EV_WARM);
}

static int ctl_main(SceSize args, void *argp)
{
    (void)args;
    (void)argp;

    /* The order of the handlers within one wakeup is part of the policy
     * (e.g. a trigger and a game start in the same wakeup). */
    while (running) {
        uint32_t bits = 0;
        vjoWaitEvent(VJO_EV_TRIGGER | VJO_EV_SUBTITLE | VJO_EV_REGION_STABLE | VJO_EV_REGION_QUIET |
                         VJO_EV_GAME_START | VJO_EV_GAME_EXIT,
                     &bits, POLL_TIMEOUT_US);

        if (bits & VJO_EV_GAME_EXIT)
            on_game_exit();
        if (bits & VJO_EV_GAME_START)
            on_game_start();
        if (pending_pid > 0)
            classify_pending();
        if (bits & VJO_EV_TRIGGER)
            on_trigger();
        if (bits & VJO_EV_SUBTITLE)
            on_subtitle_press();
        sub_poll();
        if (job_running && job_text_ready)
            on_job_text();
        if (job_running && job_done)
            on_job_done();
        if (pending_cmd != VJO_CMD_NONE)
            on_command();
        if (bits & (VJO_EV_REGION_STABLE | VJO_EV_REGION_QUIET)) {
            stable_pending = 1;
            stable_event_us = now_us();
            if (job_running) {
                VjoState st;
                st.size = sizeof(st);
                vjoGetState(&st);
                cancel_outdated_job(&st);
            }
        }
        auto_prefetch();
        strip_tick();
        warm_connections();
        if (!game_active() && !net_busy() && mem_uid >= 0 && ov == OV_CLOSED)
            mem_free();
    }
    return 0;
}

int vjo_worker_start(void)
{
    int ver = vjoGetVersion(), rc;
    if (ver != VJO_API_VERSION) {
        vjo_log("kernel API version %d, expected %d: not starting", ver, VJO_API_VERSION);
        return -1;
    }
    rc = vjoRegisterShell();
    if (rc < 0) {
        vjo_log("kernel refused the shell registration %d: not starting", rc);
        return -1;
    }
    view_lock = sceKernelCreateMutex("VjoView", 0, 0, NULL);
    cmd_lock = sceKernelCreateMutex("VjoCmd", 0, 0, NULL);
    if (vjo_hist_init() < 0)
        vjo_log("history: mutex failed, no in-overlay history");
    net_evf = sceKernelCreateEventFlag("VjoNetEv", 0, 0, NULL);
    if (view_lock < 0 || cmd_lock < 0 || vjo_capture_init() < 0 || net_evf < 0 || vjo_net_cancel_init(&net_cancel) < 0) {
        vjo_worker_stop();
        return -1;
    }
    anki_started = vjo_anki_start() == 0;
    if (!anki_started)
        vjo_log("anki: thread failed to start: Anki is off");
    vjo_platform_vita(&plat, &net_cancel);
    plat.pool = &pool; /* no slots until mem_alloc */
    vjo_arena_init(&scratch, scratch_mem, sizeof(scratch_mem));
    vjo_arena_init(&results[0], NULL, 0);
    vjo_arena_init(&results[1], NULL, 0);
    apply_config(); /* logging, the trigger and Anki are set up before the first game */
    vjo_log("Vita JP Overlay shell started (kernel API %d)", ver);

    net_thread = sceKernelCreateThread("VjoNet", net_main, 0x10000100, 0x10000, 0, 0, NULL);
    ctl_thread = sceKernelCreateThread("VjoControl", ctl_main, 0x10000100, 0x4000, 0, 0, NULL);
    if (net_thread < 0 || ctl_thread < 0) {
        vjo_worker_stop();
        return -1;
    }
    sceKernelStartThread(net_thread, 0, NULL);
    sceKernelStartThread(ctl_thread, 0, NULL);
    threads_started = 1;
    return 0;
}

/* Also undoes a partial vjo_worker_start. */
void vjo_worker_stop(void)
{
    running = 0;
    if (net_cancel.lock >= 0)
        vjo_net_cancel(&net_cancel); /* a request in progress ends now */
    if (net_evf >= 0)
        sceKernelSetEventFlag(net_evf, NET_EV_QUIT);
    if (threads_started) {
        sceKernelWaitThreadEnd(net_thread, NULL, NULL);
        sceKernelWaitThreadEnd(ctl_thread, NULL, NULL);
        threads_started = 0;
    }
    if (net_thread >= 0)
        sceKernelDeleteThread(net_thread);
    if (ctl_thread >= 0)
        sceKernelDeleteThread(ctl_thread);
    net_thread = ctl_thread = -1;
    vjo_anki_stop();
    anki_started = 0;
    mem_free();
    if (net_evf >= 0)
        sceKernelDeleteEventFlag(net_evf);
    if (cmd_lock >= 0)
        sceKernelDeleteMutex(cmd_lock);
    vjo_hist_fini();
    vjo_capture_fini();
    if (view_lock >= 0)
        sceKernelDeleteMutex(view_lock);
    if (net_cancel.lock >= 0)
        sceKernelDeleteMutex(net_cancel.lock);
    net_evf = cmd_lock = view_lock = net_cancel.lock = -1;
}
