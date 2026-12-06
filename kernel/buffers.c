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
/* Fallback when the full block cannot be had (kernel memory fragmented or
 * short): a quarter of it. capture_copy() then shrinks the capture to half
 * the width and height, so it still works instead of failing with -108. */
#define RAW_SIZE_HALF ALIGN((VJO_MAX_W / 2) * (VJO_MAX_H / 2) * 4, 0x1000)

int buffers_alloc(void)
{
    void *base = NULL;
    SceUID uid;
    uint32_t size;

    if (g.mem_uid > 0)
        return 0;
    size = RAW_SIZE;
    uid = ksceKernelAllocMemBlock("VjoCapture", SCE_KERNEL_MEMBLOCK_TYPE_KERNEL_RW, size, NULL);
    if (uid < 0) {
        klog("alloc capture buffer (%u KiB) failed 0x%08X, trying %u KiB", size >> 10, uid,
             RAW_SIZE_HALF >> 10);
        size = RAW_SIZE_HALF;
        uid = ksceKernelAllocMemBlock("VjoCapture", SCE_KERNEL_MEMBLOCK_TYPE_KERNEL_RW, size, NULL);
        if (uid < 0) {
            klog("alloc capture buffer (%u KiB) failed 0x%08X", size >> 10, uid);
            g.alloc_status = VJO_ALLOC_NONE; /* the next request tries again */
            return uid;
        }
    }
    ksceKernelGetMemBlockBase(uid, &base);
    g.mem_uid = uid;
    g.raw = (uint8_t *)base;
    g.raw_cap = size;
    g.alloc_status = VJO_ALLOC_OK;
    klog("capture buffer: %u KiB at %p", size >> 10, base);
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
    g.raw_cap = 0;
    g.alloc_status = VJO_ALLOC_NONE;
}
