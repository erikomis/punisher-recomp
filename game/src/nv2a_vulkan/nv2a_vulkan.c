/*
 * The NV2A's back half, in Vulkan (Android).
 *
 * The third implementation of the device in nv2a_backend.h, and a port of the
 * Metal one (nv2a_metal/nv2a_metal.m): the same operations in the same order,
 * function by function, so that when the two pictures differ the question is
 * "which of these two functions disagrees". The front half (nv2a_gl.c) is
 * shared; everything here is about how Vulkan does a thing.
 *
 * Shaders. The emitters' NV2A_LANG_VK dialect is GLSL 450 in Metal's data
 * model (nv2a_vsh.c, "Vulkan"): vertices pulled from a storage buffer through
 * the attribute table, a uniform block per stage at the offsets the Metal
 * structs have, c[] in a block of its own. So the buffer code below is
 * Metal's. GLSL becomes SPIR-V on the device with glslang, kept on disk by a
 * hash of the source (spirv-<tag>.dat); pipelines go through a
 * VkPipelineCache kept on disk per driver.
 *
 * Descriptors. Set 0 is the draw's buffers, all of them in the frame's arena:
 * binding 0 the vertices (a whole arena chunk; where vertex 0 is in it
 * goes with the draw, as its first instance), bindings 1-4 c[], Nv2aVU, the attribute table and Nv2aFU as dynamic
 * uniform buffers -- so a draw binds one long-lived set with four offsets
 * and updates no descriptor. Set 1 is the four textures as combined image
 * samplers, from a pool of the frame's own, one set per distinct four.
 *
 * Coordinates. The shaders write D3D-style clip space, z from 0 to w and y
 * up, exactly as for Metal. Vulkan's y runs down, and that is undone by a
 * viewport of NEGATIVE HEIGHT (core since 1.1), not in the shaders: a target
 * holds its top row first, as Metal's does (rt_bottom_up = 0), and scissors,
 * clear rectangles and winding are Metal's as they are.
 *
 * State. Blend, colour mask, the primitive's class and depth clamp are
 * compiled into the pipeline (keyed on program and those, as Metal keys on
 * program and blend; the formats and the sample count are the same for every
 * pipeline of a run); everything else -- cull, winding, topology, depth and
 * stencil tests, bias, scissor -- is dynamic state (Vulkan 1.3), set when it
 * changes. Passes are dynamic rendering: no render-pass or framebuffer
 * objects.
 *
 * Frames. Three in flight, each with its own command pool, upload arena,
 * descriptor pool and fence. Two command buffers are recorded at once: the
 * main one, and an upload one submitted ahead of it that takes texture
 * uploads -- which arrive while a pass is open on the main one. A long frame
 * is also submitted part-way, at a change of target, so the GPU starts on it
 * early (RECOMP_VK_SUBMIT_DRAWS, default 300 draws; 0: never).
 *
 * The window. The host gives an SDL window made with SDL_WINDOW_VULKAN
 * through nv_window_sdl(); the surface is made from it with
 * SDL_Vulkan_CreateSurface, and remade when Android takes it away. A flip
 * draws the frame into the swapchain image (letterboxed, and pre-rotated
 * where the display is) in the frame's own command buffer: no CPU copy.
 *
 * Needs Vulkan 1.3 (dynamic rendering, extended dynamic state): init()
 * returns 0 on anything older. The 1.3 commands are fetched from the device
 * rather than linked, so the library loads on any Android.
 *
 * Structure and several of the Adreno-facing choices (dynamic rendering, the
 * separate upload command buffer, submitting part-way through a frame, the
 * pipeline cache per driver, the BC format check) follow the Vulkan backend
 * of the xboxrecomp "takedawn" branch, src/d3d/nv2a_pb_vulkan.c (MIT,
 * github.com/xenophobentx/xboxrecomp).
 */

#if defined(__ANDROID__)
#  define VK_USE_PLATFORM_ANDROID_KHR 1
#elif defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>   /* Win32 types used by VK_USE_PLATFORM_WIN32_KHR */
#  define VK_USE_PLATFORM_WIN32_KHR 1
#endif
#include <vulkan/vulkan.h>
#if defined(_WIN32)
#  include <SDL.h>
#  include <SDL_vulkan.h>
#else
#  include <SDL2/SDL.h>
#  include <SDL2/SDL_vulkan.h>
#endif
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>
#if !defined(_WIN32) || defined(__MINGW32__)
#  include <unistd.h>    /* truncate(), which MinGW has too */
#endif
#include <pthread.h>

#include "../nv2a_gl/nv2a_backend.h"
#include "../nv2a_gl/nv2a_shader_cache.h"
#include "../nv2a_gl/nv2a_jobs.h"

/*
 * What the host provides (weak: a build without a window still links).
 *
 *   nv_window_sdl()      the SDL_Window the picture goes to, created with
 *                        SDL_WINDOW_VULKAN -- or NULL while there is none.
 *                        Asked at init and again at every flip, so it may
 *                        appear late and may change.
 *   nv_window_visible()  0 while the app is in the background (Android has
 *                        taken the surface away): frames are then drawn but
 *                        not shown.
 *
 * The instance and the surface are made here; the host makes neither.
 */
#if defined(_MSC_VER)
void *nv_window_sdl(void);
int   nv_window_visible(void);
#else
void *nv_window_sdl(void) __attribute__((weak));
int   nv_window_visible(void) __attribute__((weak));
#endif
int   nv2a_wide_scene(void);
float nv2a_wide_aspect(void);

#define NVK_FRAMES        3
#define NVK_ARENA_CHUNK   (8u << 20)
#define NVK_ARENA_CHUNKS  16
#define NVK_KEPT_BLOCK    (16u << 20)
#define NVK_KEPT_BLOCKS   32         /* kept geometry: 16 MB each, made as needed */
#define NVK_VSOURCES      (NVK_ARENA_CHUNKS + NVK_KEPT_BLOCKS)
#define NVK_MAX_VBUF      8200
#define NVK_MAX_TEX       8192
#define NVK_MAX_RT        64
#define NVK_MAX_PROG      4096
#define NVK_PSO_CACHE     16384      /* power of two */
#define NVK_SMP_CACHE     64
#define NVK_MAX_WARM      4096
#define NVK_TEXSET_MAP    2048       /* power of two */
#define NVK_MEM_BLOCK     (32u << 20)
#define NVK_MEM_BLOCKS    512
#define NVK_RT_FORMAT     VK_FORMAT_R8G8B8A8_UNORM

#define LOG(...) fprintf(stderr, "  [VK] " __VA_ARGS__)

static int env_on(const char *n) { const char *v = getenv(n); return v && *v && *v != '0'; }

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* ---- the device ----------------------------------------------------------- */

static VkInstance       g_inst;
static VkPhysicalDevice g_phys;
static VkDevice         g_dev;
static VkQueue          g_queue;
static uint32_t         g_qfam;
static VkPhysicalDeviceProperties       g_props;
static VkPhysicalDeviceMemoryProperties g_memp;
static VkFormat         g_ds_fmt;            /* depth + stencil */
static int              g_has_clamp, g_has_aniso, g_has_bc, g_has_push_desc;
static int              g_is_mali, g_is_adreno, g_is_desktop;
static PFN_vkCmdPushDescriptorSetKHR p_CmdPushDescriptorSetKHR;
static uint32_t         g_ualign = 256;      /* uniform / storage offset alignment */
static VkDescriptorType g_ubo_type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
static VkPipelineCache  g_pcache;
static VkDescriptorSetLayout g_dsl_buf, g_dsl_tex;
static VkPipelineLayout g_pl, g_pl_blit;
static VkDescriptorPool g_buf_pool;          /* the set-0 sets: they live for ever */
/* GPU time: a timestamp as each of a frame's command buffers starts and one
 * as it ends (a frame submitted in parts is idle in between), read when the
 * frame's slot comes round again. */
#define NVK_TS_PAIRS 32
static VkQueryPool      g_qpool;
static double           g_ts_period_ms, g_ms_gpu_busy;
static int              g_ts_reset;


/* Vulkan 1.3's commands, fetched from the device (see the head of the file). */
static void (*p_BeginRendering)(VkCommandBuffer, const VkRenderingInfo *);
static void (*p_EndRendering)(VkCommandBuffer);
static void (*p_SetCullMode)(VkCommandBuffer, VkCullModeFlags);
static void (*p_SetFrontFace)(VkCommandBuffer, VkFrontFace);
static void (*p_SetPrimitiveTopology)(VkCommandBuffer, VkPrimitiveTopology);
static void (*p_SetDepthTestEnable)(VkCommandBuffer, VkBool32);
static void (*p_SetDepthWriteEnable)(VkCommandBuffer, VkBool32);
static void (*p_SetDepthCompareOp)(VkCommandBuffer, VkCompareOp);
static void (*p_SetStencilTestEnable)(VkCommandBuffer, VkBool32);
static void (*p_SetStencilOp)(VkCommandBuffer, VkStencilFaceFlags, VkStencilOp, VkStencilOp,
                              VkStencilOp, VkCompareOp);
static void (*p_SetDepthBiasEnable)(VkCommandBuffer, VkBool32);

/* ---- memory ------------------------------------------------------------------
 *
 * Images are carved out of 32 MB blocks: a driver may allow as few as 4096
 * allocations (maxMemoryAllocationCount) and a level has more textures than
 * that. First fit over a short list of free ranges per block; anything big
 * gets a block of its own. Buffers (few, long-lived) always do. */
typedef struct { VkDeviceSize off, size; } MemRange;
typedef struct {
    VkDeviceMemory mem;
    uint32_t       type;
    VkDeviceSize   size;
    MemRange       fr[128];      /* free ranges, in order, never touching */
    int            nfr, own;     /* own: one allocation, the whole block */
} MemBlock;
/* An allocation: the range taken (the alignment gap in front included, so
 * it comes back whole) and where in it the image is bound. block -1: none. */
typedef struct { int block; VkDeviceSize off, size, bind; } MemRef;
static MemBlock g_mem[NVK_MEM_BLOCKS];
static uint64_t g_mem_total;

static int mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;
    for (i = 0; i < g_memp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_memp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

/* A type with `want` and none of `avoid`. */
static int mem_type_without(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid)
{
    uint32_t i;
    for (i = 0; i < g_memp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_memp.memoryTypes[i].propertyFlags & want) == want
            && !(g_memp.memoryTypes[i].propertyFlags & avoid)) return (int)i;
    return -1;
}

static int mem_block_new(uint32_t type, VkDeviceSize size, int own)
{
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    int i;
    for (i = 0; i < NVK_MEM_BLOCKS; i++) if (!g_mem[i].mem) break;
    if (i == NVK_MEM_BLOCKS) return -1;
    ai.allocationSize = size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(g_dev, &ai, NULL, &g_mem[i].mem) != VK_SUCCESS) { g_mem[i].mem = VK_NULL_HANDLE; return -1; }
    g_mem[i].type = type; g_mem[i].size = size; g_mem[i].own = own;
    g_mem[i].nfr = own ? 0 : 1;
    g_mem[i].fr[0].off = 0; g_mem[i].fr[0].size = size;
    g_mem_total += size;
    return i;
}

static int mem_alloc(const VkMemoryRequirements *rq, MemRef *out)
{
    int type = mem_type(rq->memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), i, k, pass;
    VkDeviceSize al = rq->alignment ? rq->alignment : 1;
    out->block = -1;
    if (type < 0) type = mem_type(rq->memoryTypeBits, 0);
    if (type < 0) return 0;
    if (rq->size > NVK_MEM_BLOCK / 4) {
        i = mem_block_new((uint32_t)type, rq->size, 1);
        if (i < 0) return 0;
        out->block = i; out->off = 0; out->size = rq->size; out->bind = 0;
        return 1;
    }
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < NVK_MEM_BLOCKS; i++) {
            MemBlock *b = &g_mem[i];
            if (!b->mem || b->own || b->type != (uint32_t)type) continue;
            for (k = 0; k < b->nfr; k++) {
                VkDeviceSize start = (b->fr[k].off + al - 1) / al * al;
                VkDeviceSize take = start + rq->size - b->fr[k].off;
                if (take > b->fr[k].size) continue;
                out->block = i; out->off = b->fr[k].off; out->size = take; out->bind = start;
                b->fr[k].off += take; b->fr[k].size -= take;
                if (!b->fr[k].size) {
                    memmove(&b->fr[k], &b->fr[k + 1], (size_t)(b->nfr - k - 1) * sizeof b->fr[0]);
                    b->nfr--;
                }
                return 1;
            }
        }
        if (mem_block_new((uint32_t)type, NVK_MEM_BLOCK, 0) < 0) return 0;
    }
    return 0;
}

static void mem_free(MemRef *r)
{
    MemBlock *b;
    int k;
    if (r->block < 0) return;
    b = &g_mem[r->block];
    r->block = -1;
    if (b->own) {
        vkFreeMemory(g_dev, b->mem, NULL);
        g_mem_total -= b->size;
        b->mem = VK_NULL_HANDLE;
        return;
    }
    /* Back into the list, in order, joined to the ranges it touches. */
    for (k = 0; k < b->nfr; k++) if (b->fr[k].off > r->off) break;
    if (k > 0 && b->fr[k - 1].off + b->fr[k - 1].size == r->off) {
        b->fr[k - 1].size += r->size;
        if (k < b->nfr && b->fr[k - 1].off + b->fr[k - 1].size == b->fr[k].off) {
            b->fr[k - 1].size += b->fr[k].size;
            memmove(&b->fr[k], &b->fr[k + 1], (size_t)(b->nfr - k - 1) * sizeof b->fr[0]);
            b->nfr--;
        }
    } else if (k < b->nfr && r->off + r->size == b->fr[k].off) {
        b->fr[k].off = r->off; b->fr[k].size += r->size;
    } else if (b->nfr < (int)(sizeof b->fr / sizeof b->fr[0])) {
        memmove(&b->fr[k + 1], &b->fr[k], (size_t)(b->nfr - k) * sizeof b->fr[0]);
        b->fr[k].off = r->off; b->fr[k].size = r->size;
        b->nfr++;
    }   /* else: the list is full, and this range is lost to the block */
}

/* A buffer the CPU writes (or reads back when host_read != 0), mapped for good.
 *
 * - GPU-read / CPU-write (arenas, kept geometry, index/staging buffers):
 *   prefer DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT (ReBAR/SAM on Windows
 *   desktop GPUs and unified memory on Android SoCs), then write-combined
 *   HOST_VISIBLE | HOST_COHERENT (faster over PCIe than HOST_CACHED).
 * - CPU-readback (host_read != 0): prefer HOST_CACHED so CPU reads are cached. */
static int buffer_new_ex(VkDeviceSize size, VkBufferUsageFlags usage, int host_read,
                         VkBuffer *buf, VkDeviceMemory *mem, void **map)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements rq;
    int type = -1;
    bi.size = size; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g_dev, &bi, NULL, buf) != VK_SUCCESS) return 0;
    vkGetBufferMemoryRequirements(g_dev, *buf, &rq);
    if (host_read) {
        type = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                           | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                           | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    } else {
        type = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
                                           | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                           | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (type < 0)
        type = mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    ai.allocationSize = rq.size; ai.memoryTypeIndex = (uint32_t)type;
    if (type >= 0 && vkAllocateMemory(g_dev, &ai, NULL, mem) != VK_SUCCESS) {
        /* Without Resizable BAR the video memory the CPU can write is one
         * 256 MB window shared by every program on the PC, and others (a
         * browser, a launcher, an overlay) may have taken it all: then the
         * plain system memory the GPU reads over PCIe, a little slower. */
        int sys = mem_type_without(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                   | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        static int said;
        if (!said++)
            LOG("no room in the video memory the CPU writes (memory type %d): system memory instead\n", type);
        type = sys;
        ai.memoryTypeIndex = (uint32_t)type;
        if (type >= 0 && vkAllocateMemory(g_dev, &ai, NULL, mem) != VK_SUCCESS) type = -1;
    }
    if (type < 0) {
        vkDestroyBuffer(g_dev, *buf, NULL); *buf = VK_NULL_HANDLE; return 0;
    }
    vkBindBufferMemory(g_dev, *buf, *mem, 0);
    if (vkMapMemory(g_dev, *mem, 0, VK_WHOLE_SIZE, 0, map) != VK_SUCCESS) {
        vkDestroyBuffer(g_dev, *buf, NULL); vkFreeMemory(g_dev, *mem, NULL);
        *buf = VK_NULL_HANDLE; return 0;
    }
    return 1;
}

static int buffer_new(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *buf,
                      VkDeviceMemory *mem, void **map)
{
    return buffer_new_ex(size, usage, 0, buf, mem, map);
}

/* An image and a view of all of it. */
static int image_new(uint32_t w, uint32_t h, VkFormat fmt, uint32_t levels, int samples,
                     VkImageUsageFlags usage, VkImageAspectFlags aspect,
                     VkImage *img, VkImageView *view, MemRef *mem)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryRequirements rq;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt;
    ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
    ci.mipLevels = levels; ci.arrayLayers = 1;
    ci.samples = (VkSampleCountFlagBits)samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    *img = VK_NULL_HANDLE; *view = VK_NULL_HANDLE; mem->block = -1;
    if (vkCreateImage(g_dev, &ci, NULL, img) != VK_SUCCESS) { *img = VK_NULL_HANDLE; return 0; }
    vkGetImageMemoryRequirements(g_dev, *img, &rq);
    if (!mem_alloc(&rq, mem)
        || vkBindImageMemory(g_dev, *img, g_mem[mem->block].mem, mem->bind) != VK_SUCCESS) {
        vkDestroyImage(g_dev, *img, NULL); *img = VK_NULL_HANDLE;
        mem_free(mem);
        return 0;
    }
    vi.image = *img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = levels; vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g_dev, &vi, NULL, view) != VK_SUCCESS) {
        vkDestroyImage(g_dev, *img, NULL); *img = VK_NULL_HANDLE; *view = VK_NULL_HANDLE;
        mem_free(mem);
        return 0;
    }
    return 1;
}

/* ---- handles: textures, targets, programs ---------------------------------- */

typedef struct {
    VkImage       img;
    VkImageView   view;
    VkSampler     smp;
    MemRef        mem;
    VkImageLayout layout;      /* as the main command buffer will find it */
    VkFormat      fmt;
    uint32_t      w, h, levels;
    int           used;
} NvkTex;
static NvkTex   g_tex[NVK_MAX_TEX];
static uint32_t g_tex_hint;

typedef struct {
    uint32_t    color;         /* texture handle of the picture (one sample) */
    VkImage     ds;            /* depth + stencil, at the target's samples */
    VkImageView dsv;
    MemRef      dsmem;
    /* Multisampled (samples()): the colour drawn into, resolved into `color`
     * as every pass ends. VK_NULL_HANDLE when not. */
    VkImage     mscol;
    VkImageView mscolv;
    MemRef      msmem;
    int         flat;
    uint32_t    pw, ph;
    int         used;
} NvkRT;
static NvkRT    g_rt[NVK_MAX_RT];
static uint32_t g_cur_rt;
static int      g_samples = 1;

/* A program's shaders being compiled on a builder (nv2a_jobs.h). Kept with
 * the program until its slot is used again: a pipeline job that waited for
 * it reads vs and fs from here. */
typedef struct {
    Nv2aJob        hdr;
    char          *vsrc, *fsrc;  /* the program's to free when collected */
    const char    *what;
    VkShaderModule vs, fs;       /* the results */
    double         ms;
} NvkProgJob;

typedef struct {
    VkShaderModule vs, fs;
    NvkProgJob job;            /* while `pending`: being compiled */
    int      pending, failed;
    uint64_t uses;             /* bit per Nv2aUniformId the source reads */
    uint64_t skey;             /* the shader cache's key for its sources, 0 none */
    uint32_t sid;              /* the renderer's key for the state it was made from */
    uint32_t gen;              /* changes each time the slot is reused */
    int      own;              /* the modules are this slot's to destroy */
    int      used;
} NvkProg;
static NvkProg  g_prog[NVK_MAX_PROG];
static uint32_t g_prog_gen;
static uint32_t g_cur_prog;

typedef struct { uint64_t key; VkPipeline pso; } NvkPso;
static NvkPso g_pso[NVK_PSO_CACHE];

typedef struct { uint32_t key; VkSampler smp; } NvkSmp;
static NvkSmp g_smp[NVK_SMP_CACHE];
static int    g_nsmp;

static uint32_t g_snap_tex;              /* target_snapshot()'s copy */
static uint32_t g_black;                 /* what an unbound stage samples */

/* ---- per-draw state ----------------------------------------------------------- */

static Nv2aRenderState g_rs;
static uint32_t g_bound[4];

static uint8_t  *g_vu, *g_fu;            /* the two uniform structs */
static uint8_t  *g_vu_sent, *g_fu_sent;  /* as last copied into the arena */
static uint32_t  g_vu_size, g_fu_size;
static uint32_t  g_uoff[NV2A_U_COUNT], g_ustride[NV2A_U_COUNT];   /* each uniform's place in them */
static uint8_t   g_uok[NV2A_U_COUNT];
static float     g_consts[NV2A_VSH_NUM_CONSTS][4];
static int       g_consts_dirty = 1;
static Nv2aMslAttrTable g_attr, g_attr_sent;
static float     g_generic[16][4];
static int       g_vchunk = -1;          /* where the vertices are: an arena chunk of
                                          * this frame's, or NVK_ARENA_CHUNKS + a block
                                          * of kept geometry */
static uint32_t  g_vbase;                /* ...and where vertex 0 is in it, in floats:
                                          * the shader's gl_InstanceIndex */
/* The bytes of each uniform struct written since it was last compared with
 * the copy in the arena: [lo, hi). Only those are compared -- the structs are
 * kilobytes, and most draws write a few values that have not changed. */
static uint64_t  g_n_u_same, g_n_u_conly, g_n_u_vonly;
static uint32_t  g_vu_lo = 0xFFFFFFFFu, g_vu_hi, g_fu_lo = 0xFFFFFFFFu, g_fu_hi;
static void u_touch(int frag, uint32_t off, uint32_t n)
{
    if (frag) { if (off < g_fu_lo) g_fu_lo = off; if (off + n > g_fu_hi) g_fu_hi = off + n; }
    else      { if (off < g_vu_lo) g_vu_lo = off; if (off + n > g_vu_hi) g_vu_hi = off + n; }
}
static int       g_uchunk = -1;          /* ...and the one holding the uniforms */
static uint32_t  g_off_c, g_off_vu, g_off_at, g_off_fu;   /* where, in g_uchunk */

static VkBuffer       g_fan;             /* 0,1,2, 0,2,3, ... */
static VkDeviceMemory g_fan_mem;
static uint32_t       g_fan_verts;

/* What the open pass has been given, so a draw sets only what changed. */
static struct {
    VkPipeline pso;
    int      cull, wind, topo;
    int      dt, dw, dfunc, st;
    uint32_t sfunc, sops, srmask, swmask, sref;
    int      bias_en;
    float    bias_u, bias_f;
    VkRect2D sc;
    VkDescriptorSet set0;
    uint32_t dyn[4];
    uint32_t tex[4];
    VkBuffer ibuf;
    uint32_t ioff;
    VkIndexType itype;
    int      valid;
} E;

static struct { unsigned mask; float rgba[4]; float depth; uint32_t stencil; } g_pending_clear;
static int g_zrev;

static uint64_t g_n_draws, g_n_passes, g_n_frames, g_n_rect_clears, g_n_load_clears, g_n_submits;
static uint32_t g_n_progs, g_n_psos, g_n_tex, g_n_readbacks, g_n_snapshots;
static uint64_t g_arena_peak, g_n_presented, g_n_hidden, g_n_no_image, g_n_texsets;
static double   g_ms_compile, g_ms_pso, g_ms_pso_max, g_ms_gpu_wait;
/* What a frame is made of, said every 600 frames -- and with
 * RECOMP_VK_TIMING=1 where its time goes in here: two clock readings a call,
 * which at several thousand draws a frame is itself a tenth of the frame, so
 * not unless asked. */
static int      g_timing;
#define T0()    double t0_ = g_timing ? now_ms() : 0.0
#define TADD(v) do { if (g_timing) (v) += now_ms() - t0_; } while (0)
static double   g_t_verts, g_t_draw, g_t_submit, g_t_acquire;
static uint64_t g_t_draws0, g_t_passes0, g_t_arena, g_t_rect0, g_t_sub0;
static uint32_t g_t_rb0, g_t_snap0;
static double   g_t_busy0, g_t_wait0, g_t_last;


/* ---- frames --------------------------------------------------------------------- */

typedef struct { VkImage img; VkImageView view; MemRef mem; VkBuffer buf; VkDeviceMemory bmem;
                 uint32_t kblock1, koff, ksize;      /* a range of kept geometry (block + 1) */
} Garbage;
static void kept_free(uint32_t block, uint32_t off, uint32_t size);

typedef struct {
    VkCommandPool   pool;
    VkCommandBuffer cb[64];
    uint32_t        ncb, cb_used;
    VkFence         fence;
    int             pending;             /* the fence was submitted */
    uint32_t        ts_n;                /* timestamp pairs written (g_qpool) */
    int             ts_open;             /* the current buffer has its first */
    VkSemaphore     sem_acq, sem_done;   /* the swapchain image's, for a flip */
    /* the arena */
    struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; uint32_t size; } chunk[NVK_ARENA_CHUNKS];
    uint32_t        nchunk, cur, pos;
    uint64_t        used;
    VkDescriptorSet set0[NVK_VSOURCES][NVK_ARENA_CHUNKS];       /* [vertices][uniforms] */
    /* the texture sets */
    VkDescriptorPool tpool[8];
    uint32_t        ntpool, tpool_cur;
    /* what was let go while this frame might still be using it */
    Garbage        *junk;
    uint32_t        njunk, junk_cap;
} NvkFrame;
static NvkFrame g_frame[NVK_FRAMES];
static uint32_t g_slot;
static uint32_t g_frame_serial;          /* one more for each frame begun */
static int      g_frame_open;
static VkCommandBuffer g_cb, g_up;       /* main and upload, while recording */
static int      g_in_pass;
static VkFence  g_wait_fence;
/* Android mobile tilers: submit at 1500 draws to cut kgsl/Mali ioctls and tile
 * flushes (5x fewer submits than 300); desktop Windows/Linux: 0 (one submit/frame). */
#if defined(__ANDROID__)
static uint32_t g_draws_since_submit, g_submit_every = 1500;
#else
static uint32_t g_draws_since_submit, g_submit_every = 0;
#endif

static struct { uint32_t t[4]; VkDescriptorSet set; } g_tsmap[NVK_TEXSET_MAP];

static void junk_add(const Garbage *g)
{
    NvkFrame *f = &g_frame[g_slot];
    if (f->njunk == f->junk_cap) {
        uint32_t cap = f->junk_cap ? f->junk_cap * 2 : 64;
        Garbage *n = (Garbage *)realloc(f->junk, cap * sizeof *n);
        if (!n) return;                  /* leaked rather than freed in use */
        f->junk = n; f->junk_cap = cap;
    }
    f->junk[f->njunk++] = *g;
}

static void junk_collect(NvkFrame *f)
{
    uint32_t i;
    for (i = 0; i < f->njunk; i++) {
        Garbage *g = &f->junk[i];
        if (g->view) vkDestroyImageView(g_dev, g->view, NULL);
        if (g->img)  vkDestroyImage(g_dev, g->img, NULL);
        mem_free(&g->mem);
        if (g->buf)  vkDestroyBuffer(g_dev, g->buf, NULL);
        if (g->bmem) vkFreeMemory(g_dev, g->bmem, NULL);
        if (g->kblock1) kept_free(g->kblock1 - 1, g->koff, g->ksize);
    }
    f->njunk = 0;
}

static void junk_image(VkImage img, VkImageView view, MemRef mem)
{
    Garbage g;
    memset(&g, 0, sizeof g);
    g.img = img; g.view = view; g.mem = mem;
    if (img || view) junk_add(&g);
}

/* `n` bytes in this frame's arena, aligned to 256: the chunk and offset. */
static void *arena_alloc(uint32_t n, int *chunk, uint32_t *off)
{
    NvkFrame *a = &g_frame[g_slot];
    uint32_t al = g_ualign > 256 ? g_ualign : 256;
    uint32_t need = (n + al - 1) / al * al;
    for (;;) {
        if (a->cur < a->nchunk) {
            if (a->pos + need <= a->chunk[a->cur].size) {
                *chunk = (int)a->cur;
                *off = a->pos;
                a->pos += need;
                a->used += need;
                if (a->used > g_arena_peak) g_arena_peak = a->used;
                return a->chunk[a->cur].map + *off;
            }
            a->cur++;
            a->pos = 0;
            continue;
        }
        if (a->nchunk >= NVK_ARENA_CHUNKS) {
            static int said;
            if (!said++) LOG("frame arena full (%u chunks)\n", a->nchunk);
            return NULL;
        }
        {
            uint32_t sz = need > NVK_ARENA_CHUNK ? need : NVK_ARENA_CHUNK;
            void *map = NULL;
            if (!buffer_new(sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
                                | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            &a->chunk[a->nchunk].buf, &a->chunk[a->nchunk].mem, &map))
                return NULL;
            a->chunk[a->nchunk].map = (uint8_t *)map;
            a->chunk[a->nchunk].size = sz;
            a->nchunk++;
        }
    }
}

static VkCommandBuffer cb_new(void)
{
    NvkFrame *f = &g_frame[g_slot];
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkCommandBuffer cb;
    if (f->cb_used == f->ncb) {
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        if (f->ncb == sizeof f->cb / sizeof f->cb[0]) {
            /* More submits in one frame than there are buffers (a burst of
             * read-backs): only when nothing is being recorded can the pool
             * be started again. */
            if (g_cb || g_up) return VK_NULL_HANDLE;
            vkQueueWaitIdle(g_queue);
            vkResetCommandPool(g_dev, f->pool, 0);
            f->cb_used = 0;
        } else {
            ai.commandPool = f->pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
            if (vkAllocateCommandBuffers(g_dev, &ai, &f->cb[f->ncb]) != VK_SUCCESS) return VK_NULL_HANDLE;
            f->ncb++;
        }
    }
    cb = f->cb[f->cb_used++];
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

/* A command buffer to record into. The first one of a frame waits until the
 * frame that last used this slot has finished on the GPU, and then takes back
 * everything that frame was holding. */
static void frame_begin(void)
{
    if (g_cb) return;
    if (!g_frame_open) {
        NvkFrame *f;
        uint32_t i;
        g_slot = (g_slot + 1) % NVK_FRAMES;
        f = &g_frame[g_slot];
        if (f->pending) {
            double t0 = now_ms();
            vkWaitForFences(g_dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
            g_ms_gpu_wait += now_ms() - t0;
            f->pending = 0;
        }
        if (f->ts_n && g_qpool) {
            uint64_t ts[NVK_TS_PAIRS * 2];
            uint32_t k;
            if (vkGetQueryPoolResults(g_dev, g_qpool, g_slot * NVK_TS_PAIRS * 2, f->ts_n * 2, sizeof ts, ts, 8,
                                      VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                for (k = 0; k < f->ts_n; k++)
                    if (ts[k * 2 + 1] > ts[k * 2])
                        g_ms_gpu_busy += (double)(ts[k * 2 + 1] - ts[k * 2]) * g_ts_period_ms;
        }
        f->ts_n = 0; f->ts_open = 0;
        g_ts_reset = 1;
        vkResetFences(g_dev, 1, &f->fence);
        vkResetCommandPool(g_dev, f->pool, 0);
        f->cb_used = 0;
        if (!g_has_push_desc) {
            for (i = 0; i < f->ntpool; i++) vkResetDescriptorPool(g_dev, f->tpool[i], 0);
            f->tpool_cur = 0;
            memset(g_tsmap, 0, sizeof g_tsmap);
        }
        junk_collect(f);
        f->cur = 0; f->pos = 0; f->used = 0;
        g_frame_open = 1;
        g_frame_serial++;
        g_consts_dirty = 1;          /* last frame's copies are in another slot */
        g_vchunk = -1;
        g_uchunk = -1;
    }
    if (g_up && g_frame[g_slot].cb_used == sizeof g_frame[0].cb / sizeof g_frame[0].cb[0]) return;
    g_cb = cb_new();
    if (g_cb && g_qpool) {
        NvkFrame *f = &g_frame[g_slot];
        if (g_ts_reset) {
            vkCmdResetQueryPool(g_cb, g_qpool, g_slot * NVK_TS_PAIRS * 2, NVK_TS_PAIRS * 2);
            g_ts_reset = 0;
        }
        if (f->ts_n < NVK_TS_PAIRS) {
            vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_qpool,
                                g_slot * NVK_TS_PAIRS * 2 + f->ts_n * 2);
            f->ts_open = 1;
        }
    }
}

static VkCommandBuffer upload_cb(void)
{
    frame_begin();
    if (!g_up) g_up = cb_new();
    return g_up;
}

/* ---- image layouts ---------------------------------------------------------------- */

static void layout_info(VkImageLayout l, VkAccessFlags *acc, VkPipelineStageFlags *stage)
{
    switch (l) {
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *acc = VK_ACCESS_TRANSFER_WRITE_BIT; *stage = VK_PIPELINE_STAGE_TRANSFER_BIT; break;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *acc = VK_ACCESS_TRANSFER_READ_BIT; *stage = VK_PIPELINE_STAGE_TRANSFER_BIT; break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *acc = VK_ACCESS_SHADER_READ_BIT; *stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; break;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *acc = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        *stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *acc = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        *stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT; break;
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
        *acc = 0; *stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT; break;
    default:
        *acc = 0; *stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; break;
    }
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, uint32_t level,
                    uint32_t nlevels, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    VkPipelineStageFlags s0, s1;
    layout_info(from, &b.srcAccessMask, &s0);
    layout_info(to, &b.dstAccessMask, &s1);
    b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.baseMipLevel = level; b.subresourceRange.levelCount = nlevels;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cb, s0, s1, 0, 0, NULL, 0, NULL, 1, &b);
}

/* A texture's whole image to `to`, in the main command buffer. */
static void tex_layout(NvkTex *t, VkImageLayout to)
{
    if (t->layout == to) return;
    barrier(g_cb, t->img, VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, t->layout, to);
    t->layout = to;
}

/* ---- passes --------------------------------------------------------------------------- */

static int rt_ok(uint32_t h) { return h && h <= NVK_MAX_RT && g_rt[h - 1].used; }
static int tex_ok(uint32_t h) { return h && h <= NVK_MAX_TEX && g_tex[h - 1].used; }

/* End the open pass. Leave the target's colour image in
 * COLOR_ATTACHMENT_OPTIMAL so consecutive passes on it keep GPU framebuffer
 * compression (UBWC/AFBC/DCC) intact; ensure_bound_textures_readable() and
 * window_draw() transition it to SHADER_READ_ONLY_OPTIMAL only when sampled. */
static void enc_end(void)
{
    if (g_in_pass) {
        p_EndRendering(g_cb);
        g_in_pass = 0;
    }
    E.valid = 0;
    E.ibuf = VK_NULL_HANDLE;
}

/* The swapchain image a flip has drawn into, waiting for the frame's submit. */
static struct { int on; uint32_t index; } g_flip;
static void window_present(void);

/* Submit what is recorded: the uploads, then the frame. At the end of a
 * frame the slot's fence goes with it; in the middle of one (a read-back, a
 * long frame) the frame carries on into new command buffers and keeps its
 * slot. */
static void submit(int end_of_frame, int wait)
{
    NvkFrame *f = &g_frame[g_slot];
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkCommandBuffer cbs[2];
    VkPipelineStageFlags wstage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkFence fence = VK_NULL_HANDLE;
    VkResult r;
    uint32_t n = 0;

    enc_end();
    if (!g_cb && !g_up) {
        if (end_of_frame) g_frame_open = 0;
        return;
    }
    if (g_cb && f->ts_open) {
        vkCmdWriteTimestamp(g_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qpool,
                            g_slot * NVK_TS_PAIRS * 2 + f->ts_n * 2 + 1);
        f->ts_n++;
        f->ts_open = 0;
    }
    if (g_up) { vkEndCommandBuffer(g_up); cbs[n++] = g_up; }
    if (g_cb) { vkEndCommandBuffer(g_cb); cbs[n++] = g_cb; }
    si.commandBufferCount = n; si.pCommandBuffers = cbs;
    if (g_flip.on) {
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &f->sem_acq; si.pWaitDstStageMask = &wstage;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &f->sem_done;
    }
    if (end_of_frame) { fence = f->fence; f->pending = 1; }
    else if (wait) fence = g_wait_fence;
    r = vkQueueSubmit(g_queue, 1, &si, fence);
    if (r != VK_SUCCESS) {
        static int said;
        if (said++ < 5) LOG("submit failed (%d)\n", (int)r);
        if (end_of_frame) f->pending = 0;
        g_flip.on = 0;
    } else if (wait) {
        vkWaitForFences(g_dev, 1, &fence, VK_TRUE, UINT64_MAX);
        if (!end_of_frame) vkResetFences(g_dev, 1, &g_wait_fence);
    }
    g_n_submits++;
    g_cb = g_up = VK_NULL_HANDLE;
    g_draws_since_submit = 0;
    if (g_flip.on) window_present();
    if (end_of_frame) g_frame_open = 0;
}

/* Open a pass on the bound target, loading what it holds -- or clearing, for
 * a full clear that arrived first. */
static int enc_begin(void)
{
    NvkRT *rt;
    NvkTex *ct;
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO }, sa;
    VkViewport vp;
    unsigned clear;

    if (g_in_pass) return 1;
    if (!rt_ok(g_cur_rt)) return 0;
    rt = &g_rt[g_cur_rt - 1];
    if (rt->flat) return 0;
    frame_begin();
    if (!g_cb) return 0;
    ct = &g_tex[rt->color - 1];
    tex_layout(ct, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    clear = g_pending_clear.mask;
    if (rt->mscol) {
        /* Multisampled: drawn into its samples, which are kept for the next
         * pass on it, and resolved into its picture as each pass ends. */
        ca.imageView = rt->mscolv;
        ca.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        ca.resolveImageView = ct->view;
        ca.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    } else {
        ca.imageView = ct->view;
    }
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = (clear & 1) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    memcpy(ca.clearValue.color.float32, g_pending_clear.rgba, sizeof g_pending_clear.rgba);
    da.imageView = rt->dsv;
    da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    da.clearValue.depthStencil.depth = g_pending_clear.depth;
    da.clearValue.depthStencil.stencil = g_pending_clear.stencil & 0xFFu;
    sa = da;
    da.loadOp = (clear & 2) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    sa.loadOp = (clear & 4) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    g_pending_clear.mask = 0;

    ri.renderArea.extent.width = rt->pw; ri.renderArea.extent.height = rt->ph;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    ri.pDepthAttachment = &da; ri.pStencilAttachment = &sa;
    p_BeginRendering(g_cb, &ri);
    /* y up in clip space, rows top-down in memory: a negative height. */
    vp.x = 0.0f; vp.y = (float)rt->ph; vp.width = (float)rt->pw; vp.height = -(float)rt->ph;
    vp.minDepth = 0.0f; vp.maxDepth = 1.0f;
    vkCmdSetViewport(g_cb, 0, 1, &vp);
    g_in_pass = 1;
    E.valid = 0;
    E.ibuf = VK_NULL_HANDLE;
    g_n_passes++;
    return 1;
}

static void flush_pending_clear(void);

/* ---- textures ------------------------------------------------------------------------- */

/* With textures made in order with the draws (the device thread's async
 * textures, mt_tex_new) the walker hands out handles above this itself, and
 * this thread's own (targets, the snapshot, black) come from below it. */
#define NVK_TEX_SPLIT 1024
static int g_tex_split;                  /* set once, before the device thread starts */

static uint32_t tex_slot(void)
{
    uint32_t i, n = g_tex_split ? NVK_TEX_SPLIT : NVK_MAX_TEX;
    for (i = 0; i < n; i++) {
        uint32_t k = (g_tex_hint + i) % n;
        if (!g_tex[k].used) { g_tex_hint = k + 1; return k + 1; }
    }
    LOG("out of texture handles\n");
    return 0;
}

static VkSampler sampler_for(const Nv2aSampler *s)
{
    static const VkSamplerAddressMode wrap[3] = {
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT };
    uint32_t key = (uint32_t)s->min_linear | (uint32_t)s->mag_linear << 1
                 | (uint32_t)(s->mip & 3) << 2 | (uint32_t)(s->wrap_s & 3) << 4
                 | (uint32_t)(s->wrap_t & 3) << 6 | (uint32_t)s->aniso << 8;
    VkSamplerCreateInfo d = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    VkSampler smp;
    int i;
    for (i = 0; i < g_nsmp; i++) if (g_smp[i].key == key) return g_smp[i].smp;
    d.minFilter = s->min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    d.magFilter = s->mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    d.mipmapMode = s->mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    d.maxLod = s->mip ? VK_LOD_CLAMP_NONE : 0.0f;       /* no mip: level 0 only */
    d.addressModeU = wrap[s->wrap_s < 3 ? s->wrap_s : 0];
    d.addressModeV = wrap[s->wrap_t < 3 ? s->wrap_t : 0];
    d.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (s->mip && s->aniso > 1 && g_has_aniso) {
        float mx = g_props.limits.maxSamplerAnisotropy;
        d.anisotropyEnable = VK_TRUE;
        d.maxAnisotropy = (float)(s->aniso > 16 ? 16 : s->aniso);
        if (d.maxAnisotropy > mx) d.maxAnisotropy = mx;
    }
    if (vkCreateSampler(g_dev, &d, NULL, &smp) != VK_SUCCESS) return g_nsmp ? g_smp[0].smp : VK_NULL_HANDLE;
    /* Samplers are never destroyed (a set in flight may name one); past the
     * table they are simply not shared. There are only a few hundred
     * possible. */
    if (g_nsmp < NVK_SMP_CACHE) { g_smp[g_nsmp].key = key; g_smp[g_nsmp].smp = smp; g_nsmp++; }
    return smp;
}

static uint32_t full_chain(uint32_t w, uint32_t h)
{
    uint32_t n = 1;
    while (w > 1 || h > 1) { w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1; n++; }
    return n;
}

/* Texels (or blocks) for `given` levels, one after another in `data`, into
 * a new image -- through the frame's arena and the upload command buffer,
 * which is submitted ahead of the draws that sample it. With `makemips`, the
 * levels after the first are made here by halving. */
static int tex_upload(NvkTex *t, const void *data, uint32_t given, uint32_t bsz, int makemips)
{
    VkCommandBuffer up = upload_cb();
    VkBufferImageCopy reg[16];
    uint32_t l, wl, hl, total = 0, pos = 0, off = 0;
    int chunk = 0;
    uint8_t *dst;
    if (!up) return 0;
    if (given > 16) given = 16;
    for (l = 0, wl = t->w, hl = t->h; l < given; l++) {
        total += bsz ? ((wl + 3) / 4) * ((hl + 3) / 4) * bsz : wl * hl * 4;
        wl = wl > 1 ? wl / 2 : 1; hl = hl > 1 ? hl / 2 : 1;
    }
    dst = (uint8_t *)arena_alloc(total, &chunk, &off);
    if (!dst) return 0;
    memcpy(dst, data, total);
    memset(reg, 0, sizeof reg);
    for (l = 0, wl = t->w, hl = t->h; l < given; l++) {
        reg[l].bufferOffset = off + pos;
        reg[l].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        reg[l].imageSubresource.mipLevel = l; reg[l].imageSubresource.layerCount = 1;
        reg[l].imageExtent.width = wl; reg[l].imageExtent.height = hl; reg[l].imageExtent.depth = 1;
        pos += bsz ? ((wl + 3) / 4) * ((hl + 3) / 4) * bsz : wl * hl * 4;
        wl = wl > 1 ? wl / 2 : 1; hl = hl > 1 ? hl / 2 : 1;
    }
    barrier(up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(up, g_frame[g_slot].chunk[chunk].buf, t->img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, given, reg);
    if (makemips && t->levels > 1) {
        int32_t sw = (int32_t)t->w, sh = (int32_t)t->h;
        for (l = 1; l < t->levels; l++) {
            VkImageBlit bl;
            int32_t dw = sw > 1 ? sw / 2 : 1, dh = sh > 1 ? sh / 2 : 1;
            memset(&bl, 0, sizeof bl);
            barrier(up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, l - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            bl.srcSubresource.aspectMask = bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bl.srcSubresource.layerCount = bl.dstSubresource.layerCount = 1;
            bl.srcSubresource.mipLevel = l - 1; bl.dstSubresource.mipLevel = l;
            bl.srcOffsets[1].x = sw; bl.srcOffsets[1].y = sh; bl.srcOffsets[1].z = 1;
            bl.dstOffsets[1].x = dw; bl.dstOffsets[1].y = dh; bl.dstOffsets[1].z = 1;
            vkCmdBlitImage(up, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
            barrier(up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, l - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            sw = dw; sh = dh;
        }
        barrier(up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, t->levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        barrier(up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return 1;
}

/* How many levels a texture made by tex_new has, and how many of them its
 * texels hold (the rest made by halving): what mt_tex_new copies. */
static uint32_t tex_levels(uint32_t w, uint32_t h, const void *rgba, const Nv2aSampler *s,
                           uint32_t *given_levels)
{
    uint32_t full = full_chain(w, h), lv;
    int given = s->mip && s->levels > 1 && rgba;        /* the title's own chain */
    lv = !s->mip ? 1 : (given && s->levels < full) ? s->levels : full;
    if (!rgba) lv = 1;
    if (given_levels) *given_levels = !rgba ? 0 : given ? (lv > 16 ? 16 : lv) : 1;
    return lv;
}

static uint32_t tex_make(uint32_t hnd, uint32_t w, uint32_t h, const void *rgba, const Nv2aSampler *s);
static uint32_t vk_tex_new(uint32_t w, uint32_t h, const void *rgba, const Nv2aSampler *s)
{
    uint32_t hnd;
    if (!w || !h) return 0;
    hnd = tex_slot();
    if (!hnd) return 0;
    return tex_make(hnd, w, h, rgba, s);
}

/* tex_new into handle `hnd`, which is free. */
static uint32_t tex_make(uint32_t hnd, uint32_t w, uint32_t h, const void *rgba, const Nv2aSampler *s)
{
    uint32_t full;
    NvkTex *t;
    int given;
    if (!hnd || hnd > NVK_MAX_TEX || g_tex[hnd - 1].used) return 0;
    t = &g_tex[hnd - 1];
    memset(t, 0, sizeof *t);
    given = s->mip && s->levels > 1 && rgba;        /* the title's own chain */
    full = full_chain(w, h);
    t->w = w; t->h = h; t->fmt = NVK_RT_FORMAT;
    t->levels = !s->mip ? 1 : (given && s->levels < full) ? s->levels : full;
    if (!rgba) t->levels = 1;
    if (!image_new(w, h, t->fmt, t->levels, 1,
                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT, &t->img, &t->view, &t->mem))
        return 0;
    t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (rgba) {
        if (!tex_upload(t, rgba, given ? t->levels : 1, 0, !given)) {
            junk_image(t->img, t->view, t->mem);
            return 0;
        }
    } else {
        VkCommandBuffer up = upload_cb();
        if (up) barrier(up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    t->smp = sampler_for(s);
    t->used = 1;
    g_n_tex++;
    return hnd;
}

/* DXT as the title stored it (tex_new_dxt), where the GPU samples BC1-3
 * itself. Qualcomm's own driver usually does not (Mesa's Turnip does): then
 * this returns 0 and the front half decodes them for tex_new, as it does for
 * a size that is not whole blocks or a chain the device would have to make.
 * RECOMP_VK_DXT=0: always decoded. */
static int bc_ok(void)
{
    static int ok = -1;
    if (ok < 0) {
        static const VkFormat f[3] = { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK,
                                       VK_FORMAT_BC3_UNORM_BLOCK };
        const char *v = getenv("RECOMP_VK_DXT");
        int i;
        ok = g_has_bc && !(v && v[0] == '0');
        for (i = 0; ok && i < 3; i++) {
            VkFormatProperties fp;
            VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                                      | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT
                                      | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            vkGetPhysicalDeviceFormatProperties(g_phys, f[i], &fp);
            if ((fp.optimalTilingFeatures & need) != need) ok = 0;
        }
        LOG("DXT textures: %s\n", ok ? "sampled as they are (BC)"
            : (v && v[0] == '0') ? "decoded (RECOMP_VK_DXT=0)" : "decoded (this GPU has no BC formats)");
    }
    return ok;
}

/* Whether tex_new_dxt takes these as they are; the bytes of blocks it reads
 * (every level it keeps) in *bytes. */
static int dxt_takes(uint32_t w, uint32_t h, int dxt, const void *blocks, const Nv2aSampler *s,
                     uint32_t *bytes)
{
    uint32_t bsz, full, lv, l, wl = w, hl = h, n = 0;
    if (!blocks || !w || !h || (w & 3) || (h & 3) || (s->mip && s->levels < 2) || !bc_ok()) return 0;
    if (dxt == 1) bsz = 8; else if (dxt == 3 || dxt == 5) bsz = 16; else return 0;
    full = full_chain(w, h);
    lv = !s->mip ? 1 : s->levels < full ? s->levels : full;
    if (lv > 16) lv = 16;
    for (l = 0; l < lv; l++) {
        n += ((wl + 3) / 4) * ((hl + 3) / 4) * bsz;
        wl = wl > 1 ? wl / 2 : 1; hl = hl > 1 ? hl / 2 : 1;
    }
    if (bytes) *bytes = n;
    return 1;
}

static uint32_t tex_make_dxt(uint32_t hnd, uint32_t w, uint32_t h, int dxt, const void *blocks,
                             const Nv2aSampler *s);
static uint32_t vk_tex_new_dxt(uint32_t w, uint32_t h, int dxt, const void *blocks,
                               const Nv2aSampler *s)
{
    uint32_t hnd;
    if (!dxt_takes(w, h, dxt, blocks, s, NULL)) return 0;
    hnd = tex_slot();
    if (!hnd) return 0;
    return tex_make_dxt(hnd, w, h, dxt, blocks, s);
}

/* tex_new_dxt into handle `hnd`, which is free. */
static uint32_t tex_make_dxt(uint32_t hnd, uint32_t w, uint32_t h, int dxt, const void *blocks,
                             const Nv2aSampler *s)
{
    uint32_t bsz, full;
    VkFormat pf;
    NvkTex *t;
    if (!dxt_takes(w, h, dxt, blocks, s, NULL)) return 0;
    if (!hnd || hnd > NVK_MAX_TEX || g_tex[hnd - 1].used) return 0;
    if (dxt == 1)      { pf = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; bsz = 8; }
    else if (dxt == 3) { pf = VK_FORMAT_BC2_UNORM_BLOCK; bsz = 16; }
    else               { pf = VK_FORMAT_BC3_UNORM_BLOCK; bsz = 16; }
    t = &g_tex[hnd - 1];
    memset(t, 0, sizeof *t);
    full = full_chain(w, h);
    t->w = w; t->h = h; t->fmt = pf;
    t->levels = !s->mip ? 1 : s->levels < full ? s->levels : full;
    if (!image_new(w, h, pf, t->levels, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT, &t->img, &t->view, &t->mem))
        return 0;
    if (!tex_upload(t, blocks, t->levels, bsz, 0)) {
        junk_image(t->img, t->view, t->mem);
        return 0;
    }
    t->smp = sampler_for(s);
    t->used = 1;
    g_n_tex++;
    return hnd;
}

static void vk_tex_free(uint32_t hnd)
{
    NvkTex *t;
    int u;
    if (!tex_ok(hnd)) return;
    t = &g_tex[hnd - 1];
    /* A command buffer in flight may still name it: destroyed when the slot
     * this frame is in comes round again. */
    junk_image(t->img, t->view, t->mem);
    t->img = VK_NULL_HANDLE; t->view = VK_NULL_HANDLE;
    t->used = 0;
    for (u = 0; u < 4; u++) if (g_bound[u] == hnd) g_bound[u] = 0;
    /* Its handle may be given out again this frame: clear only cached sets
     * that referenced this handle rather than wiping the entire map. */
    if (!g_has_push_desc) {
        uint32_t i;
        for (i = 0; i < NVK_TEXSET_MAP; i++) {
            if (!g_tsmap[i].set) continue;
            if (g_tsmap[i].t[0] == hnd || g_tsmap[i].t[1] == hnd
                || g_tsmap[i].t[2] == hnd || g_tsmap[i].t[3] == hnd)
                g_tsmap[i].set = VK_NULL_HANDLE;
        }
    }
    E.tex[0] = 0xFFFFFFFFu;
}

/* A rectangle of an image back, 4 bytes a pixel: the frame so far is
 * submitted and waited for. */
static VkBuffer       g_rb;
static VkDeviceMemory g_rb_mem;
static uint8_t       *g_rb_map;
static uint32_t       g_rb_size;

static int read_texture(NvkTex *t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, int bgra, int flip,
                        uint8_t *out)
{
    VkBufferImageCopy reg;
    uint32_t need = w * h * 4, yy, xx;
    if (!w || !h) return 0;
    if (need > g_rb_size) {
        void *map = NULL;
        if (g_rb) { vkDestroyBuffer(g_dev, g_rb, NULL); vkFreeMemory(g_dev, g_rb_mem, NULL); g_rb = VK_NULL_HANDLE; }
        g_rb_size = 0;
        if (!buffer_new_ex(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &g_rb, &g_rb_mem, &map)) return 0;
        g_rb_map = (uint8_t *)map; g_rb_size = need;
    }
    enc_end();
    frame_begin();
    if (!g_cb) return 0;
    tex_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&reg, 0, sizeof reg);
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; reg.imageSubresource.layerCount = 1;
    reg.imageOffset.x = (int32_t)x; reg.imageOffset.y = (int32_t)y;
    reg.imageExtent.width = w; reg.imageExtent.height = h; reg.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(g_cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_rb, 1, &reg);
    tex_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    submit(0, 1);
    g_n_readbacks++;
    for (yy = 0; yy < h; yy++) {
        const uint8_t *s = g_rb_map + (size_t)(flip ? h - 1 - yy : yy) * w * 4;
        uint8_t *d = out + (size_t)yy * w * 4;
        if (!bgra) { memcpy(d, s, (size_t)w * 4); continue; }
        for (xx = 0; xx < w; xx++) {
            d[xx*4+0] = s[xx*4+2]; d[xx*4+1] = s[xx*4+1];
            d[xx*4+2] = s[xx*4+0]; d[xx*4+3] = s[xx*4+3];
        }
    }
    return 1;
}

static int vk_tex_read(uint32_t hnd, uint32_t w, uint32_t h, void *bgra)
{
    NvkTex *t;
    if (!tex_ok(hnd) || !bgra) return 0;
    t = &g_tex[hnd - 1];
    if (t->fmt != NVK_RT_FORMAT) return 0;                 /* BC blocks are not texels */
    if (w != t->w || h != t->h) return 0;
    /* An upload still waiting in the upload buffer goes out first, with the
     * copy: submit() sends both, in that order. */
    return read_texture(t, 0, 0, w, h, 1, 0, (uint8_t *)bgra);
}

/* ---- render targets -------------------------------------------------------------------- */

static uint32_t target_new(uint32_t pw, uint32_t ph, int flat)
{
    VkClearColorValue zero;
    VkClearDepthStencilValue farv;
    VkImageSubresourceRange cr, dr;
    NvkRT *rt;
    NvkTex *ct;
    Nv2aSampler s;
    uint32_t c;
    int i, ms;
    for (i = 0; i < NVK_MAX_RT; i++) if (!g_rt[i].used) break;
    if (i == NVK_MAX_RT) { LOG("out of render targets\n"); return 0; }
    c = tex_slot();
    if (!c) return 0;
    rt = &g_rt[i];
    ct = &g_tex[c - 1];
    memset(rt, 0, sizeof *rt);
    memset(ct, 0, sizeof *ct);
    rt->dsmem.block = rt->msmem.block = -1;
    ms = !flat && g_samples > 1;
    memset(&s, 0, sizeof s);
    s.min_linear = s.mag_linear = 1;
    ct->w = pw; ct->h = ph; ct->levels = 1; ct->fmt = NVK_RT_FORMAT;
    if (!image_new(pw, ph, NVK_RT_FORMAT, 1, 1,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                   | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT, &ct->img, &ct->view, &ct->mem)
        || (ms && !image_new(pw, ph, NVK_RT_FORMAT, 1, g_samples,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                             | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,   /* vk_target_copy */
                             VK_IMAGE_ASPECT_COLOR_BIT, &rt->mscol, &rt->mscolv, &rt->msmem))
        || (!flat && !image_new(pw, ph, g_ds_fmt, 1, ms ? g_samples : 1,
                                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                                &rt->ds, &rt->dsv, &rt->dsmem))) {
        junk_image(ct->img, ct->view, ct->mem);
        junk_image(rt->mscol, rt->mscolv, rt->msmem);
        LOG("could not make a %ux%u target%s\n", pw, ph, ms ? " (multisampled)" : "");
        memset(rt, 0, sizeof *rt);
        memset(ct, 0, sizeof *ct);
        return 0;
    }
    ct->smp = sampler_for(&s);
    ct->used = 1;
    rt->color = c; rt->pw = pw; rt->ph = ph; rt->flat = flat; rt->used = 1;

    /* A new image holds whatever the memory held. Zero it now, so that a
     * surface sampled before anything is drawn into it reads as nothing
     * rather than noise; depth starts at the far plane. In the main command
     * buffer, in order with the draws: the open pass (if any) ends. */
    enc_end();
    frame_begin();
    if (!g_cb) return (uint32_t)i + 1;
    memset(&zero, 0, sizeof zero);
    memset(&cr, 0, sizeof cr);
    cr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; cr.levelCount = 1; cr.layerCount = 1;
    dr = cr;
    dr.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    farv.depth = g_zrev ? 0.0f : 1.0f; farv.stencil = 0;
    ct->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    tex_layout(ct, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearColorImage(g_cb, ct->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &cr);
    tex_layout(ct, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (rt->mscol) {
        barrier(g_cb, rt->mscol, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(g_cb, rt->mscol, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &cr);
        barrier(g_cb, rt->mscol, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    if (rt->ds) {
        barrier(g_cb, rt->ds, dr.aspectMask, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearDepthStencilImage(g_cb, rt->ds, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &farv, 1, &dr);
        barrier(g_cb, rt->ds, dr.aspectMask, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    return (uint32_t)i + 1;
}

static uint32_t vk_target_new(uint32_t pw, uint32_t ph) { return target_new(pw, ph, 0); }

static void vk_target_free(uint32_t h)
{
    NvkRT *rt;
    if (!rt_ok(h)) return;
    rt = &g_rt[h - 1];
    if (g_cur_rt == h) { flush_pending_clear(); enc_end(); g_cur_rt = 0; g_pending_clear.mask = 0; }
    vk_tex_free(rt->color);
    junk_image(rt->ds, rt->dsv, rt->dsmem);
    junk_image(rt->mscol, rt->mscolv, rt->msmem);
    memset(rt, 0, sizeof *rt);
}

/* A clear still waiting for the bound target's next pass has to happen
 * before anything else does: open the pass, which performs it. */
static void flush_pending_clear(void)
{
    if (g_pending_clear.mask && rt_ok(g_cur_rt)) enc_begin();
}

static void vk_target_bind(uint32_t h)
{
    if (!rt_ok(h) || h == g_cur_rt) return;
    flush_pending_clear();
    enc_end();
    g_cur_rt = h;
    g_pending_clear.mask = 0;
    /* Between two passes is where a long frame is handed to the GPU early:
     * nothing is stored or loaded that would not have been anyway. */
    if (g_submit_every && g_draws_since_submit >= g_submit_every) submit(0, 0);
}

static uint32_t vk_target_texture(uint32_t h)
{
    return rt_ok(h) ? g_rt[h - 1].color : 0;
}

/* Sampling the target being drawn into: the pass ends, the picture as it
 * stands is copied out, and the next draw resumes the pass. */
static uint32_t vk_target_snapshot(uint32_t h)
{
    NvkRT *rt;
    NvkTex *src, *dst;
    VkImageCopy reg;
    if (!rt_ok(h)) return 0;
    rt = &g_rt[h - 1];
    if (h == g_cur_rt) flush_pending_clear();
    if (!tex_ok(g_snap_tex) || g_tex[g_snap_tex - 1].w != rt->pw
                            || g_tex[g_snap_tex - 1].h != rt->ph) {
        Nv2aSampler s;
        if (tex_ok(g_snap_tex)) vk_tex_free(g_snap_tex);
        g_snap_tex = tex_slot();
        if (!g_snap_tex) return 0;
        dst = &g_tex[g_snap_tex - 1];
        memset(dst, 0, sizeof *dst);
        memset(&s, 0, sizeof s);
        s.min_linear = s.mag_linear = 1;
        dst->w = rt->pw; dst->h = rt->ph; dst->levels = 1; dst->fmt = NVK_RT_FORMAT;
        if (!image_new(rt->pw, rt->ph, NVK_RT_FORMAT, 1, 1,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, &dst->img, &dst->view, &dst->mem)) {
            g_snap_tex = 0;
            return 0;
        }
        dst->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        dst->smp = sampler_for(&s);
        dst->used = 1;
    }
    enc_end();
    frame_begin();
    if (!g_cb) return 0;
    src = &g_tex[rt->color - 1];
    dst = &g_tex[g_snap_tex - 1];
    tex_layout(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    /* Its old contents are not wanted: from UNDEFINED. */
    dst->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    tex_layout(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&reg, 0, sizeof reg);
    reg.srcSubresource.aspectMask = reg.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.srcSubresource.layerCount = reg.dstSubresource.layerCount = 1;
    reg.extent.width = rt->pw; reg.extent.height = rt->ph; reg.extent.depth = 1;
    vkCmdCopyImage(g_cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    tex_layout(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    tex_layout(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_n_snapshots++;
    return g_snap_tex;
}

/* One target's colour into another's: the title's surface-to-surface blit.
 * The open pass ends first, as for a snapshot, so a multisampled source is
 * resolved; the next draw resumes its pass. */
static void vk_target_copy(uint32_t sh, uint32_t sx, uint32_t sy,
                           uint32_t dh, uint32_t dx, uint32_t dy,
                           uint32_t w, uint32_t h)
{
    NvkRT *s, *d;
    NvkTex *src, *dst;
    VkImageCopy reg;
    if (!rt_ok(sh) || !rt_ok(dh) || sh == dh || !w || !h) return;
    s = &g_rt[sh - 1]; d = &g_rt[dh - 1];
    if (sx >= s->pw || sy >= s->ph || dx >= d->pw || dy >= d->ph) return;
    if (w > s->pw - sx) w = s->pw - sx;
    if (h > s->ph - sy) h = s->ph - sy;
    if (w > d->pw - dx) w = d->pw - dx;
    if (h > d->ph - dy) h = d->ph - dy;
    if (sh == g_cur_rt || dh == g_cur_rt) flush_pending_clear();
    enc_end();
    frame_begin();
    if (!g_cb) return;
    src = &g_tex[s->color - 1];
    dst = &g_tex[d->color - 1];
    tex_layout(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    tex_layout(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&reg, 0, sizeof reg);
    reg.srcSubresource.aspectMask = reg.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.srcSubresource.layerCount = reg.dstSubresource.layerCount = 1;
    reg.srcOffset.x = (int32_t)sx; reg.srcOffset.y = (int32_t)sy;
    reg.dstOffset.x = (int32_t)dx; reg.dstOffset.y = (int32_t)dy;
    reg.extent.width = w; reg.extent.height = h; reg.extent.depth = 1;
    vkCmdCopyImage(g_cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    tex_layout(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    tex_layout(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    /* Both multisampled: the samples too, so the copy is still there after
     * the destination's next pass, which loads its samples and resolves them
     * over the picture (a display buffer the title copies a saved frame into
     * and then draws on -- its loading screen). Every target has the same
     * number of samples; between passes a sample image is an attachment. */
    if (s->mscol && d->mscol) {
        barrier(g_cb, s->mscol, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(g_cb, d->mscol, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyImage(g_cb, s->mscol, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->mscol,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        barrier(g_cb, s->mscol, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        barrier(g_cb, d->mscol, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    g_n_snapshots++;
}

/* Colour back, rows bottom-up as glReadPixels gives them; (x, y) from the
 * bottom-left. A target holds row 0 at the top, so the region is turned over
 * on the way in and the rows on the way out. */
static int vk_target_read(uint32_t h, uint32_t x, uint32_t y, uint32_t w,
                          uint32_t ht, int bgra, void *out)
{
    NvkRT *rt;
    if (!rt_ok(h) || !out || !w || !ht) return 0;
    rt = &g_rt[h - 1];
    if (x >= rt->pw || y >= rt->ph) return 0;
    if (x + w > rt->pw) w = rt->pw - x;
    if (y + ht > rt->ph) ht = rt->ph - y;
    if (h == g_cur_rt) flush_pending_clear();
    return read_texture(&g_tex[rt->color - 1], x, rt->ph - y - ht, w, ht, bgra, 1, (uint8_t *)out);
}

static int vk_target_read_depth(uint32_t h, uint32_t pw, uint32_t ph, float *out)
{
    (void)h; (void)pw; (void)ph; (void)out;
    return 0;
}

/* ---- shaders: GLSL to SPIR-V ------------------------------------------------------------
 *
 * glslang on the device takes several milliseconds a shader, so every result
 * is kept on disk by a hash of its source (spirv-<tag>.dat beside the shader
 * cache's own files: records of key, word count, words). Read whole at
 * cache_open; a damaged tail is cut off. */
typedef struct { uint64_t key; uint32_t nwords; uint32_t *words; } SpvEnt;
static SpvEnt  *g_spv;
static uint32_t g_nspv, g_spv_cap;
static FILE    *g_spv_file;
static pthread_mutex_t g_spv_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint g_spv_hits, g_spv_made;

static uint64_t src_key(const char *s, int stage)
{
    uint64_t h = 1469598103934665603ull ^ (uint64_t)(stage + 1);
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ull; }
    return h ? h : 1;
}

static void spv_put_mem(uint64_t key, const uint32_t *w, uint32_t n)
{
    if (g_nspv == g_spv_cap) {
        uint32_t cap = g_spv_cap ? g_spv_cap * 2 : 1024;
        SpvEnt *e = (SpvEnt *)realloc(g_spv, cap * sizeof *e);
        if (!e) return;
        g_spv = e; g_spv_cap = cap;
    }
    g_spv[g_nspv].words = (uint32_t *)malloc((size_t)n * 4);
    if (!g_spv[g_nspv].words) return;
    memcpy(g_spv[g_nspv].words, w, (size_t)n * 4);
    g_spv[g_nspv].key = key; g_spv[g_nspv].nwords = n;
    g_nspv++;
}

static void spv_open(const char *dir, const char *tag)
{
    char path[1200];
    FILE *f;
    long good = 0;
    snprintf(path, sizeof path, "%s/spirv-%s.dat", dir, tag);
    pthread_mutex_lock(&g_spv_mu);
    f = fopen(path, "rb");
    if (f) {
        for (;;) {
            uint64_t key; uint32_t n, *w;
            if (fread(&key, 8, 1, f) != 1 || fread(&n, 4, 1, f) != 1) break;
            if (!n || n > (1u << 20)) break;
            w = (uint32_t *)malloc((size_t)n * 4);
            if (!w) break;
            if (fread(w, 4, n, f) != n || w[0] != 0x07230203u) { free(w); break; }
            spv_put_mem(key, w, n);
            free(w);
            good = ftell(f);
        }
        fclose(f);
        /* A damaged tail goes, so that what is appended follows a whole
         * record. */
        if (truncate(path, good) != 0) { /* then the next reader stops there */ }
    }
    g_spv_file = fopen(path, "ab");
    pthread_mutex_unlock(&g_spv_mu);
}

/* SPIR-V for a source: from the table, or from glslang. A copy the caller
 * frees. */
static uint32_t *spv_for(const char *src, int frag, const char *what, uint32_t *nwords)
{
    uint64_t key = src_key(src, frag);
    uint32_t i, *out = NULL;
    glslang_input_t in;
    glslang_shader_t *sh;
    glslang_program_t *pg;
    glslang_stage_t stage = frag ? GLSLANG_STAGE_FRAGMENT : GLSLANG_STAGE_VERTEX;

    pthread_mutex_lock(&g_spv_mu);
    for (i = 0; i < g_nspv; i++)
        if (g_spv[i].key == key) {
            out = (uint32_t *)malloc((size_t)g_spv[i].nwords * 4);
            if (out) { memcpy(out, g_spv[i].words, (size_t)g_spv[i].nwords * 4); *nwords = g_spv[i].nwords; }
            break;
        }
    pthread_mutex_unlock(&g_spv_mu);
    if (out) { atomic_fetch_add(&g_spv_hits, 1); return out; }

    memset(&in, 0, sizeof in);
    in.language = GLSLANG_SOURCE_GLSL;
    in.stage = stage;
    in.client = GLSLANG_CLIENT_VULKAN;
    in.client_version = GLSLANG_TARGET_VULKAN_1_1;
    in.target_language = GLSLANG_TARGET_SPV;
    in.target_language_version = GLSLANG_TARGET_SPV_1_3;
    in.code = src;
    in.default_version = 450;
    in.default_profile = GLSLANG_NO_PROFILE;
    in.messages = GLSLANG_MSG_DEFAULT_BIT;
    in.resource = glslang_default_resource();
    sh = glslang_shader_create(&in);
    if (!sh) return NULL;
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        LOG("%s (%s) failed to compile:\n%s\n", what, frag ? "fragment" : "vertex",
            glslang_shader_get_info_log(sh));
        if (getenv("RECOMP_GL_DUMP_SHADER"))
            fprintf(stderr, "----- source -----\n%s\n------------------\n", src);
        glslang_shader_delete(sh);
        return NULL;
    }
    pg = glslang_program_create();
    glslang_program_add_shader(pg, sh);
    if (!glslang_program_link(pg, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
        LOG("%s (%s) failed to link:\n%s\n", what, frag ? "fragment" : "vertex",
            glslang_program_get_info_log(pg));
        glslang_program_delete(pg);
        glslang_shader_delete(sh);
        return NULL;
    }
    glslang_program_SPIRV_generate(pg, stage);
    *nwords = (uint32_t)glslang_program_SPIRV_get_size(pg);
    out = *nwords ? (uint32_t *)malloc((size_t)*nwords * 4) : NULL;
    if (out) glslang_program_SPIRV_get(pg, out);
    glslang_program_delete(pg);
    glslang_shader_delete(sh);
    if (!out) return NULL;
    atomic_fetch_add(&g_spv_made, 1);

    pthread_mutex_lock(&g_spv_mu);
    if (g_spv_file) {
        fwrite(&key, 8, 1, g_spv_file);
        fwrite(nwords, 4, 1, g_spv_file);
        fwrite(out, 4, *nwords, g_spv_file);
        fflush(g_spv_file);
    }
    pthread_mutex_unlock(&g_spv_mu);
    return out;
}

static VkShaderModule compile_fn(const char *src, int frag, const char *what)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule m = VK_NULL_HANDLE;
    uint32_t n = 0, *w = spv_for(src, frag, what, &n);
    if (!w) return VK_NULL_HANDLE;
    ci.codeSize = (size_t)n * 4; ci.pCode = w;
    if (vkCreateShaderModule(g_dev, &ci, NULL, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
    free(w);
    return m;
}

/* ---- programs ------------------------------------------------------------------------------ */

static int word_in(const char *hay, const char *word)
{
    size_t n = strlen(word);
    const char *p = hay;
    while ((p = strstr(p, word)) != NULL) {
        char a = p == hay ? ' ' : p[-1], b = p[n];
        int ida = (a == '_' || (a >= '0' && a <= '9') || (a >= 'A' && a <= 'Z') || (a >= 'a' && a <= 'z'));
        int idb = (b == '_' || (b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z'));
        if (!ida && !idb && a != '.') return 1;
        p += n;
    }
    return 0;
}

/* Which uniforms a program reads: its bodies (everything after the marker
 * the emitters put there), searched for each name. The blocks above the
 * marker name every uniform, so they are not looked at. */
static uint64_t uniforms_used(const char *vsrc, const char *fsrc)
{
    const char *vb = strstr(vsrc, "// nv2a body"), *fb = strstr(fsrc, "// nv2a body");
    uint64_t m = 0;
    int id;
    if (!vb) vb = vsrc;
    if (!fb) fb = fsrc;
    for (id = 0; id < NV2A_U_COUNT; id++) {
        const Nv2aUniformDesc *d = &nv2a_uniform_desc[id];
        if (d->type == NV2A_UT_SAMPLER) continue;
        if (word_in(d->frag ? fb : vb, d->name)) m |= 1ull << id;
    }
    /* nv_fog() reads the fog uniforms in the prelude, above the marker. */
    if (word_in(vb, "nv_fog"))
        m |= (1ull << NV2A_U_FOGENABLE) | (1ull << NV2A_U_FOGMODE) | (1ull << NV2A_U_FOGPARAM);
    return m;
}

/* The shader cache's tables, shared with the builder threads (as Metal's). */
static struct { uint64_t key; VkShaderModule vs, fs; int ahead; } g_wfn[NVK_MAX_WARM];
static int g_nwfn;
static struct { uint64_t key; uint32_t recipe; VkPipeline pso; int ahead; } g_wpso[NVK_MAX_WARM * 2];
static int g_nwpso;
static pthread_mutex_t g_warm_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_warm_hits, g_keep_hits, g_warm_pso_hits, g_keep_pso_hits;
static atomic_int g_warm_built, g_warm_psos, g_warm_running;

static int warm_fn_get(uint64_t key, VkShaderModule *vs, VkShaderModule *fs)
{
    int i, found = 0;
    pthread_mutex_lock(&g_warm_mu);
    for (i = 0; i < g_nwfn; i++)
        if (g_wfn[i].key == key) { *vs = g_wfn[i].vs; *fs = g_wfn[i].fs; found = g_wfn[i].ahead ? 2 : 1; break; }
    pthread_mutex_unlock(&g_warm_mu);
    return found;
}

static int warm_fn_put(uint64_t key, VkShaderModule vs, VkShaderModule fs, int ahead)
{
    int i, put = 0;
    pthread_mutex_lock(&g_warm_mu);
    for (i = 0; i < g_nwfn; i++) if (g_wfn[i].key == key) break;
    if (i == g_nwfn && g_nwfn < NVK_MAX_WARM) {
        g_wfn[g_nwfn].key = key; g_wfn[g_nwfn].vs = vs; g_wfn[g_nwfn].fs = fs; g_wfn[g_nwfn].ahead = ahead;
        g_nwfn++;
        put = 1;
    }
    pthread_mutex_unlock(&g_warm_mu);
    return put;
}

static VkPipeline warm_pso_get(uint64_t key, uint32_t recipe, int *ahead)
{
    VkPipeline pso = VK_NULL_HANDLE;
    int i;
    pthread_mutex_lock(&g_warm_mu);
    for (i = 0; i < g_nwpso; i++)
        if (g_wpso[i].key == key && g_wpso[i].recipe == recipe) {
            pso = g_wpso[i].pso;
            if (ahead) *ahead = g_wpso[i].ahead;
            break;
        }
    pthread_mutex_unlock(&g_warm_mu);
    return pso;
}

/* 1 if it went in; 0 if it did not (another thread's was there first, or
 * the table is full). */
static int warm_pso_put(uint64_t key, uint32_t recipe, VkPipeline pso, int ahead)
{
    int i, put = 0;
    pthread_mutex_lock(&g_warm_mu);
    for (i = 0; i < g_nwpso; i++) if (g_wpso[i].key == key && g_wpso[i].recipe == recipe) break;
    if (i == g_nwpso && g_nwpso < NVK_MAX_WARM * 2) {
        g_wpso[g_nwpso].key = key; g_wpso[g_nwpso].recipe = recipe; g_wpso[g_nwpso].pso = pso;
        g_wpso[g_nwpso].ahead = ahead;
        g_nwpso++;
        put = 1;
    }
    pthread_mutex_unlock(&g_warm_mu);
    return put;
}

/* ---- programs and pipelines built off this thread (nv2a_jobs.h) -----------------------------
 *
 * The first draw with a program the game had not drawn with before used to
 * compile its two shaders here (glslang, then the driver) and make its
 * pipeline for each blend state: on a player's Radeon RX 6600 that was 50 to
 * 350 ms in the frame a scene first appeared, with this thread -- and, through
 * the synchronous calls, the walker -- stopped for all of it. With
 * RECOMP_ASYNC_SHADERS on (the default) both are jobs for builder threads.
 * prog_new hands back a handle at once; a draw whose pipeline is not made yet
 * is left out while the front half says that is harmless (draw_hint: the
 * target is redrawn every frame), and otherwise waits for it -- doing the job
 * itself when no builder has started it, so it never waits behind others.
 *
 * Objects shared with the builders: a job's own fields (written by the
 * builder, read here only once nvj_done() says it is finished); the shader
 * modules a pipeline job reads, which are not destroyed while one of that
 * program's jobs is unfinished (vk_prog_free waits for them); the pipeline
 * cache, which vkCreateGraphicsPipelines may use from several threads at
 * once (it is not created externally synchronised, and the background
 * builders at cache_open already rely on that); and the shader cache's
 * tables, under their own locks. */
static int      g_async;               /* builders running: 1 (set in vk_init) */
static int      g_may_skip;            /* the last draw_hint, on this thread */
static atomic_ullong g_n_async_skipped;  /* draws left out while their pipeline was built */
static atomic_ullong g_us_async_wait;    /* this thread waiting for a build, microseconds */
static double   g_ms_bg_compile, g_ms_bg_pso;   /* the builders' time, as collected */
static uint32_t g_n_async_progs, g_n_async_psos, g_n_async_waits;
static uint64_t g_n_draw_calls;        /* draws handed to this backend (nvj_hold_pick) */
static NvjHold  g_hold;                /* the last picture, held (nv2a_jobs.h) */

static void async_start(void)
{
    int want = nvj_async_wanted(), n = 0;
    if (want) {
        /* Two on a phone or tablet, where heat is the budget; up to four on a
         * computer. glslang recurses deeply: 4 MB of stack each, as the
         * background builders have. */
        int max = (g_is_mali || g_is_adreno || !g_is_desktop) ? 2 : 4;
        n = nvj_start(nvj_suggest(max), 4u << 20);
    }
    g_async = n > 0;
    if (want)
        LOG("programs and pipelines built on %d threads of their own; a draw redrawn every frame is "
            "left out until its pipeline is ready (RECOMP_ASYNC_SHADERS=0: built where first needed)\n", n);
}

static void async_wait_note(double t0)
{
    double dt = now_ms() - t0;
    atomic_fetch_add(&g_us_async_wait, (unsigned long long)(dt * 1000.0));
    g_ms_pso += dt;
    g_n_async_waits++;
}

static void prog_job_run(Nv2aJob *h)
{
    NvkProgJob *j = (NvkProgJob *)h;
    double t0 = now_ms();
    j->vs = compile_fn(j->vsrc, 0, j->what);
    j->fs = j->vs ? compile_fn(j->fsrc, 1, j->what) : VK_NULL_HANDLE;
    if (j->vs && !j->fs) { vkDestroyShaderModule(g_dev, j->vs, NULL); j->vs = VK_NULL_HANDLE; }
    j->ms = now_ms() - t0;
}

/* Whether program `p`'s shaders are here: a finished job's taken in, or with
 * `wait`, an unfinished one waited for first. */
static int prog_ready(NvkProg *p, int wait)
{
    NvkProgJob *j = &p->job;
    if (!p->pending) return p->vs != VK_NULL_HANDLE && p->fs != VK_NULL_HANDLE;
    if (!nvj_done(&j->hdr)) {
        double t0;
        if (!wait) return 0;
        t0 = now_ms();
        nvj_wait(&j->hdr);
        async_wait_note(t0);
    }
    p->pending = 0;
    g_ms_bg_compile += j->ms;
    if (j->vs && j->fs) {
        p->vs = j->vs; p->fs = j->fs;
        p->own = 1;
        if (p->skey) {
            nv2a_sc_add(p->skey, j->vsrc, j->fsrc);
            /* Into the table, which then owns them; if a background builder
             * put the same program there meanwhile, these stay this slot's
             * (a pipeline job may be reading them right now). */
            if (warm_fn_put(p->skey, p->vs, p->fs, 0)) p->own = 0;
        }
    } else {
        p->failed = 1;
    }
    free(j->vsrc); free(j->fsrc);
    j->vsrc = j->fsrc = NULL;
    return p->vs != VK_NULL_HANDLE && p->fs != VK_NULL_HANDLE;
}

static void pjobs_drop_prog(uint32_t prog);

/* Program slot `i` (free) from its sources. With `own_src` the two strings
 * were malloc'd for this and are freed here (or by the job). 1 if the slot
 * is in use now. */
static int prog_make(uint32_t i, char *vsrc, char *fsrc, int own_src, const char *what,
                     uint32_t sid, uint64_t uses)
{
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    uint64_t key;
    int have, own = 1, pending = 0;
    if (!vsrc || !fsrc || i >= NVK_MAX_PROG || g_prog[i].used) {
        if (own_src) { free(vsrc); free(fsrc); }
        return 0;
    }
    key = nv2a_sc_is_open() ? nv2a_sc_key(vsrc, fsrc) : 0;
    have = key ? warm_fn_get(key, &vs, &fs) : 0;
    if (have) {
        if (have == 2) g_warm_hits++; else g_keep_hits++;
        own = 0;
    } else if (g_async) {
        NvkProgJob *j = &g_prog[i].job;
        j->vsrc = own_src ? vsrc : strdup(vsrc);
        j->fsrc = own_src ? fsrc : strdup(fsrc);
        own_src = 0;
        if (!j->vsrc || !j->fsrc) {
            free(j->vsrc); free(j->fsrc); j->vsrc = j->fsrc = NULL;
            return 0;
        }
        j->what = what; j->vs = j->fs = VK_NULL_HANDLE; j->ms = 0.0;
        j->hdr.fn = prog_job_run;
        atomic_store(&j->hdr.state, NVJ_IDLE);
        pending = 1;
        g_n_async_progs++;
    } else {
        double t0 = now_ms();
        vs = compile_fn(vsrc, 0, what);
        fs = vs ? compile_fn(fsrc, 1, what) : VK_NULL_HANDLE;
        g_ms_compile += now_ms() - t0;
        if (!vs || !fs) {
            if (vs) vkDestroyShaderModule(g_dev, vs, NULL);
            if (own_src) { free(vsrc); free(fsrc); }
            return 0;
        }
        if (key) {
            nv2a_sc_add(key, vsrc, fsrc);
            if (warm_fn_put(key, vs, fs, 0)) own = 0;      /* the table's now */
            else {
                /* A builder thread finished the same program meanwhile. */
                VkShaderModule v2, f2;
                if (warm_fn_get(key, &v2, &f2)) {
                    vkDestroyShaderModule(g_dev, vs, NULL); vkDestroyShaderModule(g_dev, fs, NULL);
                    vs = v2; fs = f2; own = 0;
                }
            }
        }
    }
    if (own_src) { free(vsrc); free(fsrc); }
    g_prog[i].vs = vs; g_prog[i].fs = fs; g_prog[i].own = own;
    g_prog[i].pending = pending; g_prog[i].failed = 0;
    g_prog[i].skey = key;
    g_prog[i].sid = sid;
    g_prog[i].uses = uses;
    g_prog[i].gen = ++g_prog_gen;
    g_prog[i].used = 1;
    g_n_progs++;
    if (pending) nvj_submit(&g_prog[i].job.hdr);
    return 1;
}

static uint32_t vk_prog_new(const char *vsrc, const char *fsrc, const char *what)
{
    extern uint32_t nv2a_seed_building_id(void);
    uint32_t i;
    if (!vsrc || !fsrc) return 0;
    for (i = 0; i < NVK_MAX_PROG; i++) if (!g_prog[i].used) break;
    if (i == NVK_MAX_PROG) { LOG("out of program slots\n"); return 0; }
    /* the state it was translated from, to file its blend recipes under (the
     * shader seed: nv2a_gl.c) */
    if (!prog_make(i, (char *)vsrc, (char *)fsrc, 0, what, nv2a_seed_building_id(),
                   uniforms_used(vsrc, fsrc)))
        return 0;
    return i + 1;
}

static int prog_ok(uint32_t h) { return h && h <= NVK_MAX_PROG && g_prog[h - 1].used; }

static void vk_prog_free(uint32_t h)
{
    NvkProg *p;
    if (!prog_ok(h)) return;
    p = &g_prog[h - 1];
    /* Nothing of it may still be on a builder when its modules go. */
    pjobs_drop_prog(h);
    if (p->pending) prog_ready(p, 1);
    /* Its pipelines stay in the cache under its old generation and are never
     * matched again. A pipeline keeps nothing of the modules it was made
     * from, so those can go now -- unless the cache's table holds them. */
    if (p->own) {
        if (p->vs) vkDestroyShaderModule(g_dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(g_dev, p->fs, NULL);
    }
    p->vs = p->fs = VK_NULL_HANDLE;
    p->job.vs = p->job.fs = VK_NULL_HANDLE;
    p->used = 0;
    if (g_cur_prog == h) g_cur_prog = 0;
}

static int vk_prog_uses(uint32_t h, int id)
{
    if (!prog_ok(h) || id < 0 || id >= NV2A_U_COUNT) return 0;
    return (int)((g_prog[h - 1].uses >> id) & 1);
}

static void vk_prog_use(uint32_t h) { if (prog_ok(h)) g_cur_prog = h; }

/* ---- uniforms -------------------------------------------------------------------------------- */

static void vk_uniform_f(int id, const float *v, int n)
{
    const Nv2aUniformDesc *d;
    uint32_t off, stride;
    uint8_t *base;
    int k;
    if (id < 0 || id >= NV2A_U_COUNT || !v || n <= 0) return;
    d = &nv2a_uniform_desc[id];
    if (n > d->count) n = d->count;
    if (id == NV2A_U_C) {
        size_t bytes = (size_t)n * 16;
        if (memcmp(g_consts, v, bytes) != 0) {
            memcpy(g_consts, v, bytes);
            g_consts_dirty = 1;
        }
        return;
    }
    if (!g_uok[id]) return;
    off = g_uoff[id]; stride = g_ustride[id];
    base = d->frag ? g_fu : g_vu;
    u_touch(d->frag, off, d->type == NV2A_UT_VEC3 ? (uint32_t)n * stride
                        : (uint32_t)n * (d->type == NV2A_UT_FLOAT ? 4u : d->type == NV2A_UT_VEC2 ? 8u : 16u));
    switch (d->type) {
    case NV2A_UT_VEC3:     /* packed threes in, sixteen-byte slots out */
        for (k = 0; k < n; k++) memcpy(base + off + (uint32_t)k * stride, v + 3 * k, 12);
        break;
    case NV2A_UT_FLOAT: memcpy(base + off, v, (size_t)n * 4);  break;
    case NV2A_UT_VEC2:  memcpy(base + off, v, (size_t)n * 8);  break;
    case NV2A_UT_VEC4:  memcpy(base + off, v, (size_t)n * 16); break;
    case NV2A_UT_MAT2:  memcpy(base + off, v, (size_t)n * 16); break;  /* two columns of two */
    default: break;
    }
}

/* Part of the vertex program's constants. There is one table of them here for
 * every program, where OpenGL has one a program: a run the front half sends
 * for the program in use is a run that changed since some program was last
 * told, so writing each into the one table keeps it whole. */
static int vk_uniform_f_part(int id, int first, const float *v, int n)
{
    uint8_t *dst;
    size_t bytes;
    if (id != NV2A_U_C || !v || first < 0 || n <= 0) return 0;
    if (first >= NV2A_VSH_NUM_CONSTS) return 1;
    if (first + n > NV2A_VSH_NUM_CONSTS) n = NV2A_VSH_NUM_CONSTS - first;
    dst = (uint8_t *)g_consts + (size_t)first * 16;
    bytes = (size_t)n * 16;
    if (memcmp(dst, v, bytes) != 0) {
        memcpy(dst, v, bytes);
        g_consts_dirty = 1;
    }
    return 1;
}

static void vk_uniform_i(int id, int v)
{
    uint32_t off, stride;
    const Nv2aUniformDesc *d;
    int32_t i32 = v;
    if (id < 0 || id >= NV2A_U_COUNT) return;
    d = &nv2a_uniform_desc[id];
    if (d->type != NV2A_UT_INT) return;          /* sampler units: bound by index */
    if (!g_uok[id]) return;
    off = g_uoff[id]; stride = g_ustride[id]; (void)stride;
    memcpy((d->frag ? g_fu : g_vu) + off, &i32, 4);
    u_touch(d->frag, off, 4);
}

static void vk_texture(int unit, uint32_t tex)
{
    if (unit >= 0 && unit < 4) g_bound[unit] = tex;
}

/* ---- state ------------------------------------------------------------------------------------ */

static void vk_state(const Nv2aRenderState *rs) { g_rs = *rs; }
static void vk_state_invalidate(void) { E.valid = 0; }

static VkCompareOp cmp_of(uint32_t gl)
{
    switch (gl) {
    case 0x0200: return VK_COMPARE_OP_NEVER;
    case 0x0201: return VK_COMPARE_OP_LESS;
    case 0x0202: return VK_COMPARE_OP_EQUAL;
    case 0x0203: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 0x0204: return VK_COMPARE_OP_GREATER;
    case 0x0205: return VK_COMPARE_OP_NOT_EQUAL;
    case 0x0206: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case 0x0207: return VK_COMPARE_OP_ALWAYS;
    default:     return VK_COMPARE_OP_LESS_OR_EQUAL;   /* as GL's mapping */
    }
}

static VkBlendFactor blend_of(uint32_t f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}

static VkStencilOp sop_of(uint32_t v)
{
    switch (v) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}

/* The colour write mask in the recipe, in METAL's bit order (red 8, green 4,
 * blue 2, alpha 1): recipes are carried between machines in the shader seed
 * (nv2a_gl.c, seed_import), and one made on a Mac has to mean the same
 * pipeline here. */
static uint32_t cmask_of(uint32_t cm)
{
    uint32_t m = 0;
    if (!cm) cm = 0x01010101u;
    if ((cm >> 16) & 1) m |= 8;
    if ((cm >>  8) & 1) m |= 4;
    if ( cm        & 1) m |= 2;
    if ((cm >> 24) & 1) m |= 1;
    return m;
}

/*
 * A pipeline for a pair of modules and a recipe: 32 bits that describe what
 * Vulkan compiles in.
 *
 *   31      blending on          27-30  write mask (Metal's bits)
 *   26      depth clamp          24-25  primitive class: 0 triangles,
 *   12-23   source factor               1 lines, 2 points
 *   0-11    destination factor
 *
 * Metal's recipe is the same word with bits 24-26 clear, so a recipe from a
 * Mac is this backend's commonest case: triangles, depth clipped.
 */
#define RECIPE_CLAMP      (1u << 26)
#define RECIPE_CLASS(r)   (((r) >> 24) & 3u)

static VkPipeline make_pso(VkShaderModule vs, VkShaderModule fs, uint32_t recipe)
{
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP };
    int blend = (int)(recipe >> 31);
    uint32_t cm = (recipe >> 27) & 0xF, src = (recipe >> 12) & 0xFFF, dst = recipe & 0xFFF;
    uint32_t cls = RECIPE_CLASS(recipe);
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkFormat cf = NVK_RT_FORMAT;
    VkPipeline pso = VK_NULL_HANDLE;

    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;   st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    ia.topology = cls == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                : cls == 2 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.depthClampEnable = ((recipe & RECIPE_CLAMP) && g_has_clamp) ? VK_TRUE : VK_FALSE;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.depthBiasEnable = VK_TRUE;               /* the amounts are dynamic; 0 is none */
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = (VkSampleCountFlagBits)g_samples;
    memset(&ba, 0, sizeof ba);
    if (cm & 8) ba.colorWriteMask |= VK_COLOR_COMPONENT_R_BIT;
    if (cm & 4) ba.colorWriteMask |= VK_COLOR_COMPONENT_G_BIT;
    if (cm & 2) ba.colorWriteMask |= VK_COLOR_COMPONENT_B_BIT;
    if (cm & 1) ba.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
    if (blend) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = blend_of(src);
        ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = blend_of(dst);
        ba.colorBlendOp = ba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    dy.dynamicStateCount = (uint32_t)(sizeof dyn / sizeof dyn[0]); dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &cf;
    ri.depthAttachmentFormat = g_ds_fmt; ri.stencilAttachmentFormat = g_ds_fmt;
    ci.pNext = &ri;
    ci.stageCount = 2; ci.pStages = st;
    ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb; ci.pDynamicState = &dy;
    ci.layout = g_pl;
    if (vkCreateGraphicsPipelines(g_dev, g_pcache, 1, &ci, NULL, &pso) != VK_SUCCESS) return VK_NULL_HANDLE;
    return pso;
}

/* The builders: worker w of n takes the cache's programs w, w+n, w+2n...
 * (as Metal's warm_build). */
enum { NVK_WORKERS = 2 };
static int g_warm_count;
static double g_warm_t0;
static void *warm_main(void *arg)
{
    int w = (int)(intptr_t)arg, i, k;
    for (i = w; i < g_warm_count; i += NVK_WORKERS) {
        uint64_t key; const char *v, *f;
        uint32_t rc[64];
        VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
        int nr;
        if (!nv2a_sc_entry(i, &key, &v, &f)) continue;
        if (!warm_fn_get(key, &vs, &fs)) {
            vs = compile_fn(v, 0, "a cached program");
            fs = vs ? compile_fn(f, 1, "a cached program") : VK_NULL_HANDLE;
            if (!vs || !fs) { if (vs) vkDestroyShaderModule(g_dev, vs, NULL); continue; }
            if (warm_fn_put(key, vs, fs, 1)) atomic_fetch_add(&g_warm_built, 1);
            else {
                vkDestroyShaderModule(g_dev, vs, NULL); vkDestroyShaderModule(g_dev, fs, NULL);
                if (!warm_fn_get(key, &vs, &fs)) continue;
            }
        }
        nr = nv2a_sc_recipes(key, rc, 64);
        for (k = 0; k < nr; k++) {
            VkPipeline pso;
            if (warm_pso_get(key, rc[k], NULL)) continue;
            pso = make_pso(vs, fs, rc[k]);
            if (!pso) continue;
            if (warm_pso_put(key, rc[k], pso, 1)) atomic_fetch_add(&g_warm_psos, 1);
            else vkDestroyPipeline(g_dev, pso, NULL);
        }
    }
    if (atomic_fetch_sub(&g_warm_running, 1) == 1)
        fprintf(stderr, "  [SHADERS] Vulkan: %d programs and %d pipelines built ahead in %.0f ms\n",
                atomic_load(&g_warm_built), atomic_load(&g_warm_psos), now_ms() - g_warm_t0);
    return NULL;
}

/* The pipeline cache, on disk: one file per driver, since a driver takes
 * back only what it wrote itself. */
static char   g_pc_path[1200];
static size_t g_pc_saved;
static double g_pc_saved_at;
static int    g_pc_dirty;
/* Asked for by the window (closing, or Android going to the background) and
 * done by this thread at the end of its next frame, where the 60 s save
 * already runs: the cache is only ever read and written from here. */
static atomic_int  g_pc_req;
static atomic_uint g_pc_done;

/* The file: a 16-byte header of ours -- "PPC1", the length of the driver's
 * data, an FNV-1a hash of it -- then the data. A file cut short or damaged
 * (a crash, a full disk, power lost before the data reached the disk) is
 * refused here rather than handed to the driver, which is only required to
 * check its own 32-byte header. A file from before the header is taken if
 * that driver header is this device's. */
#define PCACHE_MAGIC 0x31435050u          /* "PPC1" */
static uint64_t pcache_hash(const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    uint64_t h = 1469598103934665603ull;
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}
static int pcache_vk_header_ok(const unsigned char *d, size_t n)
{
    uint32_t hsize, hver, vendor, device;
    if (n < 32) return 0;
    memcpy(&hsize, d, 4); memcpy(&hver, d + 4, 4); memcpy(&vendor, d + 8, 4); memcpy(&device, d + 12, 4);
    return hsize >= 32 && hsize <= n && hver == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           vendor == g_props.vendorID && device == g_props.deviceID &&
           !memcmp(d + 16, g_props.pipelineCacheUUID, VK_UUID_SIZE);
}
static FILE *pcache_fopen(const char *path, const char *mode)
{
#if defined(_WIN32)
    wchar_t wp[1300], wm[8];       /* the data folder is UTF-8 (host_window_win.c) */
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wp, 1300) &&
        MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 8))
        return _wfopen(wp, wm);
#endif
    return fopen(path, mode);
}
/* tmp over path, replacing it. rename() on Windows refuses a target that
 * exists, so every save after the first failed there: the file kept the
 * first session's pipelines and a whole new .tmp was written every minute. */
static int pcache_replace(const char *tmp, const char *path)
{
#if defined(_WIN32)
    wchar_t wt[1300], wp[1300];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, tmp, -1, wt, 1300) &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wp, 1300))
        return MoveFileExW(wt, wp, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
    remove(path);
#endif
    return rename(tmp, path);
}

static void pcache_load(const char *dir)
{
    FILE *f;
    snprintf(g_pc_path, sizeof g_pc_path, "%s/pipelines-%04X-%04X-%08X.bin", dir,
             (unsigned)g_props.vendorID, (unsigned)g_props.deviceID, (unsigned)g_props.driverVersion);
    f = pcache_fopen(g_pc_path, "rb");
    if (f) {
        long n;
        unsigned char *data;
        fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
        data = n > 0 && n < (256L << 20) ? (unsigned char *)malloc((size_t)n) : NULL;
        if (data && fread(data, 1, (size_t)n, f) == (size_t)n) {
            const unsigned char *body = NULL;
            size_t len = 0;
            uint32_t magic = 0, blen = 0;
            uint64_t hash = 0;
            if (n >= 16) { memcpy(&magic, data, 4); memcpy(&blen, data + 4, 4); memcpy(&hash, data + 8, 8); }
            if (magic == PCACHE_MAGIC) {
                if ((size_t)blen == (size_t)n - 16 && pcache_hash(data + 16, blen) == hash &&
                    pcache_vk_header_ok(data + 16, blen)) {
                    body = data + 16; len = blen;
                }
            } else if (pcache_vk_header_ok(data, (size_t)n)) {
                body = data; len = (size_t)n;       /* from before the header */
            }
            if (!body) {
                LOG("pipeline cache %s: damaged or another driver's, not used (it is rebuilt)\n",
                    g_pc_path);
            } else {
                VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
                VkPipelineCache old;
                ci.initialDataSize = len; ci.pInitialData = body;
                if (vkCreatePipelineCache(g_dev, &ci, NULL, &old) == VK_SUCCESS) {
                    vkMergePipelineCaches(g_dev, g_pcache, 1, &old);
                    vkDestroyPipelineCache(g_dev, old, NULL);
                    g_pc_saved = len;
                    LOG("pipeline cache: %ld KB from earlier runs\n", (long)(len / 1024));
                }
            }
        }
        free(data);
        fclose(f);
    }
    g_pc_saved_at = now_ms();
}

static void pcache_save(void)
{
    size_t n = 0;
    unsigned char *data;
    FILE *f;
    char tmp[1300];
    g_pc_dirty = 0;
    g_pc_saved_at = now_ms();
    if (!g_pc_path[0] || vkGetPipelineCacheData(g_dev, g_pcache, &n, NULL) != VK_SUCCESS || !n
        || n == g_pc_saved || n > 0xFFFFFFF0u)
        return;
    data = (unsigned char *)malloc(n + 16);
    if (!data) return;
    if (vkGetPipelineCacheData(g_dev, g_pcache, &n, data + 16) == VK_SUCCESS) {
        uint32_t magic = PCACHE_MAGIC, blen = (uint32_t)n;
        uint64_t hash = pcache_hash(data + 16, n);
        memcpy(data, &magic, 4); memcpy(data + 4, &blen, 4); memcpy(data + 8, &hash, 8);
        snprintf(tmp, sizeof tmp, "%s.tmp", g_pc_path);
        f = pcache_fopen(tmp, "wb");
        if (f) {
            int ok = fwrite(data, 1, n + 16, f) == n + 16;
            ok = !fflush(f) && ok;
            ok = !fclose(f) && ok;
            if (ok && pcache_replace(tmp, g_pc_path) == 0) g_pc_saved = n;
            else remove(tmp);
        }
    }
    free(data);
}

static void vk_cache_open(const char *dir, const char *tag)
{
    int n, w;
    if (!nv2a_sc_open(dir, tag)) return;
    spv_open(dir, tag);
    pcache_load(dir);
    n = nv2a_sc_count();
    if (!n) return;
    fprintf(stderr, "  [SHADERS] Vulkan: building %d programs from earlier runs in the background "
            "(%u shaders already SPIR-V)\n", n, g_nspv);
    g_warm_count = n;
    g_warm_t0 = now_ms();
    atomic_store(&g_warm_running, NVK_WORKERS);
    for (w = 0; w < NVK_WORKERS; w++) {
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        /* glslang recurses deeply on long expressions: more than the stack a
         * thread gets by default. */
        pthread_attr_setstacksize(&a, 4u << 20);
        if (pthread_create(&t, &a, warm_main, (void *)(intptr_t)w) != 0) atomic_fetch_sub(&g_warm_running, 1);
        pthread_attr_destroy(&a);
    }
}

static int depth_clamp_now(void)
{
    static int force_clamp = -2;
    if (force_clamp == -2) { const char *v = getenv("RECOMP_GL_DEPTHCLAMP");
                             force_clamp = v ? atoi(v) : -1; }
    return force_clamp >= 0 ? force_clamp : ((g_rs.zclamp & 0xF0u) || g_rs.w_buffer) ? 1 : 0;
}

/* Pipelines being made on a builder: at most NVK_PJOBS at once (a scene's
 * first frame asks for a few dozen); past that they are made here, as before. */
#define NVK_PJOBS 256
typedef struct {
    Nv2aJob        hdr;
    int            used;
    uint32_t       prog, gen, recipe;
    VkShaderModule vs, fs;             /* the program's, when it was ready */
    NvkProgJob    *pj;                 /* or its job, to wait for first */
    VkPipeline     pso;                /* the result */
    double         ms;
} NvkPsoJob;
static NvkPsoJob g_pjobs[NVK_PJOBS];
static int       g_npjobs;             /* slots in use */

static void pso_job_run(Nv2aJob *h)
{
    NvkPsoJob *j = (NvkPsoJob *)h;
    VkShaderModule vs = j->vs, fs = j->fs;
    double t0;
    if (j->pj) {
        /* The program's own job first (done here if no builder has it). Its
         * modules stay alive until the program's slot is freed, and that
         * waits for this job first (pjobs_drop_prog). */
        nvj_wait(&j->pj->hdr);
        vs = j->pj->vs; fs = j->pj->fs;
    }
    t0 = now_ms();
    j->pso = (vs && fs) ? make_pso(vs, fs, j->recipe) : VK_NULL_HANDLE;
    j->ms = now_ms() - t0;
}

static NvkPsoJob *pjob_find(uint32_t prog, uint32_t gen, uint32_t recipe)
{
    int i;
    if (!g_npjobs) return NULL;
    for (i = 0; i < NVK_PJOBS; i++)
        if (g_pjobs[i].used && g_pjobs[i].prog == prog && g_pjobs[i].gen == gen
            && g_pjobs[i].recipe == recipe)
            return &g_pjobs[i];
    return NULL;
}

static void pjob_release(NvkPsoJob *j)
{
    j->used = 0; j->pj = NULL;
    j->vs = j->fs = VK_NULL_HANDLE; j->pso = VK_NULL_HANDLE;
    g_npjobs--;
}

/* Every pipeline job of a program that is going: finished, and let go. A
 * pipeline made for it that nobody took is destroyed: no command buffer can
 * name it. */
static void pjobs_drop_prog(uint32_t prog)
{
    int i;
    if (!g_npjobs) return;
    for (i = 0; i < NVK_PJOBS; i++)
        if (g_pjobs[i].used && g_pjobs[i].prog == prog) {
            nvj_wait(&g_pjobs[i].hdr);
            if (g_pjobs[i].pso) vkDestroyPipeline(g_dev, g_pjobs[i].pso, NULL);
            pjob_release(&g_pjobs[i]);
        }
}

static VkPipeline pso_for(uint32_t prog, uint32_t cls)
{
    static int nob = -1;
    NvkProg *p = &g_prog[prog - 1];
    int blend;
    uint32_t src, dst, cm, i, recipe;
    uint64_t key, h;
    VkPipeline pso = VK_NULL_HANDLE;

    if (nob < 0) nob = env_on("RECOMP_GL_NOBLEND");
    blend = g_rs.blend_enable && !nob;
    src = blend ? (uint32_t)g_rs.blend_src & 0xFFFF : 0;
    dst = blend ? (uint32_t)g_rs.blend_dst & 0xFFFF : 0;
    cm = cmask_of(g_rs.color_mask);
    recipe = (uint32_t)((blend ? 1u : 0u) << 31 | cm << 27 | (src & 0xFFFu) << 12 | (dst & 0xFFFu));
    recipe |= (cls & 3u) << 24;
    if (depth_clamp_now() && g_has_clamp) recipe |= RECIPE_CLAMP;
    key = (uint64_t)p->gen << 32 | recipe;
    key = key * 2 + 1;                       /* never 0: 0 marks an empty slot */
    h = key * 0x9E3779B97F4A7C15ull;
    for (i = 0; i < NVK_PSO_CACHE; i++) {
        NvkPso *e = &g_pso[(h + i) & (NVK_PSO_CACHE - 1)];
        if (e->key == key) return e->pso;
        if (!e->key) break;
    }
    /* Being made on a builder: taken when it is done, or -- unless the draw
     * may be left out -- waited for. */
    {
        NvkPsoJob *j = pjob_find(prog, p->gen, recipe);
        if (j) {
            if (!nvj_done(&j->hdr)) {
                double t0;
                if (g_may_skip) { atomic_fetch_add(&g_n_async_skipped, 1); return VK_NULL_HANDLE; }
                t0 = now_ms();
                nvj_wait(&j->hdr);
                async_wait_note(t0);
            }
            pso = j->pso;
            g_ms_bg_pso += j->ms;
            if (j->ms > g_ms_pso_max) g_ms_pso_max = j->ms;
            pjob_release(j);
            prog_ready(p, 1);              /* its program's job is done too */
            if (pso) {
                g_pc_dirty = 1;
                if (p->skey) {
                    nv2a_sc_recipe_add(p->skey, recipe);
                    if (!warm_pso_put(p->skey, recipe, pso, 0)) {
                        VkPipeline other = warm_pso_get(p->skey, recipe, NULL);
                        if (other) { vkDestroyPipeline(g_dev, pso, NULL); pso = other; }
                    }
                }
            }
            goto have_pso;
        }
    }
    if (p->sid) nv2a_sc_state_recipe(p->sid, recipe);
    {
        int ahead = 0;
        pso = p->skey ? warm_pso_get(p->skey, recipe, &ahead) : VK_NULL_HANDLE;
        if (pso) {
            if (ahead) g_warm_pso_hits++; else g_keep_pso_hits++;
        }
    }
    if (!pso && p->failed) return VK_NULL_HANDLE;
    if (!pso && g_async && g_npjobs < NVK_PJOBS) {
        /* Hand it to a builder -- after the program's own job, if that has
         * not finished -- then leave this draw out, or wait, as above. */
        int ready = prog_ready(p, 0), k;
        if (!ready && !p->pending) return VK_NULL_HANDLE;   /* it failed */
        for (k = 0; k < NVK_PJOBS && g_pjobs[k].used; k++) { }
        if (k < NVK_PJOBS) {
            NvkPsoJob *j = &g_pjobs[k];
            j->used = 1; g_npjobs++;
            j->prog = prog; j->gen = p->gen; j->recipe = recipe;
            j->pso = VK_NULL_HANDLE; j->ms = 0.0;
            if (ready) { j->vs = p->vs; j->fs = p->fs; j->pj = NULL; }
            else       { j->vs = j->fs = VK_NULL_HANDLE; j->pj = &p->job; }
            j->hdr.fn = pso_job_run;
            atomic_store(&j->hdr.state, NVJ_IDLE);
            g_n_async_psos++;
            nvj_submit(&j->hdr);
            return pso_for(prog, cls);
        }
    }
    if (!pso && !prog_ready(p, 1)) return VK_NULL_HANDLE;
    if (!pso) {
        double t0 = now_ms(), dt;
        pso = make_pso(p->vs, p->fs, recipe);
        dt = now_ms() - t0;
        g_ms_pso += dt;
        if (dt > g_ms_pso_max) g_ms_pso_max = dt;
        g_pc_dirty = 1;
        if (pso && p->skey) {
            nv2a_sc_recipe_add(p->skey, recipe);
            if (!warm_pso_put(p->skey, recipe, pso, 0)) {
                /* a builder thread made the same one meanwhile: use that */
                VkPipeline other = warm_pso_get(p->skey, recipe, NULL);
                if (other) { vkDestroyPipeline(g_dev, pso, NULL); pso = other; }
            }
        }
    }
have_pso:
    if (!pso) {
        static int said;
        if (said++ < 10) LOG("pipeline failed (recipe %08X)\n", recipe);
        return VK_NULL_HANDLE;
    }
    g_n_psos++;
    for (i = 0; i < NVK_PSO_CACHE; i++) {
        NvkPso *e = &g_pso[(h + i) & (NVK_PSO_CACHE - 1)];
        if (!e->key) { e->key = key; e->pso = pso; return pso; }
    }
    g_pso[h & (NVK_PSO_CACHE - 1)].key = key;
    g_pso[h & (NVK_PSO_CACHE - 1)].pso = pso;
    return pso;
}


/* ---- geometry kept between draws (vbuf_*) ------------------------------------------
 *
 * The front half's vertex cache (nv2a_gl.c, "geometry kept between frames")
 * converts a draw's vertices once and keeps them; here is where they are
 * kept. Without it every draw's vertices are converted and copied again every
 * frame -- a quarter of the render thread in this title's levels.
 *
 * Kept buffers are ranges of a few large buffers (a buffer and an allocation
 * each would be thousands of both), which the shaders read exactly as they
 * read the arena: the block is the set's vertex buffer and the range's start
 * the draw's first instance. A fill never writes over what it replaces: a
 * frame still on its way through the GPU may be reading that. It takes a new
 * range and the old one is let go when no frame can name it. The shared
 * buffer the front half refills for every one-off draw lives in the frame's
 * arena instead, a new piece for each fill.
 */
typedef struct {
    VkBuffer       buf;
    VkDeviceMemory mem;
    uint8_t       *map;
    uint32_t       size;
    MemRange       fr[1024];
    int            nfr;
} KeptBlock;
static KeptBlock g_kept[NVK_KEPT_BLOCKS];
static uint64_t  g_kept_total, g_kept_used;

typedef struct {
    int      used, stream;
    int      vsrc;                 /* as g_vchunk; -1: nothing in it */
    uint32_t voff, vsize;          /* its vertices: where, and the range taken */
    int      isrc;                 /* likewise its indices; -1: none */
    uint32_t ioff, isize;
    uint32_t serial;               /* stream: the frame its pieces belong to */
} NvkVbuf;
static NvkVbuf  g_vbuf[NVK_MAX_VBUF];
static uint32_t g_vbuf_hint, g_vb_bound;

static int kept_alloc(uint32_t size, uint32_t *block, uint32_t *off)
{
    int i, k, pass;
    size = (size + 63u) & ~63u;
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < NVK_KEPT_BLOCKS; i++) {
            KeptBlock *b = &g_kept[i];
            if (!b->buf) continue;
            for (k = 0; k < b->nfr; k++) {
                if (b->fr[k].size < size) continue;
                *block = (uint32_t)i; *off = (uint32_t)b->fr[k].off;
                b->fr[k].off += size; b->fr[k].size -= size;
                if (!b->fr[k].size) {
                    memmove(&b->fr[k], &b->fr[k + 1], (size_t)(b->nfr - k - 1) * sizeof b->fr[0]);
                    b->nfr--;
                }
                g_kept_used += size;
                return 1;
            }
        }
        for (i = 0; i < NVK_KEPT_BLOCKS; i++) if (!g_kept[i].buf) break;
        if (i == NVK_KEPT_BLOCKS) return 0;
        {
            KeptBlock *b = &g_kept[i];
            uint32_t sz = size > NVK_KEPT_BLOCK ? size : NVK_KEPT_BLOCK;
            void *map = NULL;
            if (!buffer_new(sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                            &b->buf, &b->mem, &map)) { b->buf = VK_NULL_HANDLE; return 0; }
            b->map = (uint8_t *)map; b->size = sz;
            b->nfr = 1; b->fr[0].off = 0; b->fr[0].size = sz;
            g_kept_total += sz;
        }
    }
    return 0;
}

static void kept_free(uint32_t block, uint32_t off, uint32_t size)
{
    KeptBlock *b = &g_kept[block];
    int k;
    size = (size + 63u) & ~63u;
    g_kept_used -= size;
    for (k = 0; k < b->nfr; k++) if (b->fr[k].off > off) break;
    if (k > 0 && b->fr[k - 1].off + b->fr[k - 1].size == off) {
        b->fr[k - 1].size += size;
        if (k < b->nfr && b->fr[k - 1].off + b->fr[k - 1].size == b->fr[k].off) {
            b->fr[k - 1].size += b->fr[k].size;
            memmove(&b->fr[k], &b->fr[k + 1], (size_t)(b->nfr - k - 1) * sizeof b->fr[0]);
            b->nfr--;
        }
    } else if (k < b->nfr && off + size == b->fr[k].off) {
        b->fr[k].off = off; b->fr[k].size += size;
    } else if (b->nfr < (int)(sizeof b->fr / sizeof b->fr[0])) {
        memmove(&b->fr[k + 1], &b->fr[k], (size_t)(b->nfr - k) * sizeof b->fr[0]);
        b->fr[k].off = off; b->fr[k].size = size;
        b->nfr++;
    }   /* else: the list is full, and the range is lost to the block */
}

/* Let a range go once no frame in flight can name it. */
static void kept_release(int src, uint32_t off, uint32_t size)
{
    Garbage g;
    if (src < NVK_ARENA_CHUNKS || !size) return;        /* the arena's: nothing to do */
    memset(&g, 0, sizeof g);
    g.mem.block = -1;
    g.kblock1 = (uint32_t)(src - NVK_ARENA_CHUNKS) + 1; g.koff = off; g.ksize = size;
    junk_add(&g);
}

static int vbuf_ok(uint32_t h) { return h && h <= NVK_MAX_VBUF && g_vbuf[h - 1].used; }

static uint32_t vk_vbuf_new(int stream)
{
    uint32_t i;
    for (i = 0; i < NVK_MAX_VBUF; i++) {
        uint32_t k = (g_vbuf_hint + i) % NVK_MAX_VBUF;
        if (!g_vbuf[k].used) {
            memset(&g_vbuf[k], 0, sizeof g_vbuf[k]);
            g_vbuf[k].used = 1; g_vbuf[k].stream = stream;
            g_vbuf[k].vsrc = g_vbuf[k].isrc = -1;
            g_vbuf_hint = k + 1;
            return k + 1;
        }
    }
    return 0;
}

static void vk_vbuf_free(uint32_t h)
{
    NvkVbuf *b;
    if (!vbuf_ok(h)) return;
    b = &g_vbuf[h - 1];
    kept_release(b->vsrc, b->voff, b->vsize);
    kept_release(b->isrc, b->ioff, b->isize);
    b->used = 0;
    if (g_vb_bound == h) g_vb_bound = 0;
}

/* `n` bytes somewhere a draw can read them: the frame's arena for the shared
 * buffer, a range of kept geometry otherwise. */
static uint8_t *vbuf_place(NvkVbuf *b, uint32_t n, int *src, uint32_t *off)
{
    if (b->stream) {
        int chunk = 0;
        uint8_t *p = (uint8_t *)arena_alloc(n, &chunk, off);
        *src = p ? chunk : -1;
        return p;
    } else {
        uint32_t blk = 0;
        if (!kept_alloc(n, &blk, off)) {
            static int said;
            if (!said++) LOG("out of room for kept geometry (%.0f MB held)\n", (double)g_kept_total / 1048576.0);
            *src = -1;
            return NULL;
        }
        *src = NVK_ARENA_CHUNKS + (int)blk;
        return g_kept[blk].map + *off;
    }
}

static void vk_vbuf_fill(uint32_t h, const float *v, uint32_t vbytes, const void *idx, uint32_t ibytes)
{
    NvkVbuf *b;
    uint8_t *dst;
    if (!vbuf_ok(h)) return;
    b = &g_vbuf[h - 1];
    frame_begin();
    if (b->stream && b->serial != g_frame_serial) {
        b->vsrc = b->isrc = -1;          /* last frame's pieces went with its arena */
        b->serial = g_frame_serial;
    }
    if (v) {
        kept_release(b->vsrc, b->voff, b->vsize);
        /* Sixteen bytes past the end, as vertices(). */
        b->vsize = vbytes + 16;
        dst = vbuf_place(b, b->vsize, &b->vsrc, &b->voff);
        if (dst) memcpy(dst, v, vbytes); else b->vsize = 0;
    }
    if (idx && ibytes) {
        kept_release(b->isrc, b->ioff, b->isize);
        b->isize = ibytes;
        dst = vbuf_place(b, ibytes, &b->isrc, &b->ioff);
        if (dst) memcpy(dst, idx, ibytes); else b->isize = 0;
    }
}

static void attr_table_set(uint32_t stride_floats, const int attr_at[16], uint32_t const_mask,
                           const float const_attr[16][4])
{
    uint32_t i;
    g_attr.stride = stride_floats;
    g_attr.mask = 0;
    g_attr.pad[0] = g_attr.pad[1] = 0;
    for (i = 0; i < 16; i++) {
        if (attr_at[i] >= 0) {
            g_attr.mask |= 1u << i;
            g_attr.off[i] = (uint32_t)attr_at[i];
        } else {
            g_attr.off[i] = 0;
            if (const_mask & (1u << i)) {
                memcpy(g_generic[i], const_attr[i], 16);
                memcpy(g_attr.value[i], const_attr[i], 16);
            }
        }
    }
}

static void vk_vbuf_bind(uint32_t h, uint32_t stride_floats, const int attr_at[16],
                         uint32_t const_mask, const float const_attr[16][4])
{
    NvkVbuf *b;
    g_vchunk = -1;
    g_vb_bound = 0;
    if (!vbuf_ok(h)) return;
    b = &g_vbuf[h - 1];
    frame_begin();
    if (b->stream && b->serial != g_frame_serial) return;
    if (b->vsrc < 0) return;
    g_vchunk = b->vsrc;
    g_vbase = b->voff / 4;
    g_vb_bound = h;
    attr_table_set(stride_floats, attr_at, const_mask, const_attr);
}

/* ---- vertices and draws ----------------------------------------------------------------- */

static void vk_vertices(const float *v, uint32_t nverts, uint32_t stride_floats,
                        const int attr_at[16], uint32_t const_mask,
                        const float const_attr[16][4])
{
    uint32_t bytes = nverts * stride_floats * (uint32_t)sizeof(float);
    uint32_t off = 0;
    int chunk = 0;
    void *dst;
    T0();

    frame_begin();
    g_vb_bound = 0;
    /* Sixteen bytes past the end: an attribute of fewer than four floats at
     * the end of the last vertex is still read as four. */
    dst = arena_alloc(bytes + 16, &chunk, &off);
    if (!dst) { g_vchunk = -1; return; }
    if (bytes) memcpy(dst, v, bytes);
    g_vchunk = chunk;
    g_vbase = off / 4;                    /* vertex 0, in floats from the chunk's start */
    attr_table_set(stride_floats, attr_at, const_mask, const_attr);
    TADD(g_t_verts);
}

static int fan_indices(uint32_t nverts)
{
    uint32_t n, i, *p;
    void *map = NULL;
    if (g_fan && g_fan_verts >= nverts) return 1;
    n = 1024;
    while (n < nverts) n *= 2;
    if (g_fan) {
        Garbage g;
        memset(&g, 0, sizeof g);
        g.mem.block = -1; g.buf = g_fan; g.bmem = g_fan_mem;
        junk_add(&g);
        g_fan = VK_NULL_HANDLE;
    }
    g_fan_verts = 0;
    if (!buffer_new((VkDeviceSize)(n - 2) * 3 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &g_fan, &g_fan_mem, &map))
        return 0;
    p = (uint32_t *)map;
    for (i = 0; i + 2 < n; i++) { p[i*3] = 0; p[i*3+1] = i + 1; p[i*3+2] = i + 2; }
    g_fan_verts = n;
    return 1;
}

/* The draw's constants, uniform structs and fetch table into the arena --
 * each only when it differs from the copy already there -- all in ONE chunk,
 * because one descriptor set names one buffer for the four of them. */
static int upload_uniforms(void)
{
    uint32_t a = g_ualign, szc = (uint32_t)sizeof g_consts, need, off = 0, pos = 0;
    uint32_t cvu = (g_vu_size + a - 1) / a * a, cfu = (g_fu_size + a - 1) / a * a;
    uint32_t cat = ((uint32_t)sizeof g_attr + a - 1) / a * a, cc = (szc + a - 1) / a * a;
    int dc, dvu, dat, dfu, chunk = 0;
    uint8_t *dst;

    uint32_t vu_lo = g_vu_lo, vu_hi = g_vu_hi, fu_lo = g_fu_lo, fu_hi = g_fu_hi;
    int full_copy;

    dc  = g_uchunk < 0 || g_consts_dirty;
    if (vu_hi > g_vu_size) vu_hi = g_vu_size;
    if (fu_hi > g_fu_size) fu_hi = g_fu_size;
    dvu = g_uchunk < 0 || (vu_lo < vu_hi && memcmp(g_vu + vu_lo, g_vu_sent + vu_lo, vu_hi - vu_lo) != 0);
    dat = g_uchunk < 0 || memcmp(&g_attr, &g_attr_sent, sizeof g_attr) != 0;
    dfu = g_uchunk < 0 || (fu_lo < fu_hi && memcmp(g_fu + fu_lo, g_fu_sent + fu_lo, fu_hi - fu_lo) != 0);
    full_copy = g_uchunk < 0;
    g_vu_lo = g_fu_lo = 0xFFFFFFFFu; g_vu_hi = g_fu_hi = 0;
    need = (dc ? cc : 0) + (dvu ? cvu : 0) + (dat ? cat : 0) + (dfu ? cfu : 0);
    /* How alike consecutive draws are, for the 600-frame line: nothing new
     * but the vertices; only the program's constants; only those and the
     * vertex stage's uniforms. */
    if (!need) g_n_u_same++;
    else if (!dfu && !dat) { if (!dvu) g_n_u_conly++; else g_n_u_vonly++; }
    if (!need) return 1;
    dst = (uint8_t *)arena_alloc(need, &chunk, &off);
    if (!dst) return 0;
    if (chunk != g_uchunk && need != cc + cvu + cat + cfu) {
        /* The arena moved on to another chunk: everything goes again, there. */
        dc = dvu = dat = dfu = 1;
        full_copy = 1;
        dst = (uint8_t *)arena_alloc(cc + cvu + cat + cfu, &chunk, &off);
        if (!dst) return 0;
    }
    g_uchunk = chunk;
    if (dc)  { memcpy(dst + pos, g_consts, szc); g_off_c = off + pos; pos += cc; g_consts_dirty = 0; }
    if (dvu) {
        memcpy(dst + pos, g_vu, g_vu_size);
        if (full_copy) memcpy(g_vu_sent, g_vu, g_vu_size);
        else if (vu_lo < vu_hi) memcpy(g_vu_sent + vu_lo, g_vu + vu_lo, vu_hi - vu_lo);
        g_off_vu = off + pos; pos += cvu;
    }
    if (dat) { memcpy(dst + pos, &g_attr, sizeof g_attr); g_attr_sent = g_attr;
               g_off_at = off + pos; pos += cat; }
    if (dfu) {
        memcpy(dst + pos, g_fu, g_fu_size);
        if (full_copy) memcpy(g_fu_sent, g_fu, g_fu_size);
        else if (fu_lo < fu_hi) memcpy(g_fu_sent + fu_lo, g_fu + fu_lo, fu_hi - fu_lo);
        g_off_fu = off + pos;
    }
    return 1;
}

/* The set that names this frame's buffers: vertices in chunk `vc`, the rest
 * in chunk `uc`. Made once per pair and kept: the chunks are never freed. */
static VkDescriptorSet buffers_set(int vc, int uc)
{
    NvkFrame *f = &g_frame[g_slot];
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorBufferInfo bi[5];
    VkWriteDescriptorSet wr[5];
    VkDescriptorSet set;
    int i;
    if (f->set0[vc][uc]) return f->set0[vc][uc];
    ai.descriptorPool = g_buf_pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &g_dsl_buf;
    if (vkAllocateDescriptorSets(g_dev, &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    memset(bi, 0, sizeof bi);
    memset(wr, 0, sizeof wr);
    bi[0].buffer = vc < NVK_ARENA_CHUNKS ? f->chunk[vc].buf : g_kept[vc - NVK_ARENA_CHUNKS].buf;
    bi[0].range = VK_WHOLE_SIZE;
    bi[1].buffer = f->chunk[uc].buf; bi[1].range = sizeof g_consts;
    bi[2].buffer = f->chunk[uc].buf; bi[2].range = g_vu_size;
    bi[3].buffer = f->chunk[uc].buf; bi[3].range = sizeof g_attr;
    bi[4].buffer = f->chunk[uc].buf; bi[4].range = g_fu_size;
    for (i = 0; i < 5; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = set; wr[i].dstBinding = (uint32_t)i; wr[i].descriptorCount = 1;
        wr[i].pBufferInfo = &bi[i];
    }
    wr[NV2A_VK_BIND_VERTS].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr[NV2A_VK_BIND_CONSTS].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    wr[NV2A_VK_BIND_VU].descriptorType     = g_ubo_type;
    wr[NV2A_VK_BIND_ATTRS].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    wr[NV2A_VK_BIND_FU].descriptorType     = g_ubo_type;
    vkUpdateDescriptorSets(g_dev, 5, wr, 0, NULL);
    f->set0[vc][uc] = set;
    return set;
}

/* A set for four textures (handles; 0: the black one), from the frame's
 * pool. One per distinct four a frame. */
static VkDescriptorSet textures_set(const uint32_t t[4])
{
    NvkFrame *f = &g_frame[g_slot];
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorImageInfo ii[4];
    VkWriteDescriptorSet wr;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t h = (t[0] * 0x9E3779B1u) ^ (t[1] * 0x85EBCA77u) ^ (t[2] * 0xC2B2AE3Du) ^ (t[3] * 0x27D4EB2Fu);
    uint32_t i, slot = 0xFFFFFFFFu;
    int u;
    h ^= h >> 15;
    for (i = 0; i < 8; i++) {
        uint32_t k = (h + i) & (NVK_TEXSET_MAP - 1);
        if (!g_tsmap[k].set) { slot = k; break; }
        if (!memcmp(g_tsmap[k].t, t, sizeof g_tsmap[k].t)) return g_tsmap[k].set;
    }
    for (;;) {
        if (f->tpool_cur < f->ntpool) {
            ai.descriptorPool = f->tpool[f->tpool_cur];
            ai.descriptorSetCount = 1; ai.pSetLayouts = &g_dsl_tex;
            if (vkAllocateDescriptorSets(g_dev, &ai, &set) == VK_SUCCESS) break;
            f->tpool_cur++;
            continue;
        }
        if (f->ntpool == sizeof f->tpool / sizeof f->tpool[0]) return VK_NULL_HANDLE;
        {
            VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
            VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * 1024 };
            pi.maxSets = 1024; pi.poolSizeCount = 1; pi.pPoolSizes = &ps;
            if (vkCreateDescriptorPool(g_dev, &pi, NULL, &f->tpool[f->ntpool]) != VK_SUCCESS) return VK_NULL_HANDLE;
            f->ntpool++;
        }
    }
    for (u = 0; u < 4; u++) {
        NvkTex *x = &g_tex[(t[u] ? t[u] : g_black) - 1];
        ii[u].sampler = x->smp; ii[u].imageView = x->view;
        ii[u].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    memset(&wr, 0, sizeof wr);
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = set; wr.descriptorCount = 4;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = ii;
    vkUpdateDescriptorSets(g_dev, 1, &wr, 0, NULL);
    g_n_texsets++;
    if (slot != 0xFFFFFFFFu) {
        memcpy(g_tsmap[slot].t, t, sizeof g_tsmap[slot].t);
        g_tsmap[slot].set = set;
    }
    return set;
}

static int bind_textures(VkPipelineLayout pl, uint32_t set_idx, const uint32_t t[4])
{
    if (g_has_push_desc) {
        VkDescriptorImageInfo ii[4];
        VkWriteDescriptorSet wr;
        int u;
        for (u = 0; u < 4; u++) {
            NvkTex *x = &g_tex[(t[u] ? t[u] : g_black) - 1];
            ii[u].sampler = x->smp;
            ii[u].imageView = x->view;
            ii[u].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        memset(&wr, 0, sizeof wr);
        wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr.descriptorCount = 4;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = ii;
        p_CmdPushDescriptorSetKHR(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, set_idx, 1, &wr);
        return 1;
    }
    {
        VkDescriptorSet ts = textures_set(t);
        if (!ts) return 0;
        vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, set_idx, 1, &ts, 0, NULL);
        return 1;
    }
}

/* Everything the open pass needs for a draw that it does not have yet. */
static int encode_state(uint32_t cls, VkPrimitiveTopology topo)
{
    static int cull_on = -1, flip = -1;
    NvkRT *rt = &g_rt[g_cur_rt - 1];
    VkPipeline pso;
    VkDescriptorSet set0;
    VkRect2D sc;
    uint32_t dyn[4], t[4];
    int cull, wind, dt, dw, dfunc, st, u;

    if (cull_on < 0) { cull_on = !env_on("RECOMP_GL_NOCULL"); flip = env_on("RECOMP_GL_CULLFLIP"); }
    if (g_vchunk < 0) return 0;

    pso = pso_for(g_cur_prog, cls);
    if (!pso) return 0;

    /* The scissor, inside the target. */
    if (g_rs.scissor_enable) {
        uint32_t x0 = g_rs.scissor[0], y0 = g_rs.scissor[1];
        uint32_t x1 = g_rs.scissor[2], y1 = g_rs.scissor[3];
        if (x1 > rt->pw) x1 = rt->pw;
        if (y1 > rt->ph) y1 = rt->ph;
        if (x0 > x1) x0 = x1;
        if (y0 > y1) y0 = y1;
        sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
        sc.extent.width = x1 - x0; sc.extent.height = y1 - y0;
    } else {
        sc.offset.x = sc.offset.y = 0;
        sc.extent.width = rt->pw; sc.extent.height = rt->ph;
    }
    if (!sc.extent.width || !sc.extent.height) return 0;      /* clipped to nothing */

    if (!upload_uniforms()) return 0;
    set0 = buffers_set(g_vchunk, g_uchunk);
    if (!set0) return 0;

    if (!E.valid || E.pso != pso) { vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pso); E.pso = pso; }
    if (!E.valid || E.topo != (int)topo) { p_SetPrimitiveTopology(g_cb, topo); E.topo = (int)topo; }

    /* Depth and stencil. A depth test that is off neither tests nor writes
     * -- OpenGL's rule, and Vulkan's too; likewise the stencil. */
    dt = g_rs.depth_test ? 1 : 0;
    dw = dt && g_rs.depth_write;
    dfunc = (int)cmp_of((uint32_t)g_rs.depth_func);
    st = g_rs.stencil_test ? 1 : 0;
    if (!E.valid || E.dt != dt) { p_SetDepthTestEnable(g_cb, dt ? VK_TRUE : VK_FALSE); E.dt = dt; }
    if (!E.valid || E.dw != dw) { p_SetDepthWriteEnable(g_cb, dw ? VK_TRUE : VK_FALSE); E.dw = dw; }
    if (!E.valid || E.dfunc != dfunc) { p_SetDepthCompareOp(g_cb, (VkCompareOp)dfunc); E.dfunc = dfunc; }
    if (!E.valid || E.st != st) { p_SetStencilTestEnable(g_cb, st ? VK_TRUE : VK_FALSE); E.st = st; }
    {
        /* Set even where the test is off: dynamic state has to have a value
         * before a draw. */
        uint32_t sf = st ? g_rs.stencil_func : 0x207, ops, rm, wm;
        VkStencilOp o0 = st ? sop_of(g_rs.stencil_op[0]) : VK_STENCIL_OP_KEEP;
        VkStencilOp o1 = st ? sop_of(g_rs.stencil_op[1]) : VK_STENCIL_OP_KEEP;
        VkStencilOp o2 = st ? sop_of(g_rs.stencil_op[2]) : VK_STENCIL_OP_KEEP;
        if (sf < 0x200 || sf > 0x207) sf = 0x207;
        ops = (uint32_t)o0 | (uint32_t)o1 << 4 | (uint32_t)o2 << 8;
        rm = st ? g_rs.stencil_rmask & 0xFFu : 0xFFu;
        wm = st ? g_rs.stencil_wmask & 0xFFu : 0xFFu;
        if (!E.valid || E.sfunc != sf || E.sops != ops) {
            /* fail, pass, depth-fail: Vulkan's order, not the register's */
            p_SetStencilOp(g_cb, VK_STENCIL_FACE_FRONT_AND_BACK, o0, o2, o1, cmp_of(sf));
            E.sfunc = sf; E.sops = ops;
        }
        if (!E.valid || E.srmask != rm) { vkCmdSetStencilCompareMask(g_cb, VK_STENCIL_FACE_FRONT_AND_BACK, rm); E.srmask = rm; }
        if (!E.valid || E.swmask != wm) { vkCmdSetStencilWriteMask(g_cb, VK_STENCIL_FACE_FRONT_AND_BACK, wm); E.swmask = wm; }
    }
    /* The reference whether or not this draw tests the stencil (see the
     * Metal backend: a pass starts without one). */
    if (!E.valid || E.sref != (g_rs.stencil_ref & 0xFFu)) {
        vkCmdSetStencilReference(g_cb, VK_STENCIL_FACE_FRONT_AND_BACK, g_rs.stencil_ref & 0xFFu);
        E.sref = g_rs.stencil_ref & 0xFFu;
    }

    /* Culling: the registers hold GL's enums (0x404 front, 0x405 back, 0x408
     * both; 0x900 clockwise, 0x901 counter-clockwise). With the viewport
     * turned over, winding on the framebuffer is what it is on Metal. */
    cull = (cull_on && g_rs.cull_enable)
         ? (g_rs.cull_face == 0x404 ? 1 : g_rs.cull_face == 0x408 ? 3 : 2) : 0;
    wind = (g_rs.front_face == 0x901) ^ flip;
    if (!E.valid || E.cull != cull) {
        p_SetCullMode(g_cb, cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT
                            : cull == 3 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE);
        E.cull = cull;
    }
    if (!E.valid || E.wind != wind) {
        p_SetFrontFace(g_cb, wind ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
        E.wind = wind;
    }
    /* Polygon offset, as glPolygonOffset's units and factor. Toggle
     * depthBiasEnable dynamically so Early-Z / Hi-Z / LRZ stays active on
     * the ~95% of draws without polygon offset. */
    {
        int ben = g_rs.poly_offset ? 1 : 0;
        if (!E.valid || E.bias_en != ben) {
            p_SetDepthBiasEnable(g_cb, ben ? VK_TRUE : VK_FALSE);
            E.bias_en = ben;
        }
        if (ben) {
            float bu = g_rs.poly_offset_units;
            float bf = g_rs.poly_offset_factor;
            if (!E.valid || E.bias_u != bu || E.bias_f != bf) {
                vkCmdSetDepthBias(g_cb, bu, 0.0f, bf);
                E.bias_u = bu; E.bias_f = bf;
            }
        }
    }
    if (!E.valid || memcmp(&E.sc, &sc, sizeof sc)) { vkCmdSetScissor(g_cb, 0, 1, &sc); E.sc = sc; }

    /* Buffers: one set, four offsets. */
    dyn[0] = g_off_c; dyn[1] = g_off_vu; dyn[2] = g_off_at; dyn[3] = g_off_fu;
    if (!E.valid || E.set0 != set0 || memcmp(E.dyn, dyn, sizeof dyn)) {
        vkCmdBindDescriptorSets(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pl, NV2A_VK_SET_BUFFERS, 1,
                                &set0, 4, dyn);
        E.set0 = set0; memcpy(E.dyn, dyn, sizeof dyn);
    }

    /* Textures. Nothing bound reads as (0, 0, 0, 1), as OpenGL gives it --
     * and so does the picture of the target being drawn into, which Vulkan
     * cannot sample (the front half takes a snapshot for that). */
    for (u = 0; u < 4; u++) {
        t[u] = g_bound[u];
        if (!tex_ok(t[u]) || t[u] == rt->color) t[u] = 0;
    }
    if (!E.valid || memcmp(E.tex, t, sizeof t)) {
        if (!bind_textures(g_pl, NV2A_VK_SET_TEXTURES, t)) return 0;
        memcpy(E.tex, t, sizeof t);
    }
    E.valid = 1;
    return 1;
}

/* Transition any bound render-target texture to SHADER_READ_ONLY_OPTIMAL
 * outside the active pass, only when a draw actually samples it. */
static void ensure_bound_textures_readable(void)
{
    uint32_t rt_col = rt_ok(g_cur_rt) ? g_rt[g_cur_rt - 1].color : 0;
    int u;
    for (u = 0; u < 4; u++) {
        uint32_t h = g_bound[u];
        if (!tex_ok(h) || h == rt_col) continue;
        if (g_tex[h - 1].layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            enc_end();
            frame_begin();
            if (!g_cb) return;
            tex_layout(&g_tex[h - 1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
}

static void draw_do(int prim, uint32_t count);
static void vk_draw(int prim, uint32_t count)
{
    T0();
    draw_do(prim, count);
    TADD(g_t_draw);
}

static void draw_do(int prim, uint32_t count)
{
    if (!count || !rt_ok(g_cur_rt) || !prog_ok(g_cur_prog)) return;
    g_n_draw_calls++;
    if (prim >= NV2A_PRIM_TRIANGLES && g_rs.cull_enable && g_rs.cull_face == 0x408) {
        static int nocull = -1;
        if (nocull < 0) nocull = env_on("RECOMP_GL_NOCULL");
        if (!nocull) return;                          /* front and back culled */
    }
    ensure_bound_textures_readable();
    if (!enc_begin()) return;
    switch (prim) {
    case NV2A_PRIM_POINTS:
        if (!encode_state(2, VK_PRIMITIVE_TOPOLOGY_POINT_LIST)) return;
        break;
    case NV2A_PRIM_LINES:
        if (!encode_state(1, VK_PRIMITIVE_TOPOLOGY_LINE_LIST)) return;
        break;
    case NV2A_PRIM_LINE_STRIP:
        if (!encode_state(1, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP)) return;
        break;
    case NV2A_PRIM_TRIANGLE_STRIP:
        if (!encode_state(0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)) return;
        break;
    case NV2A_PRIM_LINE_LOOP: {
        /* A strip that comes back to the start. */
        uint32_t off = 0, i, *ix;
        int chunk = 0;
        ix = (uint32_t *)arena_alloc((count + 1) * 4, &chunk, &off);
        if (!ix) return;
        for (i = 0; i < count; i++) ix[i] = i;
        ix[count] = 0;
        if (!encode_state(1, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP)) return;
        vkCmdBindIndexBuffer(g_cb, g_frame[g_slot].chunk[chunk].buf, off, VK_INDEX_TYPE_UINT32);
        E.ibuf = VK_NULL_HANDLE;
        vkCmdDrawIndexed(g_cb, count + 1, 1, 0, 0, g_vbase);
        g_n_draws++; g_draws_since_submit++;
        return;
    }
    case NV2A_PRIM_TRIANGLE_FAN:
        if (count < 3 || !fan_indices(count)) return;
        if (!encode_state(0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)) return;
        vkCmdBindIndexBuffer(g_cb, g_fan, 0, VK_INDEX_TYPE_UINT32);
        E.ibuf = VK_NULL_HANDLE;
        vkCmdDrawIndexed(g_cb, (count - 2) * 3, 1, 0, 0, g_vbase);
        g_n_draws++; g_draws_since_submit++;
        return;
    default:
        if (!encode_state(0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)) return;
        break;
    }
    vkCmdDraw(g_cb, count, 1, 0, g_vbase);
    g_n_draws++; g_draws_since_submit++;
}

/* A draw of the bound kept buffer through its index list. Fans are Vulkan's
 * own here (the list cannot be rewritten); a loop is drawn as a strip and
 * loses its closing segment. */
static void vk_draw_indexed(int prim, uint32_t count, int idx32)
{
    NvkVbuf *b;
    VkPrimitiveTopology topo;
    uint32_t cls = 0;
    if (!count || !vbuf_ok(g_vb_bound) || !rt_ok(g_cur_rt) || !prog_ok(g_cur_prog)) return;
    b = &g_vbuf[g_vb_bound - 1];
    if (b->isrc < 0) return;
    g_n_draw_calls++;
    if (prim >= NV2A_PRIM_TRIANGLES && g_rs.cull_enable && g_rs.cull_face == 0x408) {
        static int nocull = -1;
        if (nocull < 0) nocull = env_on("RECOMP_GL_NOCULL");
        if (!nocull) return;
    }
    switch (prim) {
    case NV2A_PRIM_POINTS:         topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; cls = 2; break;
    case NV2A_PRIM_LINES:          topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; cls = 1; break;
    case NV2A_PRIM_LINE_LOOP:
    case NV2A_PRIM_LINE_STRIP:     topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; cls = 1; break;
    case NV2A_PRIM_TRIANGLE_STRIP: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    case NV2A_PRIM_TRIANGLE_FAN:   topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
    default:                       topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    }
    ensure_bound_textures_readable();
    if (!enc_begin()) return;
    if (!encode_state(cls, topo)) return;
    {
        VkBuffer ib = b->isrc < NVK_ARENA_CHUNKS ? g_frame[g_slot].chunk[b->isrc].buf
                                                 : g_kept[b->isrc - NVK_ARENA_CHUNKS].buf;
        VkIndexType it = idx32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        if (E.ibuf != ib || E.ioff != b->ioff || E.itype != it) {
            vkCmdBindIndexBuffer(g_cb, ib, b->ioff, it);
            E.ibuf = ib; E.ioff = b->ioff; E.itype = it;
        }
    }
    vkCmdDrawIndexed(g_cb, count, 1, 0, 0, g_vbase);
    g_n_draws++; g_draws_since_submit++;
}

/* ---- clears -------------------------------------------------------------------------------------- */

static void vk_clear(unsigned mask, const float rgba[4], float depth,
                     uint32_t stencil, const uint32_t rect[4])
{
    NvkRT *rt;
    uint32_t x0 = 0, y0 = 0, x1, y1, n = 0;
    VkClearAttachment at[2];
    VkClearRect cr;
    int full;

    mask &= 7u;
    if (!mask || !rt_ok(g_cur_rt)) return;
    rt = &g_rt[g_cur_rt - 1];
    x1 = rt->pw; y1 = rt->ph;
    if (rect) {
        x0 = rect[0] < rt->pw ? rect[0] : rt->pw;
        y0 = rect[1] < rt->ph ? rect[1] : rt->ph;
        x1 = rect[2] < rt->pw ? rect[2] : rt->pw;
        y1 = rect[3] < rt->ph ? rect[3] : rt->ph;
        if (x1 <= x0 || y1 <= y0) return;
    }
    full = (x0 == 0 && y0 == 0 && x1 == rt->pw && y1 == rt->ph);

    /* At the start of a pass (or when clearing every attachment of the target),
     * use the pass's load operation: a mobile tiler does it as the tiles are
     * set up, resets LRZ/Hi-Z, and avoids loading stale tile memory. */
    if (full && (!g_in_pass || mask == 7u)) {
        if (g_in_pass) enc_end();
        if (mask & 1) memcpy(g_pending_clear.rgba, rgba, sizeof g_pending_clear.rgba);
        if (mask & 2) g_pending_clear.depth = depth;
        if (mask & 4) g_pending_clear.stencil = stencil;
        g_pending_clear.mask |= mask;
        g_n_load_clears++;
        return;
    }

    /* Anywhere else, the pass's own clear: it ignores the scissor, the write
     * masks and every test, as the console's does. */
    if (!enc_begin()) return;
    memset(at, 0, sizeof at);
    if (mask & 1) {
        at[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        memcpy(at[n].clearValue.color.float32, rgba, 4 * sizeof(float));
        n++;
    }
    if (mask & 6) {
        at[n].aspectMask = ((mask & 2) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)
                         | ((mask & 4) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        at[n].clearValue.depthStencil.depth = depth;
        at[n].clearValue.depthStencil.stencil = stencil & 0xFFu;
        n++;
    }
    cr.rect.offset.x = (int32_t)x0; cr.rect.offset.y = (int32_t)y0;
    cr.rect.extent.width = x1 - x0; cr.rect.extent.height = y1 - y0;
    cr.baseArrayLayer = 0; cr.layerCount = 1;
    vkCmdClearAttachments(g_cb, n, at, 1, &cr);
    g_n_rect_clears++;
}

/* ---- the window ---------------------------------------------------------------------
 *
 * A flip draws the finished frame into a swapchain image in the frame's own
 * command buffer and queues it. Nothing here waits for the display: the
 * swapchain is MAILBOX where the device has it (the newest frame wins at each
 * refresh, as in the Metal window), so a boot sequence running at hundreds of
 * frames a second is not held to sixty. With only FIFO, a flip that comes
 * sooner than 4 ms after the last one shown is not shown.
 * PUNISHER_VK_PRESENT=fifo (or RECOMP_VK_VSYNC=1) asks for FIFO.
 *
 * Android turns the picture with the device. Rather than have the compositor
 * do it every frame, the swapchain is made in the display's own orientation
 * (preTransform = the current one) and the picture is turned as it is drawn.
 * RECOMP_VK_PREROTATE=0 leaves it to the compositor.
 */
static struct {
    void          *win;          /* the SDL_Window the surface was made from */
    VkSurfaceKHR   surf;
    VkSwapchainKHR sc;
    VkFormat       fmt;
    VkExtent2D     ext;
    uint32_t       n;
    VkImage        img[8];
    VkImageView    view[8];
    VkPipeline     blit;
    VkFormat       blit_fmt;
    VkShaderModule bvs, bfs;
    int            rot;          /* quarter turns the picture is drawn with */
    int            fifo;
    int            stale;        /* to be made again at the next flip */
    double         last_ms, retry_ms;
} W;

static const char *BLIT_VS =
"#version 450\n"
"layout(push_constant) uniform P { vec4 rot; } p;   // cos, sin of the turn\n"
"layout(location = 0) out vec2 uv;\n"
"void main() {\n"
"    vec2 q = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
"    vec2 c = q * 2.0 - 1.0;\n"
"    uv = q;\n"
"    gl_Position = vec4(c.x * p.rot.x - c.y * p.rot.y, c.x * p.rot.y + c.y * p.rot.x, 0.0, 1.0);\n"
"}\n";
static const char *BLIT_FS =
"#version 450\n"
"layout(set = 0, binding = 0) uniform sampler2D t;\n"
"layout(location = 0) in vec2 uv;\n"
"layout(location = 0) out vec4 frag;\n"
"void main() { frag = vec4(texture(t, uv).rgb, 1.0); }\n";

static void swapchain_drop(int surface_too)
{
    uint32_t i;
    if (!W.sc && !W.surf) return;
    vkDeviceWaitIdle(g_dev);
    for (i = 0; i < W.n; i++) if (W.view[i]) vkDestroyImageView(g_dev, W.view[i], NULL);
    memset(W.view, 0, sizeof W.view);
    W.n = 0;
    if (W.sc) { vkDestroySwapchainKHR(g_dev, W.sc, NULL); W.sc = VK_NULL_HANDLE; }
    if (surface_too && W.surf) { vkDestroySurfaceKHR(g_inst, W.surf, NULL); W.surf = VK_NULL_HANDLE; W.win = NULL; }
}

static int blit_pipeline(VkFormat fmt)
{
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    if (W.blit && W.blit_fmt == fmt) return 1;
    if (W.blit) { vkDeviceWaitIdle(g_dev); vkDestroyPipeline(g_dev, W.blit, NULL); W.blit = VK_NULL_HANDLE; }
    if (!W.bvs) W.bvs = compile_fn(BLIT_VS, 0, "the window's shader");
    if (!W.bfs) W.bfs = compile_fn(BLIT_FS, 1, "the window's shader");
    if (!W.bvs || !W.bfs) return 0;
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;   st[0].module = W.bvs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = W.bfs; st[1].pName = "main";
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1; vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ba, 0, sizeof ba);
    ba.colorWriteMask = 0xF;
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &fmt;
    ci.pNext = &ri;
    ci.stageCount = 2; ci.pStages = st;
    ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp;
    ci.pRasterizationState = &rs; ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb; ci.pDynamicState = &dy;
    ci.layout = g_pl_blit;
    if (vkCreateGraphicsPipelines(g_dev, g_pcache, 1, &ci, NULL, &W.blit) != VK_SUCCESS) { W.blit = VK_NULL_HANDLE; return 0; }
    W.blit_fmt = fmt;
    return 1;
}

/* A swapchain on the host's window, made or remade as needed. 0 while there
 * is nothing to show a frame on. */
static int swapchain_ensure(void)
{
    SDL_Window *win = nv_window_sdl ? (SDL_Window *)nv_window_sdl() : NULL;
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR fmts[64];
    VkPresentModeKHR modes[16];
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkSwapchainKHR old;
    VkBool32 ok = VK_FALSE;
    uint32_t nf = 64, nm = 16, i, pick = 0;
    const char *vs = getenv("RECOMP_VK_VSYNC"), *pr = getenv("RECOMP_VK_PREROTATE");
    const char *pm = getenv("PUNISHER_VK_PRESENT");      /* fifo (default) or mailbox */
    int want_fifo = !((vs && vs[0] == '0') || (pm && !strcmp(pm, "mailbox")));

    if (!win) return 0;
    if (W.sc && W.win == (void *)win && !W.stale) return 1;
    if (now_ms() < W.retry_ms) return 0;
    W.retry_ms = now_ms() + 250.0;              /* a failure is not retried every frame */
    if (W.win != (void *)win) swapchain_drop(1);
    if (!W.surf) {
        if (!SDL_Vulkan_CreateSurface(win, g_inst, &W.surf)) {
            static int said;
            if (said++ < 3) LOG("no surface on the window: %s\n", SDL_GetError());
            W.surf = VK_NULL_HANDLE;
            return 0;
        }
        W.win = (void *)win;
    }
    if (vkGetPhysicalDeviceSurfaceSupportKHR(g_phys, g_qfam, W.surf, &ok) != VK_SUCCESS || !ok) {
        static int said;
        if (!said++) LOG("the device cannot present to this window\n");
        return 0;
    }
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, W.surf, &caps) != VK_SUCCESS) { swapchain_drop(1); return 0; }
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, W.surf, &nf, fmts) < 0 || !nf) return 0;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, W.surf, &nm, modes) < 0) nm = 0;

    /* 8-bit UNORM, not sRGB: the title's colours are already display values. */
    for (i = 0; i < nf; i++) if (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) { pick = i; break; }
    if (i == nf) for (i = 0; i < nf; i++) if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) { pick = i; break; }

    ci.surface = W.surf;
    ci.minImageCount = caps.minImageCount + 1 < 3 ? 3 : caps.minImageCount + 1;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = fmts[pick].format; ci.imageColorSpace = fmts[pick].colorSpace;
    ci.imageExtent = caps.currentExtent;
    if (ci.imageExtent.width == 0xFFFFFFFFu) {
        int dw = 0, dh = 0;
        SDL_Vulkan_GetDrawableSize(win, &dw, &dh);
        ci.imageExtent.width = (uint32_t)dw; ci.imageExtent.height = (uint32_t)dh;
    }
    if (!ci.imageExtent.width || !ci.imageExtent.height) return 0;
    W.rot = 0;
    ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    if (!(pr && pr[0] == '0')) {
        if (caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR) W.rot = 1;
        else if (caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR) W.rot = 2;
        else if (caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR) W.rot = 3;
        if (W.rot) ci.preTransform = caps.currentTransform;
    }
    if (!(caps.supportedTransforms & ci.preTransform)) { ci.preTransform = caps.currentTransform; W.rot = 0; }
    if (W.rot & 1) {
        /* currentExtent is the window as the user sees it; the images are in
         * the display's own orientation. */
        uint32_t t = ci.imageExtent.width; ci.imageExtent.width = ci.imageExtent.height; ci.imageExtent.height = t;
    }
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                      ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (!want_fifo)
        for (i = 0; i < nm; i++) if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) ci.presentMode = modes[i];
    W.fifo = ci.presentMode == VK_PRESENT_MODE_FIFO_KHR;
    ci.clipped = VK_TRUE;
    old = W.sc;
    ci.oldSwapchain = old;
    if (old) {
        vkDeviceWaitIdle(g_dev);
        for (i = 0; i < W.n; i++) if (W.view[i]) vkDestroyImageView(g_dev, W.view[i], NULL);
        memset(W.view, 0, sizeof W.view);
        W.n = 0;
    }
    W.stale = 0;
    if (vkCreateSwapchainKHR(g_dev, &ci, NULL, &W.sc) != VK_SUCCESS) {
        W.sc = VK_NULL_HANDLE;
        if (old) vkDestroySwapchainKHR(g_dev, old, NULL);
        LOG("could not make a swapchain\n");
        return 0;
    }
    if (old) vkDestroySwapchainKHR(g_dev, old, NULL);
    W.fmt = ci.imageFormat; W.ext = ci.imageExtent;
    W.n = 8;
    if (vkGetSwapchainImagesKHR(g_dev, W.sc, &W.n, W.img) < 0) W.n = 0;
    for (i = 0; i < W.n; i++) {
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = W.img[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = W.fmt;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1; vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(g_dev, &vi, NULL, &W.view[i]) != VK_SUCCESS) W.view[i] = VK_NULL_HANDLE;
    }
    if (!W.n || !blit_pipeline(W.fmt)) { swapchain_drop(0); return 0; }
    LOG("window: %ux%u swapchain, %u images, %s, %s%s\n", W.ext.width, W.ext.height, W.n,
        W.fmt == VK_FORMAT_R8G8B8A8_UNORM ? "RGBA8" : W.fmt == VK_FORMAT_B8G8R8A8_UNORM ? "BGRA8" : "another format",
        W.fifo ? "FIFO" : "MAILBOX", W.rot ? ", picture pre-rotated" : "");
    W.retry_ms = 0.0;
    return 1;
}

/* Draw target `rt`'s picture into the next swapchain image, in the frame's
 * command buffer. Sets g_flip for submit(). */
static void window_draw(NvkRT *rt)
{
    static const float ROT[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
    NvkFrame *f;
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkViewport vp;
    VkRect2D sc;
    VkResult r;
    uint32_t idx = 0, t[4];
    double vw, vh, fw, fh, dw, dh, nw, nh;
    float rot[4];

    if (!swapchain_ensure()) { g_n_no_image++; return; }
    if (W.fifo && now_ms() - W.last_ms < 4.0) { g_n_no_image++; return; }
    frame_begin();
    if (!g_cb) return;
    f = &g_frame[g_slot];
    {
        double t0 = now_ms();
        r = vkAcquireNextImageKHR(g_dev, W.sc, 50ull * 1000 * 1000, f->sem_acq, VK_NULL_HANDLE, &idx);
        g_t_acquire += now_ms() - t0;
    }
    if (r == VK_ERROR_SURFACE_LOST_KHR) {
        /* Taken away by Android: surface and swapchain again at a later flip. */
        swapchain_drop(1);
        g_n_no_image++;
        return;
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { W.stale = 1; g_n_no_image++; return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { g_n_no_image++; return; }

    /* The frame keeps its shape, between black bars; the wide scene the
     * widescreen mode draws (squeezed into 4:3) is shown at its own shape. */
    vw = (W.rot & 1) ? W.ext.height : W.ext.width;
    vh = (W.rot & 1) ? W.ext.width : W.ext.height;
    fw = rt->pw; fh = rt->ph;
    if (nv2a_wide_scene()) { double a = (double)nv2a_wide_aspect(); fw = a > 1.0 ? a : 16.0 / 9.0; fh = 1.0; }
    dw = vw; dh = vh;
    if (vw * fh > vh * fw) dw = vh * fw / fh; else dh = vw * fh / fw;
    nw = (W.rot & 1) ? dh : dw;
    nh = (W.rot & 1) ? dw : dh;

    tex_layout(&g_tex[rt->color - 1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(g_cb, W.img[idx], VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    ca.imageView = W.view[idx];
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = (nw >= (double)W.ext.width - 0.5 && nh >= (double)W.ext.height - 0.5)
              ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color.float32[3] = 1.0f;
    ri.renderArea.extent = W.ext; ri.layerCount = 1;
    ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
    p_BeginRendering(g_cb, &ri);
    vp.x = (float)((W.ext.width - nw) / 2.0); vp.y = (float)((W.ext.height - nh) / 2.0);
    vp.width = (float)nw; vp.height = (float)nh; vp.minDepth = 0.0f; vp.maxDepth = 1.0f;
    sc.offset.x = sc.offset.y = 0; sc.extent = W.ext;
    vkCmdSetViewport(g_cb, 0, 1, &vp);
    vkCmdSetScissor(g_cb, 0, 1, &sc);
    t[0] = rt->color; t[1] = t[2] = t[3] = 0;
    if (bind_textures(g_pl_blit, 0, t)) {
        rot[0] = ROT[W.rot][0]; rot[1] = ROT[W.rot][1]; rot[2] = rot[3] = 0.0f;
        vkCmdBindPipeline(g_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, W.blit);
        vkCmdPushConstants(g_cb, g_pl_blit, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof rot, rot);
        vkCmdDraw(g_cb, 3, 1, 0, 0);
    }
    p_EndRendering(g_cb);
    barrier(g_cb, W.img[idx], VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    E.valid = 0;
    g_flip.on = 1; g_flip.index = idx;
    if (!g_n_presented)
        LOG("first frame into the window: %ux%u, picture %.0fx%.0f from a %ux%u frame\n",
            W.ext.width, W.ext.height, dw, dh, rt->pw, rt->ph);
}

/* After the frame's submit: queue the image it drew. */
static void window_present(void)
{
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    VkResult r;
    pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &g_frame[g_slot].sem_done;
    pi.swapchainCount = 1; pi.pSwapchains = &W.sc; pi.pImageIndices = &g_flip.index;
    g_flip.on = 0;
    r = vkQueuePresentKHR(g_queue, &pi);
    W.last_ms = now_ms();
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) g_n_presented++;
    if (r == VK_ERROR_SURFACE_LOST_KHR) swapchain_drop(1);
    else if (r == VK_ERROR_OUT_OF_DATE_KHR) W.stale = 1;
    else if (r == VK_SUBOPTIMAL_KHR) {
        /* The display may have turned: look, and make a swapchain for the
         * new orientation if so. (With the turning left to the compositor,
         * "suboptimal" is every frame, and means nothing.) */
        VkSurfaceCapabilitiesKHR caps;
        static double checked;
        if (W.last_ms - checked > 1000.0) {
            int rot = 0;
            const char *pr = getenv("RECOMP_VK_PREROTATE");
            checked = W.last_ms;
            if (!(pr && pr[0] == '0')
                && vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, W.surf, &caps) == VK_SUCCESS) {
                rot = caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ? 1
                    : caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR ? 2
                    : caps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR ? 3 : 0;
                if (rot != W.rot) W.stale = 1;
            }
        }
    }
}

static void vk_present(uint32_t h, uint32_t pw, uint32_t ph)
{
    (void)pw; (void)ph;
    /* A frame that ends with a clear still waiting: do it, so what is shown
     * (and what the next frame loads) is what the title asked for. */
    flush_pending_clear();
    enc_end();
    /* Most of this frame left out while its pipelines are built: the last
     * whole picture stays up instead (nv2a_jobs.h, RECOMP_ASYNC_HOLD). */
    if (g_async && rt_ok(h))
        h = nvj_hold_pick(&g_hold, h, g_rt[h - 1].pw, g_rt[h - 1].ph,
                          (uint64_t)atomic_load(&g_n_async_skipped), g_n_draw_calls,
                          vk_target_new, vk_target_free, vk_target_copy);
    if (rt_ok(h) && nv_window_sdl && nv_window_sdl()) {
        if (!nv_window_visible || nv_window_visible()) window_draw(&g_rt[h - 1]);
        else g_n_hidden++;
    }
    g_t_arena += g_frame[g_slot].used;
    {
        double t0 = now_ms();
        submit(1, 0);
        g_t_submit += now_ms() - t0;
    }
    g_n_frames++;
    if (g_n_frames % 600 == 0) {
        double now = now_ms();
        char tm[224] = "";
        int tn;
        tn = snprintf(tm, sizeof tm, "; of the draws %.0f change no uniform, %.0f only constants, %.0f only "
                      "vertex-stage ones", (double)g_n_u_same / 600.0, (double)g_n_u_conly / 600.0,
                      (double)g_n_u_vonly / 600.0);
        g_n_u_same = g_n_u_conly = g_n_u_vonly = 0;
        if (g_timing && tn > 0 && tn < (int)sizeof tm)
            snprintf(tm + tn, sizeof tm - (size_t)tn, "; in here %.2f ms vertices, %.2f ms draws",
                     g_t_verts / 600.0, g_t_draw / 600.0);
        LOG("600 frames in %.1f s (%.1f a second): a frame is %.0f draws in %.1f passes and %.1f submits, "
            "%.2f clears inside a pass, %.2f surface copies, %.2f read-backs, %.2f MB of arena; "
            "GPU %.2f ms busy, %.2f ms waited for; %.2f ms acquire, %.2f ms submit+present%s\n",
            (now - g_t_last) / 1000.0, g_t_last > 0.0 ? 600000.0 / (now - g_t_last) : 0.0,
            (double)(g_n_draws - g_t_draws0) / 600.0, (double)(g_n_passes - g_t_passes0) / 600.0,
            (double)(g_n_submits - g_t_sub0) / 600.0, (double)(g_n_rect_clears - g_t_rect0) / 600.0,
            (double)(g_n_snapshots - g_t_snap0) / 600.0, (double)(g_n_readbacks - g_t_rb0) / 600.0,
            (double)g_t_arena / 600.0 / 1048576.0,
            (g_ms_gpu_busy - g_t_busy0) / 600.0, (g_ms_gpu_wait - g_t_wait0) / 600.0,
            g_t_acquire / 600.0, g_t_submit / 600.0, tm);
        g_t_verts = g_t_draw = g_t_submit = g_t_acquire = 0.0;
        g_t_draws0 = g_n_draws; g_t_passes0 = g_n_passes; g_t_arena = 0;
        g_t_rect0 = g_n_rect_clears; g_t_sub0 = g_n_submits; g_t_rb0 = g_n_readbacks;
        g_t_snap0 = g_n_snapshots; g_t_busy0 = g_ms_gpu_busy; g_t_wait0 = g_ms_gpu_wait;
        g_t_last = now;
    }
    /* The pipeline cache, while the game runs: Android ends an app without
     * telling it, so waiting for the report would lose a session's worth.
     * Saved every 60 s instead of 20 s to avoid periodic I/O hitches. */
    if (atomic_exchange(&g_pc_req, 0)) {
        if (g_pc_dirty) pcache_save();
        atomic_fetch_add(&g_pc_done, 1);
    } else if (g_pc_dirty && now_ms() - g_pc_saved_at > 60000.0) pcache_save();
}

/* For the window: the pipeline cache written out at the end of the next
 * frame. nv_vk_cache_save() asks and returns a ticket (0: no device, nothing
 * to wait for); nv_vk_cache_saved(ticket) says whether that save is done.
 * Quitting waits a moment for it, so the pipelines made since the last 60 s
 * save are there next time instead of being built again mid-game. */
unsigned nv_vk_cache_save(void);
unsigned nv_vk_cache_save(void)
{
    unsigned t;
    if (!g_dev || !g_pc_path[0]) return 0;
    t = atomic_load(&g_pc_done) + 1;
    atomic_store(&g_pc_req, 1);
    return t;
}
int nv_vk_cache_saved(unsigned ticket);
int nv_vk_cache_saved(unsigned ticket)
{
    return !ticket || (int)(atomic_load(&g_pc_done) - ticket) >= 0;
}

/* ---- the rest ------------------------------------------------------------------------------------ */

#define GETP(name) \
    do { *(void **)&p_##name = (void *)vkGetDeviceProcAddr(g_dev, "vkCmd" #name); \
         if (!p_##name) { LOG("the driver has no vkCmd" #name "\n"); return 0; } } while (0)

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    uint32_t i;
    for (i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static int device_init(void)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkExtensionProperties *ext;
    const char *iext[16];
    const char *dext[4];
    uint32_t n = 0, ni = 0, nd = 0, i, apiv = VK_API_VERSION_1_0;
    VkPhysicalDevice devs[8];
    VkQueueFamilyProperties qf[16];
    VkPhysicalDeviceFeatures2 have = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan12Features have12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features have13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceFeatures2 want = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan12Features want12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features want13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkFormatProperties fp;
    float prio = 1.0f;
    SDL_Window *win = nv_window_sdl ? (SDL_Window *)nv_window_sdl() : NULL;

    vkEnumerateInstanceVersion(&apiv);
    if (apiv < VK_API_VERSION_1_3) {
        LOG("Vulkan %u.%u here; 1.3 is needed\n", VK_VERSION_MAJOR(apiv), VK_VERSION_MINOR(apiv));
        return 0;
    }
    /* The window's extensions: SDL's list when there is a window already,
     * and in any case the surface extensions this system has, so a window
     * that appears later can still be given a surface. */
    if (win) {
        unsigned int cnt = 8;
        if (SDL_Vulkan_GetInstanceExtensions(win, &cnt, iext)) ni = cnt;
    }
    vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    ext = (VkExtensionProperties *)calloc(n ? n : 1, sizeof *ext);
    if (!ext) return 0;
    vkEnumerateInstanceExtensionProperties(NULL, &n, ext);
    {
        /* SDL's list already names the right one when there is a window;
         * this is for a window that arrives later. */
        static const char *const surf[] = {
            "VK_KHR_surface",
#if defined(__ANDROID__)
            "VK_KHR_android_surface",
#elif defined(_WIN32)
            "VK_KHR_win32_surface",
#else
            "VK_KHR_xcb_surface",
#endif
        };
        uint32_t k, j;
        for (k = 0; k < (uint32_t)(sizeof surf / sizeof surf[0]); k++) {
            for (j = 0; j < ni; j++) if (!strcmp(iext[j], surf[k])) break;
            if (j == ni && has_ext(ext, n, surf[k])) iext[ni++] = surf[k];
        }
    }
    free(ext);
    app.pApplicationName = "nv2a"; app.apiVersion = VK_API_VERSION_1_3;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = ni; ici.ppEnabledExtensionNames = iext;
    if (vkCreateInstance(&ici, NULL, &g_inst) != VK_SUCCESS) { LOG("no instance\n"); return 0; }

    n = 8;
    if (vkEnumeratePhysicalDevices(g_inst, &n, devs) < 0 || !n) { LOG("no device\n"); return 0; }
    /* Prefer discrete GPUs on desktop (e.g. Windows laptops with iGPU + dGPU),
     * falling back to the first Vulkan 1.3 graphics device. */
    for (i = 0; i < n; i++) {
        VkPhysicalDeviceProperties pp;
        uint32_t nq = 16, q;
        int better;
        vkGetPhysicalDeviceProperties(devs[i], &pp);
        if (pp.apiVersion < VK_API_VERSION_1_3) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, qf);
        for (q = 0; q < nq; q++) if (qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
        if (q == nq) continue;
        better = !g_phys
              || (pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                  && g_props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
        if (better) {
            g_phys = devs[i]; g_qfam = q; g_props = pp;
            g_ts_period_ms = qf[q].timestampValidBits ? (double)pp.limits.timestampPeriod / 1e6 : 0.0;
        }
    }
    if (!g_phys) { LOG("no Vulkan 1.3 device\n"); return 0; }
    g_is_mali    = (g_props.vendorID == 0x13B5u);
    g_is_adreno  = (g_props.vendorID == 0x5143u);
    g_is_desktop = (g_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                    || g_props.vendorID == 0x10DEu || g_props.vendorID == 0x1002u
                    || g_props.vendorID == 0x8086u);
    vkGetPhysicalDeviceMemoryProperties(g_phys, &g_memp);

    have.pNext = &have12; have12.pNext = &have13;
    vkGetPhysicalDeviceFeatures2(g_phys, &have);
    if (!have13.dynamicRendering) { LOG("the driver has no dynamic rendering\n"); return 0; }
    g_has_clamp = have.features.depthClamp ? 1 : 0;
    g_has_aniso = have.features.samplerAnisotropy ? 1 : 0;
    g_has_bc    = have.features.textureCompressionBC ? 1 : 0;
    want.features.depthClamp = have.features.depthClamp;
    want.features.samplerAnisotropy = have.features.samplerAnisotropy;
    want.features.textureCompressionBC = have.features.textureCompressionBC;
    want.features.largePoints = have.features.largePoints;
    want12.uniformBufferStandardLayout = have12.uniformBufferStandardLayout;
    want13.dynamicRendering = VK_TRUE;
    want.pNext = &want12; want12.pNext = &want13;
    /* std430 in a uniform block is what gives the uniform structs Metal's
     * layout; a device without it gets them as storage buffers instead. */
    if (!have12.uniformBufferStandardLayout || env_on("RECOMP_VK_SSBO_UNIFORMS")) {
        nv2a_vsh_vk_ssbo_uniforms = 1;
        g_ubo_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    }

    n = 0;
    vkEnumerateDeviceExtensionProperties(g_phys, NULL, &n, NULL);
    ext = (VkExtensionProperties *)calloc(n ? n : 1, sizeof *ext);
    if (!ext) return 0;
    vkEnumerateDeviceExtensionProperties(g_phys, NULL, &n, ext);
    if (has_ext(ext, n, "VK_KHR_swapchain")) dext[nd++] = "VK_KHR_swapchain";
    else LOG("no VK_KHR_swapchain: frames will not reach a window\n");
    {
        /* Push descriptors eliminate per-frame texture descriptor pool churn
         * on Windows desktop GPUs and Qualcomm Adreno; disabled by default on
         * Arm Mali where older drivers emulate them slowly (RECOMP_VK_PUSH_DESC=0/1). */
        const char *pd = getenv("RECOMP_VK_PUSH_DESC");
        int want_pd = pd ? (*pd != '0') : !g_is_mali;
        if (want_pd && has_ext(ext, n, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
            dext[nd++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
            g_has_push_desc = 1;
        }
    }
    free(ext);

    qci.queueFamilyIndex = g_qfam; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    dci.pNext = &want;
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = nd; dci.ppEnabledExtensionNames = dext;
    if (vkCreateDevice(g_phys, &dci, NULL, &g_dev) != VK_SUCCESS) { LOG("no logical device\n"); return 0; }
    vkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);

    GETP(BeginRendering); GETP(EndRendering); GETP(SetCullMode); GETP(SetFrontFace);
    GETP(SetPrimitiveTopology); GETP(SetDepthTestEnable); GETP(SetDepthWriteEnable);
    GETP(SetDepthCompareOp); GETP(SetStencilTestEnable); GETP(SetStencilOp); GETP(SetDepthBiasEnable);
    if (g_has_push_desc) {
        p_CmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(g_dev, "vkCmdPushDescriptorSetKHR");
        if (!p_CmdPushDescriptorSetKHR) g_has_push_desc = 0;
    }
    LOG("profile: %s (vendor 0x%04X, push_desc=%s, submit_every=%u)\n",
        g_is_adreno ? "Android/Adreno" : g_is_mali ? "Android/Mali" : g_is_desktop ? "Desktop" : "Generic",
        g_props.vendorID, g_has_push_desc ? "on" : "off", g_submit_every);

    /* Depth: 32-bit float with stencil, which reversed depth wants; 24-bit
     * with stencil where the device has only that. */
    g_ds_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    vkGetPhysicalDeviceFormatProperties(g_phys, g_ds_fmt, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
        g_ds_fmt = VK_FORMAT_D24_UNORM_S8_UINT;

    g_ualign = 16;
    if (g_props.limits.minUniformBufferOffsetAlignment > g_ualign)
        g_ualign = (uint32_t)g_props.limits.minUniformBufferOffsetAlignment;
    if (g_props.limits.minStorageBufferOffsetAlignment > g_ualign)
        g_ualign = (uint32_t)g_props.limits.minStorageBufferOffsetAlignment;
    return 1;
}

static int objects_init(void)
{
    VkDescriptorSetLayoutBinding b[5], tb[4];
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkPipelineCacheCreateInfo pci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkDescriptorPoolSize dps[3];
    VkDescriptorSetLayout sets[2];
    VkPushConstantRange pcr;
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    uint32_t nsets = NVK_FRAMES * NVK_VSOURCES * NVK_ARENA_CHUNKS;
    int i;

    memset(b, 0, sizeof b);
    for (i = 0; i < 5; i++) { b[i].binding = (uint32_t)i; b[i].descriptorCount = 1;
                              b[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT; }
    b[NV2A_VK_BIND_VERTS].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[NV2A_VK_BIND_CONSTS].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    b[NV2A_VK_BIND_VU].descriptorType     = g_ubo_type;
    b[NV2A_VK_BIND_ATTRS].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    b[NV2A_VK_BIND_FU].descriptorType     = g_ubo_type;
    b[NV2A_VK_BIND_FU].stageFlags         = VK_SHADER_STAGE_FRAGMENT_BIT;
    li.bindingCount = 5; li.pBindings = b;
    if (vkCreateDescriptorSetLayout(g_dev, &li, NULL, &g_dsl_buf) != VK_SUCCESS) return 0;
    memset(tb, 0, sizeof tb);
    for (i = 0; i < 4; i++) { tb[i].binding = (uint32_t)i; tb[i].descriptorCount = 1;
                              tb[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                              tb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; }
    li.flags = g_has_push_desc ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0;
    li.bindingCount = 4; li.pBindings = tb;
    if (vkCreateDescriptorSetLayout(g_dev, &li, NULL, &g_dsl_tex) != VK_SUCCESS) return 0;

    sets[NV2A_VK_SET_BUFFERS] = g_dsl_buf; sets[NV2A_VK_SET_TEXTURES] = g_dsl_tex;
    pli.setLayoutCount = 2; pli.pSetLayouts = sets;
    if (vkCreatePipelineLayout(g_dev, &pli, NULL, &g_pl) != VK_SUCCESS) return 0;
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT; pcr.offset = 0; pcr.size = 16;
    pli.setLayoutCount = 1; pli.pSetLayouts = &g_dsl_tex;
    pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g_dev, &pli, NULL, &g_pl_blit) != VK_SUCCESS) return 0;

    if (vkCreatePipelineCache(g_dev, &pci, NULL, &g_pcache) != VK_SUCCESS) return 0;

    dps[0].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;          dps[0].descriptorCount = nsets;
    dps[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;  dps[1].descriptorCount = nsets * 4;
    dps[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;  dps[2].descriptorCount = nsets * 2;
    dpi.maxSets = nsets; dpi.poolSizeCount = 3; dpi.pPoolSizes = dps;
    if (vkCreateDescriptorPool(g_dev, &dpi, NULL, &g_buf_pool) != VK_SUCCESS) return 0;

    for (i = 0; i < NVK_FRAMES; i++) {
        VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        cpi.queueFamilyIndex = g_qfam;
        if (vkCreateCommandPool(g_dev, &cpi, NULL, &g_frame[i].pool) != VK_SUCCESS
            || vkCreateFence(g_dev, &fi, NULL, &g_frame[i].fence) != VK_SUCCESS
            || vkCreateSemaphore(g_dev, &si, NULL, &g_frame[i].sem_acq) != VK_SUCCESS
            || vkCreateSemaphore(g_dev, &si, NULL, &g_frame[i].sem_done) != VK_SUCCESS)
            return 0;
    }
    if (vkCreateFence(g_dev, &fi, NULL, &g_wait_fence) != VK_SUCCESS) return 0;
    if (g_ts_period_ms > 0.0) {
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = NVK_FRAMES * NVK_TS_PAIRS * 2;
        if (vkCreateQueryPool(g_dev, &qi, NULL, &g_qpool) != VK_SUCCESS) g_qpool = VK_NULL_HANDLE;
    }
    return 1;
}

static int vk_init(void)
{
    static const uint8_t px[4] = { 0, 0, 0, 255 };
    Nv2aSampler s;
    const char *v;
    int i;
    if (!device_init()) return 0;
    if (!glslang_initialize_process()) { LOG("glslang would not start\n"); return 0; }
    if (!objects_init()) { LOG("could not make the device's objects\n"); return 0; }
    g_vu_size = nv2a_uniform_msl_struct_size(0);
    g_fu_size = nv2a_uniform_msl_struct_size(1);
    g_vu = (uint8_t *)calloc(1, g_vu_size); g_vu_sent = (uint8_t *)calloc(1, g_vu_size);
    g_fu = (uint8_t *)calloc(1, g_fu_size); g_fu_sent = (uint8_t *)calloc(1, g_fu_size);
    if (!g_vu || !g_fu || !g_vu_sent || !g_fu_sent) return 0;
    for (i = 0; i < 16; i++) { g_generic[i][0] = g_generic[i][1] = g_generic[i][2] = 0.0f;
                               g_generic[i][3] = 1.0f;
                               memcpy(g_attr.value[i], g_generic[i], 16); }
    g_timing = env_on("RECOMP_VK_TIMING");
    for (i = 0; i < NV2A_U_COUNT; i++)
        g_uok[i] = (uint8_t)nv2a_uniform_msl_offset(i, &g_uoff[i], &g_ustride[i]);
    v = getenv("RECOMP_VK_SUBMIT_DRAWS");
    if (v && *v) g_submit_every = (uint32_t)atoi(v);
    memset(&s, 0, sizeof s);
    g_black = vk_tex_new(1, 1, px, &s);
    if (!g_black) { LOG("could not make a texture\n"); return 0; }
    async_start();
    LOG("%s, Vulkan %u.%u.%u, driver %08X; uniforms %u + %u bytes a draw (%s), constants 3 KB when "
        "they change; %d frames in flight; depth %s\n",
        g_props.deviceName, VK_VERSION_MAJOR(g_props.apiVersion), VK_VERSION_MINOR(g_props.apiVersion),
        VK_VERSION_PATCH(g_props.apiVersion), (unsigned)g_props.driverVersion, g_vu_size, g_fu_size,
        nv2a_vsh_vk_ssbo_uniforms ? "storage buffers" : "uniform buffers", NVK_FRAMES,
        g_ds_fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? "32-bit float" : "24-bit");
    return 1;
}

static void vk_report(void)
{
    uint32_t live_tex = 0, live_rt = 0, live_prog = 0, i;
    if (nv2a_sc_is_open()) {
        int progs = 0, added = 0;
        nv2a_sc_stats(&progs, NULL, &added);
        fprintf(stderr, "  [SHADERS] programs asked for: %u built ahead, %u kept from earlier; pipelines: "
                "%u built ahead, %u kept; background: %d programs, %d pipelines%s; on disk %d programs (%d new); "
                "SPIR-V: %u from disk, %u compiled\n",
                g_warm_hits, g_keep_hits, g_warm_pso_hits, g_keep_pso_hits, atomic_load(&g_warm_built),
                atomic_load(&g_warm_psos), atomic_load(&g_warm_running) ? " (still building)" : "", progs, added,
                atomic_load(&g_spv_hits), atomic_load(&g_spv_made));
    }
    for (i = 0; i < NVK_MAX_TEX; i++)  if (g_tex[i].used)  live_tex++;
    for (i = 0; i < NVK_MAX_RT; i++)   if (g_rt[i].used)   live_rt++;
    for (i = 0; i < NVK_MAX_PROG; i++) if (g_prog[i].used) live_prog++;
    LOG("%llu draws in %llu passes over %llu frames (%llu submits); %u programs, %u pipelines, "
        "%u textures made, %llu texture sets\n",
        (unsigned long long)g_n_draws, (unsigned long long)g_n_passes, (unsigned long long)g_n_frames,
        (unsigned long long)g_n_submits, g_n_progs, g_n_psos, g_n_tex, (unsigned long long)g_n_texsets);
    LOG("alive: %u textures (of them %u render targets), %u programs; %.0f MB of image memory; "
        "kept geometry %.0f MB in %.0f MB of buffers\n",
        live_tex, live_rt, live_prog, (double)g_mem_total / (1024.0 * 1024.0),
        (double)g_kept_used / 1048576.0, (double)g_kept_total / 1048576.0);
    LOG("building: %.0f ms compiling %u programs, %.0f ms making %u pipelines (slowest %.1f ms)\n",
        g_ms_compile, g_n_progs, g_ms_pso, g_n_psos, g_ms_pso_max);
    if (g_async)
        LOG("built off the drawing thread: %u programs (%.0f ms) and %u pipelines (%.0f ms); %llu draws "
            "left out meanwhile, %u waits (%.0f ms); %u jobs done by the builders, %u by a waiting thread; "
            "the last picture held for %llu frames (%llu times)\n",
            g_n_async_progs, g_ms_bg_compile, g_n_async_psos, g_ms_bg_pso,
            (unsigned long long)atomic_load(&g_n_async_skipped), g_n_async_waits,
            (double)atomic_load(&g_us_async_wait) / 1000.0,
            atomic_load(&nvj_ran_there), atomic_load(&nvj_ran_here),
            (unsigned long long)g_hold.held, (unsigned long long)g_hold.events);
    if (g_samples > 1) LOG("anti-aliasing: %d samples a pixel\n", g_samples);
    LOG("clears: %llu as load operations, %llu in a pass; %u surface copies, %u read-backs; "
        "arena peak %.1f MB a frame; %.0f ms waiting for the GPU\n",
        (unsigned long long)g_n_load_clears, (unsigned long long)g_n_rect_clears,
        g_n_snapshots, g_n_readbacks, (double)g_arena_peak / (1024.0 * 1024.0), g_ms_gpu_wait);
    if (g_n_presented || g_n_hidden || g_n_no_image)
        LOG("window: %llu frames shown, %llu while hidden, %llu without an image\n",
            (unsigned long long)g_n_presented, (unsigned long long)g_n_hidden,
            (unsigned long long)g_n_no_image);
    pcache_save();
}

static double vk_pipeline_ms(void) { return g_ms_pso; }
static void vk_draw_hint(int may_skip) { g_may_skip = may_skip; }
static void vk_async_stats(uint64_t *skipped, double *waited)
{
    *skipped = (uint64_t)atomic_load(&g_n_async_skipped);
    *waited = (double)atomic_load(&g_us_async_wait) / 1000.0;
}
static void vk_gpu_ms(double *busy, double *waited)
{
    *busy = g_ms_gpu_busy;
    *waited = g_ms_gpu_wait;
}

/* ---- multisampling ------------------------------------------------------------------------------ */

static int sample_ok(int n)
{
    VkSampleCountFlags c = g_props.limits.framebufferColorSampleCounts
                         & g_props.limits.framebufferDepthSampleCounts
                         & g_props.limits.framebufferStencilSampleCounts;
    return (c & (VkSampleCountFlags)n) != 0;
}

static int vk_samples_max(void)
{
    int n;
    for (n = 8; n > 1; n /= 2) if (sample_ok(n)) return n;
    return 1;
}

/* Every target drawn with n samples a pixel (1: none) -- taken only before
 * the first target is made and the first pipeline built, as on Metal: every
 * pipeline is compiled for one count, those built ahead included. */
static int vk_samples(int n)
{
    int i, p = 1, max = vk_samples_max();
    while (p * 2 <= n && p * 2 <= max) p *= 2;
    while (p > 1 && !sample_ok(p)) p /= 2;
    if (p == g_samples) return p;
    for (i = 0; i < NVK_MAX_RT; i++)
        if (g_rt[i].used && !g_rt[i].flat) return g_samples;
    if (g_n_psos || g_npjobs || atomic_load(&g_warm_running)) return g_samples;
    pthread_mutex_lock(&g_warm_mu);
    i = g_nwpso;
    pthread_mutex_unlock(&g_warm_mu);
    if (i) return g_samples;
    g_samples = p;
    return g_samples;
}

/* Reversed depth: the clip volume already runs z from 0 to w; what it needs
 * is the floating-point depth buffer. Only a new target's depth starts at 0,
 * the far plane, instead of 1. */
static int vk_zrev(int want)
{
    g_zrev = (want && g_ds_fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) ? 1 : 0;
    return g_zrev;
}

static const Nv2aGfx g_vulkan = {
    "vulkan", NV2A_LANG_VK, 0,
    vk_init,
    vk_target_new, vk_target_free, vk_target_bind, vk_target_texture,
    vk_target_snapshot, vk_target_read, vk_target_read_depth,
    vk_tex_new, vk_tex_free, vk_tex_read,
    vk_prog_new, vk_prog_free, vk_prog_uses, vk_prog_use,
    vk_uniform_f, vk_uniform_i,
    vk_texture, vk_state, vk_state_invalidate,
    vk_vertices, vk_draw, vk_clear, vk_present, vk_report,
    vk_vbuf_new, vk_vbuf_free, vk_vbuf_fill, vk_vbuf_bind, vk_draw_indexed,
    vk_uniform_f_part,
    vk_pipeline_ms,
    vk_cache_open, NULL,                /* builds on threads of its own */
    NULL,                               /* SMAA: not yet */
    vk_samples_max, vk_samples,
    vk_zrev,
    vk_gpu_ms,
    vk_tex_new_dxt,                     /* DXT as they are, where the GPU takes BC */
    vk_target_copy,
    vk_draw_hint, vk_async_stats,
};


/* ---- a thread of its own (RECOMP_VK_THREAD) -------------------------------------------
 *
 * The thread that walks the pushbuffer is the one this renderer is short of:
 * at several thousand draws a frame it is busy all of the time, and a fifth
 * of that is in here and in the driver. So the device can be run on a second
 * thread. The walker's calls are written into a ring as records -- what was
 * called, with copies of what it was given -- and that thread carries them
 * out, in order, with the functions above exactly as they are.
 *
 * Calls that give something back (a new texture's handle, pixels read) wait
 * for the ring to drain and for their own answer: they are the rare ones.
 * prog_uses and target_texture only read tables that such calls write, and
 * answer at once. A flip waits while the thread is more than a frame behind,
 * so the picture never trails the title by more than that.
 *
 * RECOMP_VK_THREAD=0: everything on the caller's thread, as before.
 */
enum {
    Q_WRAP = 1, Q_SYNC, Q_TARGET_FREE, Q_TARGET_BIND, Q_TEX_FREE, Q_PROG_FREE, Q_PROG_USE,
    Q_UNIFORM_F, Q_UNIFORM_I, Q_TEXTURE, Q_STATE, Q_STATE_INV, Q_VERTICES, Q_DRAW, Q_CLEAR,
    Q_PRESENT, Q_VBUF_FREE, Q_VBUF_FILL, Q_VBUF_BIND, Q_DRAW_INDEXED, Q_UNIFORM_PART,
    Q_DRAW_HINT, Q_PROG_NEW, Q_TEX_NEW
};
enum {
    S_TARGET_NEW = 1, S_SNAPSHOT, S_TARGET_READ, S_TEX_NEW, S_TEX_READ, S_PROG_NEW, S_REPORT,
    S_VBUF_NEW, S_CACHE_OPEN, S_SAMPLES, S_ZREV, S_TEX_NEW_DXT, S_VERTICES, S_VBUF_FILL,
    S_TARGET_COPY
};
typedef struct {
    int         what;
    uint32_t    a, b, c, d;
    int         i, j;
    const void *p, *q, *r;
    void       *out;
    uint32_t    ret;
    atomic_int  done;
} QSync;

#define Q_RING   (4u << 20)                  /* a power of two; small, to stay in the cache */
#define Q_BIG    (Q_RING / 4)                /* more than this in one record: handed over in place */
static uint8_t        *g_q;
/* Each side's words on a cache line of their own: one shared line, written by
 * both for every record, cost more than the calls the thread took over. For
 * the same reason records are handed over a few kilobytes at a time (Q_BATCH)
 * and the thread reports how far it is once a batch, not once a record. */
#define Q_BATCH  4096u
static _Alignas(64) uint64_t      g_q_wp;    /* the walker's: where the next record goes */
static uint64_t                   g_q_sent;  /* the walker's: what it has handed over */
static uint64_t                   g_q_rp_seen; /* the walker's: g_q_rp as last read */
static uint32_t                   g_q_presents;
static _Alignas(64) atomic_ullong g_q_pub;   /* written up to */
static _Alignas(64) atomic_ullong g_q_rp;    /* carried out up to */
static _Alignas(64) atomic_int    g_q_asleep;
static atomic_uint                g_q_presented;
static _Alignas(64) int           g_q_pad_ __attribute__((unused));
static void q_flush(void);
static pthread_mutex_t g_q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_q_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_q_done_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_q_done_cv = PTHREAD_COND_INITIALIZER;
static atomic_int      g_q_waiting;
static uint64_t        g_q_syncs, g_q_stalls;

static void q_signal_done(void)
{
    if (atomic_load_explicit(&g_q_waiting, memory_order_seq_cst)) {
        pthread_mutex_lock(&g_q_done_mu);
        pthread_cond_broadcast(&g_q_done_cv);
        pthread_mutex_unlock(&g_q_done_mu);
    }
}

static void q_pause(int n)
{
    if (n < 200) {
#if defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    } else {
        struct timespec ts = { 0, 50 * 1000 };
        nanosleep(&ts, NULL);
    }
}

/* Everything written so far, handed to the thread now. */
static void q_flush(void)
{
    if (g_q_sent == g_q_wp) return;
    g_q_sent = g_q_wp;
    atomic_store_explicit(&g_q_pub, g_q_wp, memory_order_seq_cst);
    if (atomic_load_explicit(&g_q_asleep, memory_order_seq_cst)) {
        pthread_mutex_lock(&g_q_mu);
        pthread_cond_signal(&g_q_cv);
        pthread_mutex_unlock(&g_q_mu);
    }
}

/* Room for a record of `n` bytes of payload: its payload's address. The
 * record is not seen by the thread until it is handed over: by q_send() once
 * a batch has gathered, by q_flush() at once. */
static void *q_put(uint32_t op, uint32_t n)
{
    uint32_t size = (8u + n + 7u) & ~7u, pos = (uint32_t)(g_q_wp & (Q_RING - 1));
    uint32_t *h;
    int spins = 0;
    if (pos + size > Q_RING) {
        /* Not across the end: a record that says "from the start again". */
        uint32_t left = Q_RING - pos;
        if (g_q_wp + left - g_q_rp_seen > Q_RING) {
            q_flush();
            while (g_q_wp + left - (g_q_rp_seen = atomic_load_explicit(&g_q_rp, memory_order_acquire)) > Q_RING)
                q_pause(spins++);
        }
        h = (uint32_t *)(g_q + pos);
        h[0] = Q_WRAP; h[1] = left;
        g_q_wp += left;
        pos = 0;
    }
    if (g_q_wp + size - g_q_rp_seen > Q_RING) {
        g_q_rp_seen = atomic_load_explicit(&g_q_rp, memory_order_acquire);
        if (g_q_wp + size - g_q_rp_seen > Q_RING) {
            q_flush();
            g_q_stalls++;
            while (g_q_wp + size - (g_q_rp_seen = atomic_load_explicit(&g_q_rp, memory_order_acquire)) > Q_RING)
                q_pause(spins++);
        }
    }
    h = (uint32_t *)(g_q + pos);
    h[0] = op; h[1] = size;
    g_q_wp += size;
    return h + 2;
}

/* While the thread sleeps (it has caught up), waking it is a futex call on
 * the walker, the busier of the two: the tablet's cutscene profile had 6% of
 * the walker there, a wake each 4 KB. So a sleeping thread is handed eight
 * batches at once; an awake one still gets each batch as it fills, and
 * q_flush (a flip, a synchronous call) still hands over everything at once. */
#define Q_BATCH_ASLEEP (8u * Q_BATCH)
static void q_send(void)
{
    uint64_t n = g_q_wp - g_q_sent;
    if (n >= Q_BATCH
        && (n >= Q_BATCH_ASLEEP || !atomic_load_explicit(&g_q_asleep, memory_order_relaxed)))
        q_flush();
}

static uint32_t q_sync(QSync *sy)
{
    QSync **slot = (QSync **)q_put(Q_SYNC, sizeof sy);
    int spins;
    atomic_store(&sy->done, 0);
    *slot = sy;
    q_flush();
    g_q_syncs++;
    for (spins = 0; spins < 64 && !atomic_load_explicit(&sy->done, memory_order_acquire); spins++) {
#if defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    }
    if (!atomic_load_explicit(&sy->done, memory_order_acquire)) {
        pthread_mutex_lock(&g_q_done_mu);
        atomic_fetch_add_explicit(&g_q_waiting, 1, memory_order_seq_cst);
        while (!atomic_load_explicit(&sy->done, memory_order_seq_cst))
            pthread_cond_wait(&g_q_done_cv, &g_q_done_mu);
        atomic_fetch_sub_explicit(&g_q_waiting, 1, memory_order_seq_cst);
        pthread_mutex_unlock(&g_q_done_mu);
    }
    return sy->ret;
}

static void q_do_sync(QSync *y)
{
    switch (y->what) {
    case S_TARGET_NEW:  y->ret = vk_target_new(y->a, y->b); break;
    case S_SNAPSHOT:    y->ret = vk_target_snapshot(y->a); break;
    case S_TARGET_COPY: vk_target_copy(y->a, y->c & 0xFFFFu, y->c >> 16, y->b,
                                       y->d & 0xFFFFu, y->d >> 16,
                                       (uint32_t)y->i, (uint32_t)y->j); break;
    case S_TARGET_READ: y->ret = (uint32_t)vk_target_read(y->a, y->b, y->c, y->d, (uint32_t)y->i, y->j, y->out); break;
    case S_TEX_NEW:     y->ret = vk_tex_new(y->a, y->b, y->p, (const Nv2aSampler *)y->q); break;
    case S_TEX_NEW_DXT: y->ret = vk_tex_new_dxt(y->a, y->b, y->i, y->p, (const Nv2aSampler *)y->q); break;
    case S_TEX_READ:    y->ret = (uint32_t)vk_tex_read(y->a, y->b, y->c, y->out); break;
    case S_PROG_NEW:    y->ret = vk_prog_new((const char *)y->p, (const char *)y->q, (const char *)y->r); break;
    case S_REPORT:      vk_report(); break;
    case S_VBUF_NEW:    y->ret = vk_vbuf_new(y->i); break;
    case S_CACHE_OPEN:  vk_cache_open((const char *)y->p, (const char *)y->q); break;
    case S_SAMPLES:     y->ret = (uint32_t)vk_samples(y->i); break;
    case S_ZREV:        y->ret = (uint32_t)vk_zrev(y->i); break;
    case S_VERTICES:    vk_vertices((const float *)y->p, y->a, y->b, (const int *)y->q, y->c,
                                    (const float (*)[4])y->r); break;
    case S_VBUF_FILL:   vk_vbuf_fill(y->a, (const float *)y->p, y->b, y->q, y->c); break;
    default: break;
    }
    atomic_store_explicit(&y->done, 1, memory_order_seq_cst);
    q_signal_done();
}

typedef struct { uint32_t nverts, stride, const_mask; int attr_at[16]; float const_attr[16][4]; } QVerts;
typedef struct { uint32_t vb, stride, const_mask; int attr_at[16]; float const_attr[16][4]; } QBind;
typedef struct { unsigned mask; float rgba[4]; float depth; uint32_t stencil; int has_rect; uint32_t rect[4]; } QClear;
/* prog_new and tex_new in order with the draws, not waited for: the walker
 * gives out the handle itself and hands over copies of the sources or the
 * texels, which this thread frees. */
typedef struct { uint32_t h, sid; uint64_t uses; char *v, *f; const char *what; } QProg;
typedef struct { uint32_t h, w, ht; int dxt; Nv2aSampler s; void *data; } QTex;

static void *q_main(void *arg)
{
    uint64_t rp = 0;
    (void)arg;
    for (;;) {
        uint64_t pub = atomic_load_explicit(&g_q_pub, memory_order_acquire);
        if (rp == pub) {
            int spins;
            /* Nothing to do. Yield briefly to catch an imminent batch without
             * syscall overhead, then sleep on the condvar (woken immediately
             * by q_flush) so the CPU can downclock and stay cool on mobile. */
            for (spins = 0; spins < 64 && rp == pub; spins++) {
#if defined(__aarch64__)
                __asm__ __volatile__("yield");
#endif
                pub = atomic_load_explicit(&g_q_pub, memory_order_acquire);
            }
            if (rp == pub) {
                struct timespec ts;
                pthread_mutex_lock(&g_q_mu);
                atomic_store_explicit(&g_q_asleep, 1, memory_order_seq_cst);
                if (atomic_load_explicit(&g_q_pub, memory_order_seq_cst) == rp) {
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 5 * 1000 * 1000;
                    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                    pthread_cond_timedwait(&g_q_cv, &g_q_mu, &ts);
                }
                atomic_store_explicit(&g_q_asleep, 0, memory_order_seq_cst);
                pthread_mutex_unlock(&g_q_mu);
                continue;
            }
        }
        while (rp != pub) {
            const uint32_t *h = (const uint32_t *)(g_q + (uint32_t)(rp & (Q_RING - 1)));
            const uint32_t *a = h + 2;
            switch (h[0]) {
            case Q_WRAP: break;
            case Q_SYNC: { QSync *y; memcpy(&y, a, sizeof y); q_do_sync(y); break; }
            case Q_TARGET_FREE: vk_target_free(a[0]); break;
            case Q_TARGET_BIND: vk_target_bind(a[0]); break;
            case Q_TEX_FREE:    vk_tex_free(a[0]); break;
            case Q_PROG_FREE:   vk_prog_free(a[0]); break;
            case Q_PROG_USE:    vk_prog_use(a[0]); break;
            case Q_UNIFORM_F:   vk_uniform_f((int)a[0], (const float *)(a + 2), (int)a[1]); break;
            case Q_UNIFORM_I:   vk_uniform_i((int)a[0], (int)a[1]); break;
            case Q_UNIFORM_PART: (void)vk_uniform_f_part(NV2A_U_C, (int)a[0], (const float *)(a + 2), (int)a[1]); break;
            case Q_TEXTURE:     vk_texture((int)a[0], a[1]); break;
            case Q_STATE:       vk_state((const Nv2aRenderState *)a); break;
            case Q_STATE_INV:   vk_state_invalidate(); break;
            case Q_VERTICES: {
                const QVerts *v = (const QVerts *)a;
                vk_vertices((const float *)(v + 1), v->nverts, v->stride, v->attr_at, v->const_mask,
                            v->const_attr);
                break;
            }
            case Q_DRAW:        vk_draw((int)a[0], a[1]); break;
            case Q_CLEAR: {
                const QClear *c = (const QClear *)a;
                vk_clear(c->mask, c->rgba, c->depth, c->stencil, c->has_rect ? c->rect : NULL);
                break;
            }
            case Q_PRESENT:
                vk_present(a[0], a[1], a[2]);
                atomic_fetch_add_explicit(&g_q_presented, 1, memory_order_seq_cst);
                q_signal_done();
                break;
            case Q_VBUF_FREE:   vk_vbuf_free(a[0]); break;
            case Q_VBUF_FILL:
                /* vb, vbytes, ibytes, then the vertices (padded to 8) and the indices */
                vk_vbuf_fill(a[0], a[1] ? (const float *)(a + 4) : NULL, a[1],
                             a[2] ? (const uint8_t *)(a + 4) + ((a[1] + 7u) & ~7u) : NULL, a[2]);
                break;
            case Q_VBUF_BIND: {
                const QBind *b = (const QBind *)a;
                vk_vbuf_bind(b->vb, b->stride, b->attr_at, b->const_mask, b->const_attr);
                break;
            }
            case Q_DRAW_INDEXED: vk_draw_indexed((int)a[0], a[1], (int)a[2]); break;
            case Q_DRAW_HINT:   vk_draw_hint((int)a[0]); break;
            case Q_PROG_NEW: {
                QProg y;
                memcpy(&y, a, sizeof y);
                (void)prog_make(y.h - 1, y.v, y.f, 1, y.what, y.sid, y.uses);
                break;
            }
            case Q_TEX_NEW: {
                QTex y;
                memcpy(&y, a, sizeof y);
                if (y.dxt) (void)tex_make_dxt(y.h, y.w, y.ht, y.dxt, y.data, &y.s);
                else       (void)tex_make(y.h, y.w, y.ht, y.data, &y.s);
                free(y.data);
                break;
            }
            default: break;
            }
            rp += h[1];
            /* Synchronous calls and flips are waited for: they see it at once. */
            if (h[0] == Q_SYNC || h[0] == Q_PRESENT || rp == pub)
                atomic_store_explicit(&g_q_rp, rp, memory_order_release);
        }
    }
    return NULL;
}

static void q1(uint32_t op, uint32_t x) { uint32_t *a = (uint32_t *)q_put(op, 4); a[0] = x; q_send(); }
static void q2(uint32_t op, uint32_t x, uint32_t y)
{ uint32_t *a = (uint32_t *)q_put(op, 8); a[0] = x; a[1] = y; q_send(); }

static uint32_t g_mt_tex[4];
static int      g_mt_tex_set[4];
static uint32_t g_mt_prog;
static Nv2aRenderState g_mt_rs;
static int      g_mt_rs_set;
static float    g_mt_c[NV2A_VSH_NUM_CONSTS][4];
static uint8_t  g_mt_c_set[NV2A_VSH_NUM_CONSTS];

static uint32_t mt_target_new(uint32_t pw, uint32_t ph)
{ QSync y; memset(&y, 0, sizeof y); y.what = S_TARGET_NEW; y.a = pw; y.b = ph; return q_sync(&y); }
static void mt_target_free(uint32_t h) { memset(g_mt_tex_set, 0, sizeof g_mt_tex_set); q1(Q_TARGET_FREE, h); }
static void mt_target_bind(uint32_t h) { q1(Q_TARGET_BIND, h); q_flush(); }
static uint32_t mt_target_snapshot(uint32_t h)
{ QSync y; memset(&y, 0, sizeof y); y.what = S_SNAPSHOT; y.a = h; return q_sync(&y); }
/* In order with the draws either side of it, and waited for like a snapshot:
 * once a frame at most, in the titles that do it. Positions fit 16 bits (a
 * target is 4096 x the scale at most, and the scale stops at 8). */
static void mt_target_copy(uint32_t sh, uint32_t sx, uint32_t sy, uint32_t dh, uint32_t dx, uint32_t dy,
                           uint32_t w, uint32_t h)
{
    QSync y; memset(&y, 0, sizeof y);
    y.what = S_TARGET_COPY; y.a = sh; y.b = dh; y.c = sx | (sy << 16); y.d = dx | (dy << 16);
    y.i = (int)w; y.j = (int)h;
    memset(g_mt_tex_set, 0, sizeof g_mt_tex_set);
    q_sync(&y);
}
static int mt_target_read(uint32_t h, uint32_t x, uint32_t yy, uint32_t w, uint32_t ht, int bgra, void *out)
{
    QSync y; memset(&y, 0, sizeof y);
    y.what = S_TARGET_READ; y.a = h; y.b = x; y.c = yy; y.d = w; y.i = (int)ht; y.j = bgra; y.out = out;
    return (int)q_sync(&y);
}
/*
 * New textures without waiting (RECOMP_VK_ASYNC_TEX=0: waited for, as before).
 *
 * A new texture was a synchronous call: the walker waited for this thread to
 * carry out everything queued before it -- every draw recorded so far, and
 * any program or pipeline being made for them -- then for the texture. A
 * scene's first frame makes a hundred or more (165 in one frame in a
 * player's log, 61 ms "in textures"), each one such a wait. Now the walker
 * gives out the handle (from above NVK_TEX_SPLIT; this thread's own come
 * from below it), copies the texels, and goes on; the texture is made in
 * order with the draws, before the first one that samples it.
 */
static uint8_t  g_mt_tex_used[NVK_MAX_TEX];
static uint32_t g_mt_tex_hint;
static uint32_t mt_tex_slot(void)
{
    uint32_t i, n = NVK_MAX_TEX - NVK_TEX_SPLIT;
    for (i = 0; i < n; i++) {
        uint32_t k = NVK_TEX_SPLIT + (g_mt_tex_hint + i) % n;
        if (!g_mt_tex_used[k]) { g_mt_tex_used[k] = 1; g_mt_tex_hint = k - NVK_TEX_SPLIT + 1; return k + 1; }
    }
    return 0;
}

static uint32_t mt_tex_queue(uint32_t w, uint32_t h, int dxt, const void *src, uint32_t bytes,
                             const Nv2aSampler *s)
{
    uint32_t hnd = mt_tex_slot();
    void *copy = NULL;
    QTex *q;
    if (!hnd) return 0;
    if (src && bytes) {
        copy = malloc(bytes);
        if (!copy) { g_mt_tex_used[hnd - 1] = 0; return 0; }
        memcpy(copy, src, bytes);
    }
    q = (QTex *)q_put(Q_TEX_NEW, (uint32_t)sizeof *q);
    q->h = hnd; q->w = w; q->ht = h; q->dxt = dxt; q->s = *s; q->data = copy;
    q_send();
    return hnd;
}

static uint32_t mt_tex_new(uint32_t w, uint32_t h, const void *rgba, const Nv2aSampler *s)
{
    uint32_t given = 0, l, wl = w, hl = h, bytes = 0;
    if (!g_tex_split) {
        QSync y; memset(&y, 0, sizeof y); y.what = S_TEX_NEW; y.a = w; y.b = h; y.p = rgba; y.q = s;
        return q_sync(&y);
    }
    if (!w || !h || !s) return 0;
    (void)tex_levels(w, h, rgba, s, &given);
    for (l = 0; l < given; l++) {
        bytes += wl * hl * 4u;
        wl = wl > 1 ? wl / 2 : 1; hl = hl > 1 ? hl / 2 : 1;
    }
    return mt_tex_queue(w, h, 0, rgba, bytes, s);
}
static uint32_t mt_tex_new_dxt(uint32_t w, uint32_t h, int dxt, const void *blocks, const Nv2aSampler *s)
{
    uint32_t bytes = 0;
    if (!g_tex_split) {
        QSync y; memset(&y, 0, sizeof y);
        y.what = S_TEX_NEW_DXT; y.a = w; y.b = h; y.i = dxt; y.p = blocks; y.q = s;
        return q_sync(&y);
    }
    /* The same test this thread would make, so that a texture the device
     * would refuse is still decoded by the front half instead. */
    if (!s || !dxt_takes(w, h, dxt, blocks, s, &bytes)) return 0;
    return mt_tex_queue(w, h, dxt, blocks, bytes, s);
}

static void mt_tex_free(uint32_t h)
{
    int u;
    for (u = 0; u < 4; u++) if (g_mt_tex[u] == h) g_mt_tex_set[u] = 0;
    if (g_tex_split && h > NVK_TEX_SPLIT && h <= NVK_MAX_TEX) g_mt_tex_used[h - 1] = 0;
    q1(Q_TEX_FREE, h);
}
static int mt_tex_read(uint32_t h, uint32_t w, uint32_t ht, void *bgra)
{
    QSync y; memset(&y, 0, sizeof y);
    y.what = S_TEX_READ; y.a = h; y.b = w; y.c = ht; y.out = bgra;
    return (int)q_sync(&y);
}
/* With the builders (g_async) the walker gives out program handles too, and
 * answers prog_uses from its own table: the program is made, in order with
 * the draws, by this thread and its builders. */
static uint8_t  g_mt_prog_used[NVK_MAX_PROG];
static uint64_t g_mt_uses[NVK_MAX_PROG];
static uint32_t g_mt_prog_hint;
static uint32_t mt_prog_new(const char *v, const char *f, const char *what)
{
    extern uint32_t nv2a_seed_building_id(void);
    uint32_t i, k = NVK_MAX_PROG;
    QProg *q;
    char *vc, *fc;
    if (!g_async) {
        QSync y; memset(&y, 0, sizeof y); y.what = S_PROG_NEW; y.p = v; y.q = f; y.r = what;
        return q_sync(&y);
    }
    if (!v || !f) return 0;
    for (i = 0; i < NVK_MAX_PROG; i++) {
        uint32_t c = (g_mt_prog_hint + i) % NVK_MAX_PROG;
        if (!g_mt_prog_used[c]) { k = c; break; }
    }
    if (k == NVK_MAX_PROG) { LOG("out of program slots\n"); return 0; }
    vc = strdup(v); fc = strdup(f);
    if (!vc || !fc) { free(vc); free(fc); return 0; }
    g_mt_prog_used[k] = 1;
    g_mt_prog_hint = k + 1;
    g_mt_uses[k] = uniforms_used(v, f);
    q = (QProg *)q_put(Q_PROG_NEW, (uint32_t)sizeof *q);
    q->h = k + 1;
    /* the state it was translated from: the front half's, now */
    q->sid = nv2a_seed_building_id();
    q->uses = g_mt_uses[k];
    q->v = vc; q->f = fc; q->what = what;
    q_send();
    return k + 1;
}
static int mt_prog_uses(uint32_t h, int id)
{
    if (!g_async) return vk_prog_uses(h, id);
    if (!h || h > NVK_MAX_PROG || !g_mt_prog_used[h - 1] || id < 0 || id >= NV2A_U_COUNT) return 0;
    return (int)((g_mt_uses[h - 1] >> id) & 1);
}
static void mt_prog_free(uint32_t h)
{
    if (g_mt_prog == h) g_mt_prog = 0;
    if (g_async && h && h <= NVK_MAX_PROG) g_mt_prog_used[h - 1] = 0;
    q1(Q_PROG_FREE, h);
}
static void mt_draw_hint(int may_skip) { q1(Q_DRAW_HINT, (uint32_t)may_skip); }
static void mt_prog_use(uint32_t h)
{
    if (h == g_mt_prog) return;
    g_mt_prog = h;
    q1(Q_PROG_USE, h);
}
static void mt_uniform_f(int id, const float *v, int n)
{
    const Nv2aUniformDesc *d;
    uint32_t per, *a;
    if (id < 0 || id >= NV2A_U_COUNT || !v || n <= 0) return;
    d = &nv2a_uniform_desc[id];
    if (n > d->count) n = d->count;
    per = d->type == NV2A_UT_FLOAT ? 4u : d->type == NV2A_UT_VEC2 ? 8u : d->type == NV2A_UT_VEC3 ? 12u : 16u;
    if (id == NV2A_U_C) {
        int i, same = 1;
        for (i = 0; i < n; i++) {
            if (!g_mt_c_set[i] || memcmp(g_mt_c[i], v + i * 4, 16) != 0) { same = 0; break; }
        }
        if (same) return;
        memcpy(g_mt_c, v, 16 * (size_t)n);
        memset(g_mt_c_set, 1, (size_t)n);
    } else {
        /* The front half sends a program's uniforms again whenever the
         * program changes, as OpenGL needs; here there is one set for all of
         * them, so what was sent last time need not cross to the thread. */
        static float *last[NV2A_U_COUNT];
        static int    last_n[NV2A_U_COUNT];
        if (!last[id]) last[id] = (float *)calloc((size_t)d->count, 16);
        if (last[id]) {
            if (last_n[id] >= n && memcmp(last[id], v, per * (size_t)n) == 0) return;
            memcpy(last[id], v, per * (size_t)n);
            if (last_n[id] < n) last_n[id] = n;
        }
    }
    a = (uint32_t *)q_put(Q_UNIFORM_F, 8 + per * (uint32_t)n);
    a[0] = (uint32_t)id; a[1] = (uint32_t)n;
    memcpy(a + 2, v, per * (size_t)n);
    q_send();
}
static int mt_uniform_f_part(int id, int first, const float *v, int n)
{
    uint32_t *a;
    int i, same = 1;
    if (id != NV2A_U_C || !v || first < 0 || n <= 0) return 0;
    if (first >= NV2A_VSH_NUM_CONSTS) return 1;
    if (first + n > NV2A_VSH_NUM_CONSTS) n = NV2A_VSH_NUM_CONSTS - first;
    for (i = 0; i < n; i++) {
        if (!g_mt_c_set[first + i] || memcmp(g_mt_c[first + i], v + i * 4, 16) != 0) {
            same = 0;
            break;
        }
    }
    if (same) return 1;
    memcpy(g_mt_c[first], v, 16 * (size_t)n);
    memset(g_mt_c_set + first, 1, (size_t)n);
    a = (uint32_t *)q_put(Q_UNIFORM_PART, 8 + 16u * (uint32_t)n);
    a[0] = (uint32_t)first; a[1] = (uint32_t)n;
    memcpy(a + 2, v, 16 * (size_t)n);
    q_send();
    return 1;
}
static void mt_uniform_i(int id, int v)
{
    static int last[NV2A_U_COUNT], sent[NV2A_U_COUNT];
    if (id >= 0 && id < NV2A_U_COUNT) {
        if (sent[id] && last[id] == v) return;
        sent[id] = 1; last[id] = v;
    }
    q2(Q_UNIFORM_I, (uint32_t)id, (uint32_t)v);
}
static void mt_texture(int unit, uint32_t tex)
{
    if (unit >= 0 && unit < 4) {
        if (g_mt_tex_set[unit] && g_mt_tex[unit] == tex) return;
        g_mt_tex_set[unit] = 1; g_mt_tex[unit] = tex;
    }
    q2(Q_TEXTURE, (uint32_t)unit, tex);
}
static void mt_state(const Nv2aRenderState *rs)
{
    if (g_mt_rs_set && memcmp(&g_mt_rs, rs, sizeof g_mt_rs) == 0) return;
    g_mt_rs = *rs; g_mt_rs_set = 1;
    memcpy(q_put(Q_STATE, sizeof *rs), rs, sizeof *rs); q_send();
}
static void mt_state_invalidate(void)
{
    g_mt_rs_set = 0;
    (void)q_put(Q_STATE_INV, 0); q_send();
}
static void mt_vertices(const float *v, uint32_t nverts, uint32_t stride_floats, const int attr_at[16],
                        uint32_t const_mask, const float const_attr[16][4])
{
    uint32_t bytes = nverts * stride_floats * 4u;
    QVerts *q;
    if (bytes > Q_BIG) {
        QSync y; memset(&y, 0, sizeof y);
        y.what = S_VERTICES; y.p = v; y.a = nverts; y.b = stride_floats; y.q = attr_at; y.c = const_mask;
        y.r = const_attr;
        q_sync(&y);
        return;
    }
    q = (QVerts *)q_put(Q_VERTICES, (uint32_t)sizeof *q + bytes);
    q->nverts = nverts; q->stride = stride_floats; q->const_mask = const_mask;
    memcpy(q->attr_at, attr_at, sizeof q->attr_at);
    if (const_mask) memcpy(q->const_attr, const_attr, sizeof q->const_attr);
    if (bytes) memcpy(q + 1, v, bytes);
    q_send();
}
static void mt_draw(int prim, uint32_t count) { q2(Q_DRAW, (uint32_t)prim, count); }
static void mt_clear(unsigned mask, const float rgba[4], float depth, uint32_t stencil, const uint32_t rect[4])
{
    QClear *c = (QClear *)q_put(Q_CLEAR, sizeof *c);
    c->mask = mask; memcpy(c->rgba, rgba, sizeof c->rgba); c->depth = depth; c->stencil = stencil;
    c->has_rect = rect != NULL;
    if (rect) memcpy(c->rect, rect, sizeof c->rect);
    q_send();
}
static void mt_present(uint32_t h, uint32_t pw, uint32_t ph)
{
    uint32_t *a = (uint32_t *)q_put(Q_PRESENT, 12);
    int spins;
    a[0] = h; a[1] = pw; a[2] = ph;
    q_flush();
    g_q_presents++;
    /* Not more than a frame ahead of what has been drawn. */
    for (spins = 0; spins < 64
         && g_q_presents - atomic_load_explicit(&g_q_presented, memory_order_acquire) > 1; spins++) {
#if defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    }
    if (g_q_presents - atomic_load_explicit(&g_q_presented, memory_order_acquire) > 1) {
        pthread_mutex_lock(&g_q_done_mu);
        atomic_fetch_add_explicit(&g_q_waiting, 1, memory_order_seq_cst);
        while (g_q_presents - atomic_load_explicit(&g_q_presented, memory_order_seq_cst) > 1)
            pthread_cond_wait(&g_q_done_cv, &g_q_done_mu);
        atomic_fetch_sub_explicit(&g_q_waiting, 1, memory_order_seq_cst);
        pthread_mutex_unlock(&g_q_done_mu);
    }
}
static void mt_report(void) { QSync y; memset(&y, 0, sizeof y); y.what = S_REPORT; q_sync(&y); }
static uint32_t mt_vbuf_new(int stream)
{ QSync y; memset(&y, 0, sizeof y); y.what = S_VBUF_NEW; y.i = stream; return q_sync(&y); }
static void mt_vbuf_free(uint32_t h) { q1(Q_VBUF_FREE, h); }
static void mt_vbuf_fill(uint32_t h, const float *v, uint32_t vbytes, const void *idx, uint32_t ibytes)
{
    uint32_t vb = v ? vbytes : 0, ib = idx ? ibytes : 0, vpad = (vb + 7u) & ~7u, *a;
    if (vpad + ib > Q_BIG) {
        QSync y; memset(&y, 0, sizeof y);
        y.what = S_VBUF_FILL; y.a = h; y.p = v; y.b = vbytes; y.q = idx; y.c = ibytes;
        q_sync(&y);
        return;
    }
    a = (uint32_t *)q_put(Q_VBUF_FILL, 16 + vpad + ib);
    a[0] = h; a[1] = vb; a[2] = ib; a[3] = 0;
    if (vb) memcpy(a + 4, v, vb);
    if (ib) memcpy((uint8_t *)(a + 4) + vpad, idx, ib);
    q_send();
}
static void mt_vbuf_bind(uint32_t h, uint32_t stride_floats, const int attr_at[16], uint32_t const_mask,
                         const float const_attr[16][4])
{
    uint32_t sz = const_mask ? (uint32_t)sizeof(QBind) : (uint32_t)offsetof(QBind, const_attr);
    QBind *b = (QBind *)q_put(Q_VBUF_BIND, sz);
    b->vb = h; b->stride = stride_floats; b->const_mask = const_mask;
    memcpy(b->attr_at, attr_at, sizeof b->attr_at);
    if (const_mask) memcpy(b->const_attr, const_attr, sizeof b->const_attr);
    q_send();
}
static void mt_draw_indexed(int prim, uint32_t count, int idx32)
{
    uint32_t *a = (uint32_t *)q_put(Q_DRAW_INDEXED, 12);
    a[0] = (uint32_t)prim; a[1] = count; a[2] = (uint32_t)idx32;
    q_send();
}
static void mt_cache_open(const char *dir, const char *tag)
{ QSync y; memset(&y, 0, sizeof y); y.what = S_CACHE_OPEN; y.p = dir; y.q = tag; q_sync(&y); }
static int mt_samples(int n) { QSync y; memset(&y, 0, sizeof y); y.what = S_SAMPLES; y.i = n; return (int)q_sync(&y); }
static int mt_zrev(int want) { QSync y; memset(&y, 0, sizeof y); y.what = S_ZREV; y.i = want; return (int)q_sync(&y); }

/* The device up on the caller's thread, then the thread that takes over. */
static int mt_init(void)
{
    pthread_t t;
    pthread_attr_t a;
    if (!vk_init()) return 0;
    g_q = (uint8_t *)malloc(Q_RING);
    if (!g_q) return 0;
    /* Textures made in order with the draws (mt_tex_new): set before the
     * thread starts, and never changed. */
    { const char *v = getenv("RECOMP_VK_ASYNC_TEX");
      g_tex_split = !(v && v[0] == '0'); }
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 8u << 20);         /* glslang, at a program's first use */
    if (pthread_create(&t, &a, q_main, NULL) != 0) { pthread_attr_destroy(&a); return 0; }
    pthread_attr_destroy(&a);
#if defined(__ANDROID__) || defined(__linux__)
    pthread_setname_np(t, "nv2a-vulkan");
#endif
    LOG("drawing on a thread of its own (RECOMP_VK_THREAD=0: on the caller's)\n");
    return 1;
}

static const Nv2aGfx g_vulkan_mt = {
    "vulkan", NV2A_LANG_VK, 0,
    mt_init,
    mt_target_new, mt_target_free, mt_target_bind, vk_target_texture,
    mt_target_snapshot, mt_target_read, vk_target_read_depth,
    mt_tex_new, mt_tex_free, mt_tex_read,
    mt_prog_new, mt_prog_free, mt_prog_uses, mt_prog_use,
    mt_uniform_f, mt_uniform_i,
    mt_texture, mt_state, mt_state_invalidate,
    mt_vertices, mt_draw, mt_clear, mt_present, mt_report,
    mt_vbuf_new, mt_vbuf_free, mt_vbuf_fill, mt_vbuf_bind, mt_draw_indexed,
    mt_uniform_f_part,
    vk_pipeline_ms,
    mt_cache_open, NULL,
    NULL,                               /* SMAA: not yet */
    vk_samples_max, mt_samples,
    mt_zrev,
    vk_gpu_ms,
    mt_tex_new_dxt,
    mt_target_copy,
    mt_draw_hint, vk_async_stats,
};

const Nv2aGfx *nv2a_gfx_vulkan(void)
{
    /* On a thread of its own unless told not to: at 6,459 draws a frame the
     * tablet went from 37 frames a second to 49 with it. */
    const char *v = getenv("RECOMP_VK_THREAD");
    return (v && v[0] == '0') ? &g_vulkan : &g_vulkan_mt;
}
