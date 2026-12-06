/* Capture buffer. Allocated when a capture is requested and freed shortly
 * after (or when the game exits), so a running game keeps its memory. */
#include <psp2kern/kernel/sysclib.h>
#include <psp2kern/kernel/sysmem.h>

#include "vjo_kernel.h"

#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

/* Raw A8B8G8R8 rows of the largest region. Plain kernel main memory: only
 * the CPU touches it (the display hook writes it, vjoReadRaw copies it out),
 * so it needs neither physical contiguity nor cache maintenance. */
#define RAW_SIZE ALIGN(VJO_MAX_W * VJO_MAX_H * 4, 0x1000)

int buffers_alloc(void)
{
    void *base = NULL;
    SceUID uid;

    if (g.mem_uid > 0)
        return 0;
    uid = ksceKernelAllocMemBlock("VjoCapture", SCE_KERNEL_MEMBLOCK_TYPE_KERNEL_RW, RAW_SIZE, NULL);
    if (uid < 0) {
        klog("alloc capture buffer (%u KiB) failed 0x%08X", RAW_SIZE >> 10, uid);
        g.alloc_status = VJO_ALLOC_NONE; /* the next request tries again */
        return uid;
    }
    ksceKernelGetMemBlockBase(uid, &base);
    g.mem_uid = uid;
    g.raw = (uint8_t *)base;
    g.alloc_status = VJO_ALLOC_OK;
    klog("capture buffer: %u KiB at %p", RAW_SIZE >> 10, base);
    return 0;
}

void buffers_free(void)
{
    if (g.mem_uid > 0) {
        ksceKernelFreeMemBlock(g.mem_uid);
        klog("capture buffer freed");
    }
    g.mem_uid = 0;
    g.raw = NULL;
    g.alloc_status = VJO_ALLOC_NONE;
}
