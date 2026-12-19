/*
 * Glue between the NV2A front-end (src/nv2a_gl, written against JSRF's fork
 * of the toolkit) and xboxrecomp v0.19, which names a few things differently
 * or does not have them.
 */
#include <stdint.h>
#include <stdlib.h>

/* Memory-watch window for a debug probe in the draw path: unused here. */
uint32_t g_recomp_watch_lo, g_recomp_watch_span;

/* Read only for the front-end's frame report. */
unsigned long g_vblank_count;

/* Which contiguous allocation holds va (0: none), so a render target cached
 * for an address is dropped when the title frees and reuses that memory.
 * v0.19's contiguous arena is a bump allocator without per-block serials:
 * everything below its high-water mark counts as one long-lived block, and
 * the texture cache's content hash catches what that misses. */
uint32_t xbox_ContiguousBlockSerial(uint32_t va);
uint32_t xbox_ContiguousBlockSerial(uint32_t va)
{
    extern uint32_t xbox_ContiguousAllocatedBytes(void);
    uint32_t off = va - 0x80000000u;
    return off < xbox_ContiguousAllocatedBytes() ? 1u : 0u;
}

/* Frame pacing sleeps on the NV2A thread, which is not a guest thread, so it
 * never holds the guest CPU: nothing to drop. */
int  xbox_guest_lock_drop(void);
int  xbox_guest_lock_drop(void) { return 0; }
void xbox_guest_lock_retake(int held);
void xbox_guest_lock_retake(int held) { (void)held; }

/* The toolkit's own NV2A ack thread services the vblank interrupt. */
void xbox_nv2a_vblank_service(void);
void xbox_nv2a_vblank_service(void) { }
