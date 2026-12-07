/* config.ini / region.ini access. */
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <string.h>

#include "../core/regions.h"
#include "shell.h"

#define MAX_FILE (64 * 1024)

char *vjo_file_read(VjoArena *a, const char *path, size_t *len)
{
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    SceOff size;
    char *buf;
    int n;
    if (fd < 0)
        return NULL;
    size = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    if (size < 0 || size > MAX_FILE) {
        sceIoClose(fd);
        return NULL;
    }
    buf = (char *)vjo_arena_alloc(a, (size_t)size + 1);
    if (!buf) {
        sceIoClose(fd);
        return NULL;
    }
    n = sceIoRead(fd, buf, (SceSize)size);
    sceIoClose(fd);
    if (n < 0)
        return NULL;
    buf[n] = '\0';
    if (len)
        *len = (size_t)n;
    return buf;
}

int vjo_file_write(const char *path, const void *data, size_t len)
{
    /* Write to a temp file and rename, so a crash never leaves a torn file. */
    char tmp[128];
    SceUID fd;
    int n;
    sceClibSnprintf(tmp, sizeof(tmp), "%s.tmp", path);
    sceIoMkdir(VJO_DATA_DIR, 0777);
    fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0)
        return fd;
    n = sceIoWrite(fd, data, len);
    sceIoClose(fd);
    if (n != (int)len)
        return -1;
    sceIoRemove(path);
    return sceIoRename(tmp, path);
}

static int file_exists(const char *path)
{
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}

void vjo_config_load(VjoConfig *cfg, VjoArena *scratch)
{
    size_t mark = vjo_arena_mark(scratch), len = 0;
    char *text = vjo_file_read(scratch, VJO_CONFIG_PATH, &len);
    vjo_config_defaults(cfg);
    if (text) {
        vjo_config_parse(cfg, text, len);
    } else if (!file_exists(VJO_CONFIG_PATH)) {
        /* First run only: never overwrite a file we merely failed to read. */
        const char *def = vjo_config_default_text();
        vjo_file_write(VJO_CONFIG_PATH, def, strlen(def));
    }
    /* replace.txt (optional): the user's own word replacements, in the config */
    text = vjo_file_read(scratch, VJO_DATA_DIR "/replace.txt", &len);
    if (text) {
        if (len >= sizeof(cfg->replace))
            len = sizeof(cfg->replace) - 1;
        memcpy(cfg->replace, text, len);
        cfg->replace[len] = '\0';
    }
    vjo_arena_release(scratch, mark);
}

/* region.ini: see core/regions.h. */
int vjo_region_load(const char *title_id, VjoRect *out, VjoArena *scratch)
{
    size_t mark = vjo_arena_mark(scratch), len = 0;
    char *text = vjo_file_read(scratch, VJO_REGION_PATH, &len);
    int found = text ? vjo_region_parse(text, len, title_id, out) : VJO_REGION_NONE;
    vjo_arena_release(scratch, mark);
    return found;
}

int vjo_region_save(const char *title_id, const VjoRect *r, VjoArena *scratch)
{
    static const VjoRect full = {0, 0, 0, 0};
    size_t mark = vjo_arena_mark(scratch), len = 0;
    char *text = vjo_file_read(scratch, VJO_REGION_PATH, &len), *next;
    int rc = -1;
    /* never rewrite a file that exists but could not be read: it holds the
     * other games' regions */
    if (text || !file_exists(VJO_REGION_PATH)) {
        next = vjo_region_update(scratch, text ? text : "", text ? len : 0, title_id, r ? r : &full);
        if (next)
            rc = vjo_file_write(VJO_REGION_PATH, next, strlen(next));
    }
    vjo_arena_release(scratch, mark);
    return rc;
}

/* history.txt: every translation, newest last, so fast text can be read
 * later. Capped at 512 KB with one rotation (history.old.txt). Called only
 * from the network thread, so the static buffers need no lock. */
#define HISTORY_CAP (512 * 1024)

void vjo_history_append(const char *src, const char *vi)
{
    static char last[512];
    static char buf[4096];
    static SceOff size = -1;
    SceUID fd;
    size_t sl;
    int len;

    if (!src || !vi || !*src || !*vi)
        return;
    sl = strlen(src);
    if (sl < sizeof(last) && !strcmp(last, src)) /* same text again */
        return;
    sl = sl < sizeof(last) ? sl : sizeof(last) - 1;
    memcpy(last, src, sl);
    last[sl] = '\0';

    len = sceClibSnprintf(buf, sizeof(buf), "EN: %s\nVI: %s\n\n", src, vi);
    if (len <= 0)
        return;
    if (len >= (int)sizeof(buf))
        len = (int)sizeof(buf) - 1;

    sceIoMkdir(VJO_DATA_DIR, 0777);
    if (size < 0) {
        SceIoStat st;
        size = sceIoGetstat(VJO_HISTORY_PATH, &st) >= 0 ? st.st_size : 0;
    }
    if (size + len > HISTORY_CAP) {
        sceIoRemove(VJO_HISTORY_OLD_PATH);
        sceIoRename(VJO_HISTORY_PATH, VJO_HISTORY_OLD_PATH);
        size = 0;
    }
    fd = sceIoOpen(VJO_HISTORY_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd < 0)
        return;
    if (sceIoWrite(fd, buf, (SceSize)len) == len)
        size += len;
    sceIoClose(fd);
}
