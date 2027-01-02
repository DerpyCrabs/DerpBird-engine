/*
 * Copyright (c) 2026, DerpBird contributors.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/AtomicRefCounted.h>
#include <AK/ByteString.h>
#include <AK/Format.h>
#include <AK/Math.h>
#include <AK/NeverDestroyed.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <Compositor/SkiaBackendContext.h>
#include <Compositor/VideoSuperResolution.h>
#include <LibCore/Environment.h>
#include <LibCore/Timer.h>

#include <core/SkCanvas.h>
#include <core/SkColorSpace.h>
#include <core/SkImage.h>
#include <core/SkPaint.h>
#include <core/SkSurface.h>
#include <gpu/MutableTextureState.h>
#include <gpu/ganesh/GrBackendSurface.h>
#include <gpu/ganesh/GrDirectContext.h>
#include <gpu/ganesh/SkImageGanesh.h>
#include <gpu/ganesh/SkSurfaceGanesh.h>

#if defined(USE_VULKAN) && defined(USE_VULKAN_DMABUF_IMAGES) && defined(AK_OS_LINUX)
#    include <LibGfx/VulkanContext.h>
#    include <dlfcn.h>
#    include <gpu/ganesh/vk/GrVkBackendSurface.h>
#    include <gpu/ganesh/vk/GrVkTypes.h>
#    include <gpu/vk/VulkanMutableTextureState.h>
#    include <string.h>
#    include <unistd.h>
#    define DERPBIRD_HAS_VULKAN_CUDA_VSR 1
#endif

namespace Compositor {

static Atomic<u8> s_vsr_mode { to_underlying(VideoSuperResolutionMode::Adaptive) };
static Atomic<u64> s_vsr_mode_generation { 1 };
static Atomic<bool> s_vsr_env_initialized { false };
static Atomic<bool> s_vsr_env_locked { false };

VideoSuperResolutionMode parse_video_super_resolution_mode(StringView value)
{
    if (value.equals_ignoring_ascii_case("off"sv) || value == "0"sv || value.equals_ignoring_ascii_case("disabled"sv))
        return VideoSuperResolutionMode::Off;
    if (value.equals_ignoring_ascii_case("adaptive"sv) || value.equals_ignoring_ascii_case("auto"sv))
        return VideoSuperResolutionMode::Adaptive;
    if (value.equals_ignoring_ascii_case("low"sv) || value == "1"sv)
        return VideoSuperResolutionMode::Low;
    if (value.equals_ignoring_ascii_case("medium"sv) || value == "2"sv)
        return VideoSuperResolutionMode::Medium;
    if (value.equals_ignoring_ascii_case("high"sv) || value == "3"sv)
        return VideoSuperResolutionMode::High;
    if (value.equals_ignoring_ascii_case("ultra"sv) || value == "4"sv)
        return VideoSuperResolutionMode::Ultra;
    return VideoSuperResolutionMode::Adaptive;
}

StringView video_super_resolution_mode_name(VideoSuperResolutionMode mode)
{
    switch (mode) {
    case VideoSuperResolutionMode::Off:
        return "off"sv;
    case VideoSuperResolutionMode::Adaptive:
        return "adaptive"sv;
    case VideoSuperResolutionMode::Low:
        return "low"sv;
    case VideoSuperResolutionMode::Medium:
        return "medium"sv;
    case VideoSuperResolutionMode::High:
        return "high"sv;
    case VideoSuperResolutionMode::Ultra:
        return "ultra"sv;
    }
    return "adaptive"sv;
}

static void ensure_env_initialized()
{
    if (s_vsr_env_initialized.exchange(true))
        return;
    if (auto env_mode = Core::Environment::get("DERPBIRD_VSR"sv); env_mode.has_value() && !env_mode->is_empty()) {
        s_vsr_mode.store(to_underlying(parse_video_super_resolution_mode(*env_mode)));
        s_vsr_env_locked.store(true);
    }
}

VideoSuperResolutionMode video_super_resolution_mode()
{
    ensure_env_initialized();
    return static_cast<VideoSuperResolutionMode>(s_vsr_mode.load());
}

void set_video_super_resolution_mode(VideoSuperResolutionMode mode)
{
    ensure_env_initialized();
    if (s_vsr_env_locked.load())
        return;
    auto next = to_underlying(mode);
    if (s_vsr_mode.exchange(next) != next) {
        s_vsr_mode_generation.fetch_add(1);
        dbgln("Compositor VSR: mode set to {}", video_super_resolution_mode_name(mode));
        VideoSuperResolutionProcessor::the().notify_mode_changed(mode);
    }
}

u64 video_super_resolution_mode_generation()
{
    ensure_env_initialized();
    return s_vsr_mode_generation.load();
}

Gfx::IntSize choose_video_super_resolution_output_size(Gfx::IntSize source_size, Gfx::IntSize target_physical_size, VideoSuperResolutionMode mode)
{
    int in_w = source_size.width();
    int in_h = source_size.height();
    int dst_w = target_physical_size.width();
    int dst_h = target_physical_size.height();

    if (mode == VideoSuperResolutionMode::Off || in_w <= 0 || in_h <= 0 || dst_w <= 0 || dst_h <= 0)
        return {};
    if (mode == VideoSuperResolutionMode::Adaptive && dst_w <= in_w && dst_h <= in_h)
        return {};

    // Skip tiny thumbnails/icons and already-4K (or larger) videos (orientation-agnostic).
    int long_side = max(in_w, in_h);
    int short_side = min(in_w, in_h);
    if (long_side < 256 || short_side < 144 || long_side >= 3840 || short_side >= 2160)
        return {};

    // Fixed quality modes intentionally supersample up to 5K. Auto uses the
    // smallest supported scale covering the physical target, subject to the
    // same ceiling. The per-sink GPU budget still controls inference quality.
    static constexpr int k_max_long_side = 5120;
    static constexpr int k_max_short_side = 2880;
    static constexpr double supported_scales[] = { 4.0 / 3.0, 1.5, 2.0, 3.0, 4.0 };

    Gfx::IntSize output;
    for (double factor : supported_scales) {
        int cand_w = (static_cast<int>(round(in_w * factor)) + 1) & ~1;
        int cand_h = (static_cast<int>(round(in_h * factor)) + 1) & ~1;
        int cand_long = max(cand_w, cand_h);
        int cand_short = min(cand_w, cand_h);
        if (cand_w <= in_w || cand_h <= in_h)
            continue;
        if (cand_long > k_max_long_side || cand_short > k_max_short_side)
            continue;
        output = { cand_w, cand_h };
        if (mode == VideoSuperResolutionMode::Adaptive && cand_w >= dst_w && cand_h >= dst_h)
            break;
    }
    return output;
}

#ifdef DERPBIRD_HAS_VULKAN_CUDA_VSR

namespace {

// Minimal CUDA Driver API ABI definitions (loaded dynamically via libcuda.so.1).
using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUstream = void*;
using CUexternalMemory = void*;
using CUexternalSemaphore = void*;
using CUevent = void*;
using CUdeviceptr = unsigned long long;

static constexpr CUresult CUDA_SUCCESS_VAL = 0;
static constexpr unsigned int CU_STREAM_NON_BLOCKING_VAL = 1;
static constexpr int CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_VAL = 1;
static constexpr unsigned int CUDA_EXTERNAL_MEMORY_DEDICATED_VAL = 0x1;
static constexpr int CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_VAL = 1;

struct CUuuid_compat {
    char bytes[16];
};

struct CUDA_EXTERNAL_MEMORY_HANDLE_DESC_compat {
    int type;
    union {
        int fd;
        struct {
            void* handle;
            void const* name;
        } win32;
        void const* nvSciBufObject;
    } handle;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CUDA_EXTERNAL_MEMORY_BUFFER_DESC_compat {
    unsigned long long offset;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC_compat {
    int type;
    union {
        int fd;
        struct {
            void* handle;
            void const* name;
        } win32;
        void const* nvSciSyncObj;
    } handle;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS_compat {
    struct {
        struct {
            unsigned long long value;
        } fence;
        union {
            void* fence;
            unsigned long long reserved;
        } nvSciSync;
        struct {
            unsigned long long key;
        } keyedMutex;
        unsigned int reserved[12];
    } params;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS_compat {
    struct {
        struct {
            unsigned long long value;
        } fence;
        union {
            void* fence;
            unsigned long long reserved;
        } nvSciSync;
        struct {
            unsigned long long key;
            unsigned int timeoutMs;
        } keyedMutex;
        unsigned int reserved[10];
    } params;
    unsigned int flags;
    unsigned int reserved[16];
};

// Minimal NvCVImage / NvVFX C ABI definitions (loaded dynamically via libVideoFX.so).
struct NvCVImage_compat {
    unsigned int width;
    unsigned int height;
    signed int pitch;
    int pixelFormat;
    int componentType;
    unsigned char pixelBytes;
    unsigned char componentBytes;
    unsigned char numComponents;
    unsigned char planar;
    unsigned char gpuMem;
    unsigned char colorspace;
    unsigned char reserved[2];
    void* pixels;
    void* deletePtr;
    void (*deleteProc)(void* p);
    unsigned long long bufferBytes;
};

static constexpr int NVCV_RGBA_VAL = 6;
static constexpr int NVCV_U8_VAL = 1;
static constexpr unsigned char NVCV_CHUNKY_VAL = 0;
static constexpr unsigned char NVCV_GPU_VAL = 1;

struct CudaApi {
    void* lib { nullptr };
    CUresult (*cuInit)(unsigned int) { nullptr };
    CUresult (*cuDeviceGetCount)(int*) { nullptr };
    CUresult (*cuDeviceGet)(CUdevice*, int) { nullptr };
    CUresult (*cuDeviceGetUuid)(CUuuid_compat*, CUdevice) { nullptr };
    CUresult (*cuDevicePrimaryCtxRetain)(CUcontext*, CUdevice) { nullptr };
    CUresult (*cuDevicePrimaryCtxRelease)(CUdevice) { nullptr };
    CUresult (*cuCtxPushCurrent)(CUcontext) { nullptr };
    CUresult (*cuCtxPopCurrent)(CUcontext*) { nullptr };
    CUresult (*cuStreamCreate)(CUstream*, unsigned int) { nullptr };
    CUresult (*cuStreamDestroy)(CUstream) { nullptr };
    CUresult (*cuStreamSynchronize)(CUstream) { nullptr };
    CUresult (*cuImportExternalMemory)(CUexternalMemory*, CUDA_EXTERNAL_MEMORY_HANDLE_DESC_compat const*) { nullptr };
    CUresult (*cuExternalMemoryGetMappedBuffer)(CUdeviceptr*, CUexternalMemory, CUDA_EXTERNAL_MEMORY_BUFFER_DESC_compat const*) { nullptr };
    CUresult (*cuDestroyExternalMemory)(CUexternalMemory) { nullptr };
    CUresult (*cuImportExternalSemaphore)(CUexternalSemaphore*, CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC_compat const*) { nullptr };
    CUresult (*cuDestroyExternalSemaphore)(CUexternalSemaphore) { nullptr };
    CUresult (*cuSignalExternalSemaphoresAsync)(CUexternalSemaphore const*, CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS_compat const*, unsigned int, CUstream) { nullptr };
    CUresult (*cuWaitExternalSemaphoresAsync)(CUexternalSemaphore const*, CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS_compat const*, unsigned int, CUstream) { nullptr };
    CUresult (*cuEventCreate)(CUevent*, unsigned int) { nullptr };
    CUresult (*cuEventDestroy)(CUevent) { nullptr };
    CUresult (*cuEventRecord)(CUevent, CUstream) { nullptr };
    CUresult (*cuEventElapsedTime)(float*, CUevent, CUevent) { nullptr };
    CUresult (*cuMemFree)(CUdeviceptr) { nullptr };

    bool has_external_semaphores() const
    {
        return cuImportExternalSemaphore && cuDestroyExternalSemaphore
            && cuSignalExternalSemaphoresAsync && cuWaitExternalSemaphoresAsync;
    }

    bool has_events() const
    {
        return cuEventCreate && cuEventDestroy && cuEventRecord && cuEventElapsedTime;
    }

    bool load()
    {
        if (lib)
            return true;
        lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib)
            return false;
        auto sym = [&](char const* name) -> void* { return dlsym(lib, name); };
        cuInit = reinterpret_cast<decltype(cuInit)>(sym("cuInit"));
        cuDeviceGetCount = reinterpret_cast<decltype(cuDeviceGetCount)>(sym("cuDeviceGetCount"));
        cuDeviceGet = reinterpret_cast<decltype(cuDeviceGet)>(sym("cuDeviceGet"));
        cuDeviceGetUuid = reinterpret_cast<decltype(cuDeviceGetUuid)>(sym("cuDeviceGetUuid"));
        cuDevicePrimaryCtxRetain = reinterpret_cast<decltype(cuDevicePrimaryCtxRetain)>(sym("cuDevicePrimaryCtxRetain"));
        cuDevicePrimaryCtxRelease = reinterpret_cast<decltype(cuDevicePrimaryCtxRelease)>(sym("cuDevicePrimaryCtxRelease"));
        cuCtxPushCurrent = reinterpret_cast<decltype(cuCtxPushCurrent)>(sym("cuCtxPushCurrent_v2"));
        if (!cuCtxPushCurrent)
            cuCtxPushCurrent = reinterpret_cast<decltype(cuCtxPushCurrent)>(sym("cuCtxPushCurrent"));
        cuCtxPopCurrent = reinterpret_cast<decltype(cuCtxPopCurrent)>(sym("cuCtxPopCurrent_v2"));
        if (!cuCtxPopCurrent)
            cuCtxPopCurrent = reinterpret_cast<decltype(cuCtxPopCurrent)>(sym("cuCtxPopCurrent"));
        cuStreamCreate = reinterpret_cast<decltype(cuStreamCreate)>(sym("cuStreamCreate"));
        cuStreamDestroy = reinterpret_cast<decltype(cuStreamDestroy)>(sym("cuStreamDestroy_v2"));
        if (!cuStreamDestroy)
            cuStreamDestroy = reinterpret_cast<decltype(cuStreamDestroy)>(sym("cuStreamDestroy"));
        cuStreamSynchronize = reinterpret_cast<decltype(cuStreamSynchronize)>(sym("cuStreamSynchronize"));
        cuImportExternalMemory = reinterpret_cast<decltype(cuImportExternalMemory)>(sym("cuImportExternalMemory"));
        cuExternalMemoryGetMappedBuffer = reinterpret_cast<decltype(cuExternalMemoryGetMappedBuffer)>(sym("cuExternalMemoryGetMappedBuffer"));
        cuDestroyExternalMemory = reinterpret_cast<decltype(cuDestroyExternalMemory)>(sym("cuDestroyExternalMemory"));
        cuImportExternalSemaphore = reinterpret_cast<decltype(cuImportExternalSemaphore)>(sym("cuImportExternalSemaphore"));
        cuDestroyExternalSemaphore = reinterpret_cast<decltype(cuDestroyExternalSemaphore)>(sym("cuDestroyExternalSemaphore"));
        cuSignalExternalSemaphoresAsync = reinterpret_cast<decltype(cuSignalExternalSemaphoresAsync)>(sym("cuSignalExternalSemaphoresAsync"));
        cuWaitExternalSemaphoresAsync = reinterpret_cast<decltype(cuWaitExternalSemaphoresAsync)>(sym("cuWaitExternalSemaphoresAsync"));
        cuEventCreate = reinterpret_cast<decltype(cuEventCreate)>(sym("cuEventCreate"));
        cuEventDestroy = reinterpret_cast<decltype(cuEventDestroy)>(sym("cuEventDestroy_v2"));
        if (!cuEventDestroy)
            cuEventDestroy = reinterpret_cast<decltype(cuEventDestroy)>(sym("cuEventDestroy"));
        cuEventRecord = reinterpret_cast<decltype(cuEventRecord)>(sym("cuEventRecord"));
        cuEventElapsedTime = reinterpret_cast<decltype(cuEventElapsedTime)>(sym("cuEventElapsedTime"));
        cuMemFree = reinterpret_cast<decltype(cuMemFree)>(sym("cuMemFree_v2"));
        if (!cuMemFree)
            cuMemFree = reinterpret_cast<decltype(cuMemFree)>(sym("cuMemFree"));

        return cuInit && cuDeviceGetCount && cuDeviceGet && cuDeviceGetUuid
            && cuDevicePrimaryCtxRetain && cuDevicePrimaryCtxRelease
            && cuCtxPushCurrent && cuCtxPopCurrent
            && cuStreamCreate && cuStreamDestroy && cuStreamSynchronize
            && cuImportExternalMemory && cuExternalMemoryGetMappedBuffer
            && cuDestroyExternalMemory && cuMemFree;
    }
};

struct VfxApi {
    void* vfx_lib { nullptr };
    int (*NvVFX_CreateEffect)(char const*, void**) { nullptr };
    void (*NvVFX_DestroyEffect)(void*) { nullptr };
    int (*NvVFX_SetU32)(void*, char const*, unsigned int) { nullptr };
    int (*NvVFX_SetImage)(void*, char const*, NvCVImage_compat*) { nullptr };
    int (*NvVFX_SetCudaStream)(void*, char const*, CUstream) { nullptr };
    int (*NvVFX_Load)(void*) { nullptr };
    int (*NvVFX_Run)(void*, int) { nullptr };

    bool load()
    {
        if (vfx_lib)
            return true;

        Vector<ByteString> search_dirs;
        if (auto custom = Core::Environment::get("DERPBIRD_VSR_LIBDIR"sv); custom.has_value() && !custom->is_empty()) {
            ByteString dir(*custom);
            if (!dir.ends_with('/'))
                dir = ByteString::formatted("{}/", dir);
            search_dirs.append(move(dir));
        }
        search_dirs.append("/usr/lib/mpv-vsr/"sv);
        if (auto home = Core::Environment::get("HOME"sv); home.has_value() && !home->is_empty())
            search_dirs.append(ByteString::formatted("{}/.local/lib/vsr-player/", *home));
        search_dirs.append("/usr/lib/"sv);

        ByteString lib_dir;
        for (auto const& candidate : search_dirs) {
            auto probe = ByteString::formatted("{}libVideoFX.so", candidate);
            if (access(probe.characters(), R_OK) == 0) {
                lib_dir = candidate;
                break;
            }
        }
        if (lib_dir.is_empty())
            return false;

        // Keep NGX strictly local inside the sandboxed compositor (never spawn nvidia-ngx-updater).
        setenv("__NGX_DISABLE_UPDATER", "1", 0);

        // Preload bundled TensorRT 10 locally to avoid global symbol clashes.
        static constexpr char const* trt_libs[] = {
            "libnvinfer.so.10",
            "libnvinfer_plugin.so.10",
            "libnvonnxparser.so.10",
        };
        for (auto const* name : trt_libs) {
            auto path = ByteString::formatted("{}{}", lib_dir, name);
            (void)dlopen(path.characters(), RTLD_NOW | RTLD_LOCAL);
        }

        // Load VFX dependency chain in topological order.
        static constexpr char const* dep_libs[] = {
            "libnppc.so",
            "libnppial.so",
            "libnppicc.so",
            "libnppidei.so",
            "libnppig.so",
            "libnppif.so",
            "libnppim.so",
            "libnppist.so",
            "libnppitc.so",
            "libcudnn.so",
            "libNVCVImage.so",
            "libnvngxruntime.so",
            "libnvidia-ngx-vsr.so",
            "libVideoFXLocal.so",
            "libVideoFX.so",
            "libnvVFXVideoSuperRes.so",
        };
        for (auto const* name : dep_libs) {
            auto path = ByteString::formatted("{}{}", lib_dir, name);
            (void)dlopen(path.characters(), RTLD_NOW | RTLD_GLOBAL);
        }

        auto vfx_path = ByteString::formatted("{}libVideoFX.so", lib_dir);
        vfx_lib = dlopen(vfx_path.characters(), RTLD_NOW | RTLD_GLOBAL);
        if (!vfx_lib)
            return false;

        auto sym = [&](char const* name) -> void* { return dlsym(vfx_lib, name); };
        NvVFX_CreateEffect = reinterpret_cast<decltype(NvVFX_CreateEffect)>(sym("NvVFX_CreateEffect"));
        NvVFX_DestroyEffect = reinterpret_cast<decltype(NvVFX_DestroyEffect)>(sym("NvVFX_DestroyEffect"));
        NvVFX_SetU32 = reinterpret_cast<decltype(NvVFX_SetU32)>(sym("NvVFX_SetU32"));
        NvVFX_SetImage = reinterpret_cast<decltype(NvVFX_SetImage)>(sym("NvVFX_SetImage"));
        NvVFX_SetCudaStream = reinterpret_cast<decltype(NvVFX_SetCudaStream)>(sym("NvVFX_SetCudaStream"));
        NvVFX_Load = reinterpret_cast<decltype(NvVFX_Load)>(sym("NvVFX_Load"));
        NvVFX_Run = reinterpret_cast<decltype(NvVFX_Run)>(sym("NvVFX_Run"));

        return NvVFX_CreateEffect && NvVFX_DestroyEffect && NvVFX_SetU32
            && NvVFX_SetImage && NvVFX_SetCudaStream && NvVFX_Load && NvVFX_Run;
    }
};

static Optional<uint32_t> find_memory_type(VkPhysicalDevice physical_device, uint32_t type_filter, VkMemoryPropertyFlags properties)
{
    VkPhysicalDeviceMemoryProperties mem_props {};
    vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_props);
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if ((type_filter & (1u << i)) && (mem_props.memoryTypes[i].propertyFlags & properties) == properties)
            return i;
    }
    return {};
}

struct SharedVkCudaBuffer {
    VkDevice device { VK_NULL_HANDLE };
    VkBuffer buffer { VK_NULL_HANDLE };
    VkDeviceMemory memory { VK_NULL_HANDLE };
    CUexternalMemory ext_mem { nullptr };
    CUdeviceptr cu_ptr { 0 };
    int width { 0 };
    int height { 0 };
    int pitch { 0 };
    VkDeviceSize size { 0 };

    void destroy(CudaApi const& cuda)
    {
        if (cu_ptr && cuda.cuMemFree) {
            cuda.cuMemFree(cu_ptr);
            cu_ptr = 0;
        }
        if (ext_mem && cuda.cuDestroyExternalMemory) {
            cuda.cuDestroyExternalMemory(ext_mem);
            ext_mem = nullptr;
        }
        if (buffer != VK_NULL_HANDLE && device != VK_NULL_HANDLE) {
            vkDestroyBuffer(device, buffer, nullptr);
            buffer = VK_NULL_HANDLE;
        }
        if (memory != VK_NULL_HANDLE && device != VK_NULL_HANDLE) {
            vkFreeMemory(device, memory, nullptr);
            memory = VK_NULL_HANDLE;
        }
        width = height = pitch = 0;
        size = 0;
    }

    bool allocate(Gfx::VulkanContext const& vk, CudaApi const& cuda, int w, int h, VkBufferUsageFlags usage)
    {
        destroy(cuda);
        device = vk.logical_device;
        width = w;
        height = h;
        // 256-byte row alignment satisfies both Vulkan copy alignment and NvCVImage CUDA pitch.
        pitch = (w * 4 + 255) & ~255;
        size = static_cast<VkDeviceSize>(pitch) * static_cast<VkDeviceSize>(h);

        VkExternalMemoryBufferCreateInfo ext_buf_info {};
        ext_buf_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
        ext_buf_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkBufferCreateInfo buf_info {};
        buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buf_info.pNext = &ext_buf_info;
        buf_info.size = size;
        buf_info.usage = usage;
        buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if (vkCreateBuffer(device, &buf_info, nullptr, &buffer) != VK_SUCCESS) {
            dbgln("Compositor VSR: vkCreateBuffer failed for {}x{}", w, h);
            destroy(cuda);
            return false;
        }

        VkMemoryRequirements mem_reqs {};
        vkGetBufferMemoryRequirements(device, buffer, &mem_reqs);

        auto mem_type = find_memory_type(vk.physical_device, mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!mem_type.has_value()) {
            dbgln("Compositor VSR: no device-local memory type for {}x{}", w, h);
            destroy(cuda);
            return false;
        }

        VkMemoryDedicatedAllocateInfo dedicated_info {};
        dedicated_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated_info.buffer = buffer;

        VkExportMemoryAllocateInfo export_info {};
        export_info.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        export_info.pNext = &dedicated_info;
        export_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkMemoryAllocateInfo alloc_info {};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.pNext = &export_info;
        alloc_info.allocationSize = mem_reqs.size;
        alloc_info.memoryTypeIndex = *mem_type;

        if (vkAllocateMemory(device, &alloc_info, nullptr, &memory) != VK_SUCCESS) {
            dbgln("Compositor VSR: vkAllocateMemory failed for {}x{}", w, h);
            destroy(cuda);
            return false;
        }
        if (vkBindBufferMemory(device, buffer, memory, 0) != VK_SUCCESS) {
            dbgln("Compositor VSR: vkBindBufferMemory failed for {}x{}", w, h);
            destroy(cuda);
            return false;
        }

        VkMemoryGetFdInfoKHR fd_info {};
        fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        fd_info.memory = memory;
        fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        int fd = -1;
        if (!vk.ext_procs.get_memory_fd || vk.ext_procs.get_memory_fd(device, &fd_info, &fd) != VK_SUCCESS || fd < 0) {
            dbgln("Compositor VSR: vkGetMemoryFdKHR failed for {}x{}", w, h);
            destroy(cuda);
            return false;
        }

        CUDA_EXTERNAL_MEMORY_HANDLE_DESC_compat handle_desc {};
        handle_desc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_VAL;
        handle_desc.handle.fd = fd;
        handle_desc.size = mem_reqs.size;
        handle_desc.flags = CUDA_EXTERNAL_MEMORY_DEDICATED_VAL;
        auto import_res = cuda.cuImportExternalMemory(&ext_mem, &handle_desc);
        if (import_res != CUDA_SUCCESS_VAL) {
            dbgln("Compositor VSR: cuImportExternalMemory failed ({}) for {}x{}", import_res, w, h);
            close(fd);
            destroy(cuda);
            return false;
        }
        // CUDA takes ownership of fd on successful cuImportExternalMemory.

        CUDA_EXTERNAL_MEMORY_BUFFER_DESC_compat map_desc {};
        map_desc.offset = 0;
        map_desc.size = size;
        auto map_res = cuda.cuExternalMemoryGetMappedBuffer(&cu_ptr, ext_mem, &map_desc);
        if (map_res != CUDA_SUCCESS_VAL || !cu_ptr) {
            dbgln("Compositor VSR: cuExternalMemoryGetMappedBuffer failed ({}) for {}x{}", map_res, w, h);
            destroy(cuda);
            return false;
        }
        return true;
    }

    NvCVImage_compat as_nvcv_image() const
    {
        NvCVImage_compat img {};
        img.width = static_cast<unsigned int>(width);
        img.height = static_cast<unsigned int>(height);
        img.pitch = pitch;
        img.pixelFormat = NVCV_RGBA_VAL;
        img.componentType = NVCV_U8_VAL;
        img.pixelBytes = 4;
        img.componentBytes = 1;
        img.numComponents = 4;
        img.planar = NVCV_CHUNKY_VAL;
        img.gpuMem = NVCV_GPU_VAL;
        img.pixels = reinterpret_cast<void*>(cu_ptr);
        img.bufferBytes = static_cast<unsigned long long>(size);
        return img;
    }
};

struct SharedVkCudaSemaphore {
    VkDevice device { VK_NULL_HANDLE };
    VkSemaphore vk_sem { VK_NULL_HANDLE };
    CUexternalSemaphore cu_sem { nullptr };

    void destroy(CudaApi const& cuda)
    {
        if (cu_sem && cuda.cuDestroyExternalSemaphore) {
            cuda.cuDestroyExternalSemaphore(cu_sem);
            cu_sem = nullptr;
        }
        if (vk_sem != VK_NULL_HANDLE && device != VK_NULL_HANDLE) {
            vkDestroySemaphore(device, vk_sem, nullptr);
            vk_sem = VK_NULL_HANDLE;
        }
        device = VK_NULL_HANDLE;
    }

    bool create(Gfx::VulkanContext const& vk, CudaApi const& cuda)
    {
        destroy(cuda);
        if (!vk.ext_procs.get_semaphore_fd || !cuda.has_external_semaphores())
            return false;

        device = vk.logical_device;

        VkExportSemaphoreCreateInfo export_info {};
        export_info.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        export_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkSemaphoreCreateInfo sem_info {};
        sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        sem_info.pNext = &export_info;

        if (vkCreateSemaphore(device, &sem_info, nullptr, &vk_sem) != VK_SUCCESS) {
            destroy(cuda);
            return false;
        }

        VkSemaphoreGetFdInfoKHR fd_info {};
        fd_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
        fd_info.semaphore = vk_sem;
        fd_info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
        int fd = -1;
        if (vk.ext_procs.get_semaphore_fd(device, &fd_info, &fd) != VK_SUCCESS || fd < 0) {
            destroy(cuda);
            return false;
        }

        CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC_compat desc {};
        desc.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_VAL;
        desc.handle.fd = fd;
        if (cuda.cuImportExternalSemaphore(&cu_sem, &desc) != CUDA_SUCCESS_VAL || !cu_sem) {
            close(fd);
            destroy(cuda);
            return false;
        }
        // CUDA takes ownership of fd on successful cuImportExternalSemaphore.
        return true;
    }
};

struct OwnedVkImage : public AtomicRefCounted<OwnedVkImage> {
    VkDevice device { VK_NULL_HANDLE };
    VkImage image { VK_NULL_HANDLE };
    VkDeviceMemory memory { VK_NULL_HANDLE };
    VkDeviceSize memory_size { 0 };
    VkImageLayout current_layout { VK_IMAGE_LAYOUT_UNDEFINED };
    int width { 0 };
    int height { 0 };

    ~OwnedVkImage()
    {
        if (image != VK_NULL_HANDLE && device != VK_NULL_HANDLE)
            vkDestroyImage(device, image, nullptr);
        if (memory != VK_NULL_HANDLE && device != VK_NULL_HANDLE)
            vkFreeMemory(device, memory, nullptr);
    }

    static RefPtr<OwnedVkImage> create(Gfx::VulkanContext const& vk, int w, int h, VkImageUsageFlags usage)
    {
        auto owned = adopt_ref(*new OwnedVkImage());
        owned->device = vk.logical_device;
        owned->width = w;
        owned->height = h;

        VkImageCreateInfo info {};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent = { static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (vkCreateImage(vk.logical_device, &info, nullptr, &owned->image) != VK_SUCCESS)
            return nullptr;

        VkMemoryRequirements reqs {};
        vkGetImageMemoryRequirements(vk.logical_device, owned->image, &reqs);
        auto mem_type = find_memory_type(vk.physical_device, reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (!mem_type.has_value())
            return nullptr;

        VkMemoryAllocateInfo alloc {};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.allocationSize = reqs.size;
        alloc.memoryTypeIndex = *mem_type;
        if (vkAllocateMemory(vk.logical_device, &alloc, nullptr, &owned->memory) != VK_SUCCESS)
            return nullptr;
        owned->memory_size = reqs.size;
        if (vkBindImageMemory(vk.logical_device, owned->image, owned->memory, 0) != VK_SUCCESS)
            return nullptr;
        return owned;
    }
};

static void release_owned_vk_image(void* context)
{
    static_cast<OwnedVkImage*>(context)->unref();
}

struct AdaptiveState {
    unsigned int quality { 4 };
    double ewma_cost_ms { 0.0 };
    double ewma_interval_ms { 33.3 };
    Optional<MonotonicTime> last_frame_time;
    int over_budget_streak { 0 };
    int under_budget_streak { 0 };
    u64 processed_frames { 0 };

    unsigned int select_quality(VideoSuperResolutionMode mode) const
    {
        switch (mode) {
        case VideoSuperResolutionMode::Low:
            return 1;
        case VideoSuperResolutionMode::Medium:
            return 2;
        case VideoSuperResolutionMode::High:
            return 3;
        case VideoSuperResolutionMode::Ultra:
            return 4;
        case VideoSuperResolutionMode::Adaptive:
            return quality;
        case VideoSuperResolutionMode::Off:
            return 0;
        }
        return 4;
    }

    void reset_to_max()
    {
        quality = 4;
        over_budget_streak = 0;
        under_budget_streak = 0;
    }

    void record_frame(double cost_ms, MonotonicTime now)
    {
        ++processed_frames;
        if (last_frame_time.has_value()) {
            double dt_ms = static_cast<double>((now - *last_frame_time).to_nanoseconds()) / 1e6;
            if (dt_ms >= 5.0 && dt_ms <= 200.0)
                ewma_interval_ms = ewma_interval_ms * 0.85 + dt_ms * 0.15;
        }
        last_frame_time = now;

        if (ewma_cost_ms <= 0.0)
            ewma_cost_ms = cost_ms;
        else
            ewma_cost_ms = ewma_cost_ms * 0.8 + cost_ms * 0.2;

        // Target keeping GPU VSR under ~65% of the video frame interval (clamped 9.5..22ms)
        // so high-end GPUs stay locked at Q4 even for 4K/5K @ 60fps.
        double budget_ms = clamp(ewma_interval_ms * 0.65, 9.5, 22.0);
        if (ewma_cost_ms > budget_ms) {
            ++over_budget_streak;
            under_budget_streak = 0;
            if (over_budget_streak >= 16 && quality > 1) {
                --quality;
                over_budget_streak = 0;
                dbgln("Compositor VSR: adaptive step down -> quality={} (ewma={:.2f}ms > budget={:.2f}ms)", quality, ewma_cost_ms, budget_ms);
            }
        } else if (ewma_cost_ms < budget_ms * 0.55) {
            ++under_budget_streak;
            over_budget_streak = 0;
            if (under_budget_streak >= 60 && quality < 4) {
                ++quality;
                under_budget_streak = 0;
                dbgln("Compositor VSR: adaptive step up -> quality={} (ewma={:.2f}ms < budget={:.2f}ms)", quality, ewma_cost_ms, budget_ms);
            }
        } else {
            over_budget_streak = 0;
            under_budget_streak = 0;
        }
    }
};

}

struct VideoSuperResolutionProcessor::Impl {
    AK_ALLOC_WITH_KMALLOC;
    CudaApi cuda;
    VfxApi vfx;
    bool probed { false };
    bool available { false };

    VkDevice vk_device { VK_NULL_HANDLE };
    VkCommandPool cmd_pool { VK_NULL_HANDLE };
    VkCommandBuffer cmd_buf_in { VK_NULL_HANDLE };
    VkCommandBuffer cmd_buf_out { VK_NULL_HANDLE };
    VkFence frame_fence { VK_NULL_HANDLE };
    bool frame_in_flight { false };

    CUdevice cu_device { 0 };
    CUcontext cu_ctx { nullptr };
    CUstream cu_stream { nullptr };
    CUevent ev_start { nullptr };
    CUevent ev_end { nullptr };
    SharedVkCudaSemaphore vk_to_cuda_sem;
    SharedVkCudaSemaphore cuda_to_vk_sem;
    bool use_external_semaphores { false };

    bool timing_pending { false };
    u64 last_timing_sink_id { 0 };
    VideoSuperResolutionMode last_timing_mode { VideoSuperResolutionMode::Off };
    MonotonicTime last_timing_submit_time {};
    double last_gpu_cost_ms { 0.0 };

    void* vfx_handle { nullptr };
    bool vfx_loaded { false };
    int cur_in_w { 0 };
    int cur_in_h { 0 };
    int cur_out_w { 0 };
    int cur_out_h { 0 };
    unsigned int cur_quality { 0 };

    RefPtr<OwnedVkImage> in_vk_image;
    sk_sp<SkSurface> in_surface;
    sk_sp<SkColorSpace> in_color_space;
    SharedVkCudaBuffer in_shared;
    SharedVkCudaBuffer out_shared;
    NvCVImage_compat src_nvcv {};
    NvCVImage_compat dst_nvcv {};
    Vector<RefPtr<OwnedVkImage>> out_pool;

    HashMap<u64, AdaptiveState> sink_states;
    VideoSuperResolutionStatus status {};
    Function<void(VideoSuperResolutionStatus const&)> status_callback;
    RefPtr<Core::Timer> idle_timer;
    RefPtr<Core::Timer> release_timer;
    Optional<MonotonicTime> last_status_emit;

    void emit_status(bool force = false)
    {
        if (!status_callback)
            return;
        auto now = MonotonicTime::now();
        if (!force && last_status_emit.has_value() && (now - *last_status_emit) < AK::Duration::from_milliseconds(500))
            return;
        last_status_emit = now;
        status_callback(status);
    }

    void mark_inactive()
    {
        if (idle_timer)
            idle_timer->stop();
        // Avoid churn during brief seeks or paused videos. Keep the short 1s
        // release delay once all video sinks have gone away.
        if (in_vk_image || vfx_handle || !out_pool.is_empty()) {
            auto delay = sink_states.is_empty() ? AK::Duration::from_milliseconds(1000) : AK::Duration::from_milliseconds(30000);
            if (!release_timer) {
                release_timer = Core::Timer::create_single_shot(delay, [this] {
                    if (!status.active)
                        cleanup_vfx_and_buffers();
                });
            }
            release_timer->restart(delay);
        }
        if (!status.active)
            return;
        status.active = false;
        status.effective_quality = 0;
        status.input_width = 0;
        status.input_height = 0;
        status.output_width = 0;
        status.output_height = 0;
        status.cost_ms = 0.0;
        emit_status(true);
    }

    void record_active_frame(u8 quality, int in_w, int in_h, int out_w, int out_h, double cost_ms)
    {
        if (release_timer && release_timer->is_active())
            release_timer->stop();
        bool important_change = !status.active
            || status.effective_quality != quality
            || status.input_width != static_cast<u32>(in_w)
            || status.input_height != static_cast<u32>(in_h)
            || status.output_width != static_cast<u32>(out_w)
            || status.output_height != static_cast<u32>(out_h);
        status.available = true;
        status.active = true;
        status.effective_quality = quality;
        status.input_width = static_cast<u32>(in_w);
        status.input_height = static_cast<u32>(in_h);
        status.output_width = static_cast<u32>(out_w);
        status.output_height = static_cast<u32>(out_h);
        status.cost_ms = cost_ms;
        if (!idle_timer) {
            idle_timer = Core::Timer::create_single_shot(AK::Duration::from_milliseconds(1500), [this] {
                mark_inactive();
            });
        }
        idle_timer->restart(AK::Duration::from_milliseconds(1500));
        emit_status(important_change);
    }

    ~Impl()
    {
        cleanup_gpu();
    }

    void wait_frame_in_flight()
    {
        if (!frame_in_flight)
            return;
        if (vk_device != VK_NULL_HANDLE && frame_fence != VK_NULL_HANDLE)
            vkWaitForFences(vk_device, 1, &frame_fence, VK_TRUE, UINT64_MAX);
        frame_in_flight = false;
    }

    void collect_completed_frame_timing()
    {
        if (!timing_pending || !ev_start || !ev_end || !cuda.cuEventElapsedTime || !cu_ctx)
            return;
        timing_pending = false;
        cuda.cuCtxPushCurrent(cu_ctx);
        float elapsed_ms = 0.0f;
        auto res = cuda.cuEventElapsedTime(&elapsed_ms, ev_start, ev_end);
        CUcontext popped = nullptr;
        cuda.cuCtxPopCurrent(&popped);
        if (res == CUDA_SUCCESS_VAL && elapsed_ms >= 0.0f && isfinite(elapsed_ms)) {
            last_gpu_cost_ms = static_cast<double>(elapsed_ms);
            if (last_timing_mode == VideoSuperResolutionMode::Adaptive) {
                if (auto it = sink_states.find(last_timing_sink_id); it != sink_states.end())
                    it->value.record_frame(last_gpu_cost_ms, last_timing_submit_time);
            }
        }
    }

    void disable_external_semaphores_on_error(VkQueue queue)
    {
        timing_pending = false;
        frame_in_flight = false;
        if (queue != VK_NULL_HANDLE)
            vkQueueWaitIdle(queue);
        if (cu_ctx && cuda.cuCtxPushCurrent) {
            cuda.cuCtxPushCurrent(cu_ctx);
            if (cu_stream && cuda.cuStreamSynchronize)
                cuda.cuStreamSynchronize(cu_stream);
            vk_to_cuda_sem.destroy(cuda);
            cuda_to_vk_sem.destroy(cuda);
            CUcontext popped = nullptr;
            cuda.cuCtxPopCurrent(&popped);
        }
        use_external_semaphores = false;
        dbgln("Compositor VSR: falling back to synchronous fence sync after async error");
    }

    void cleanup_vfx_and_buffers()
    {
        wait_frame_in_flight();
        timing_pending = false;
        last_gpu_cost_ms = 0;
        if (cu_ctx && cuda.cuCtxPushCurrent) {
            cuda.cuCtxPushCurrent(cu_ctx);
            if (cu_stream && cuda.cuStreamSynchronize)
                cuda.cuStreamSynchronize(cu_stream);
            if (vfx_handle && vfx.NvVFX_DestroyEffect) {
                vfx.NvVFX_DestroyEffect(vfx_handle);
                vfx_handle = nullptr;
            }
            vfx_loaded = false;
            in_shared.destroy(cuda);
            out_shared.destroy(cuda);
            CUcontext popped = nullptr;
            cuda.cuCtxPopCurrent(&popped);
        }
        in_surface.reset();
        in_vk_image = nullptr;
        in_color_space.reset();
        out_pool.clear();
        cur_in_w = cur_in_h = cur_out_w = cur_out_h = 0;
        cur_quality = 0;
    }

    void cleanup_gpu()
    {
        if (idle_timer)
            idle_timer->stop();
        if (release_timer)
            release_timer->stop();
        cleanup_vfx_and_buffers();
        if (cu_ctx && cuda.cuCtxPushCurrent) {
            cuda.cuCtxPushCurrent(cu_ctx);
            vk_to_cuda_sem.destroy(cuda);
            cuda_to_vk_sem.destroy(cuda);
            use_external_semaphores = false;
            if (ev_start && cuda.cuEventDestroy) {
                cuda.cuEventDestroy(ev_start);
                ev_start = nullptr;
            }
            if (ev_end && cuda.cuEventDestroy) {
                cuda.cuEventDestroy(ev_end);
                ev_end = nullptr;
            }
            if (cu_stream && cuda.cuStreamDestroy) {
                cuda.cuStreamDestroy(cu_stream);
                cu_stream = nullptr;
            }
            CUcontext popped = nullptr;
            cuda.cuCtxPopCurrent(&popped);
            cuda.cuDevicePrimaryCtxRelease(cu_device);
            cu_ctx = nullptr;
        }
        if (vk_device != VK_NULL_HANDLE) {
            if (frame_fence != VK_NULL_HANDLE) {
                vkDestroyFence(vk_device, frame_fence, nullptr);
                frame_fence = VK_NULL_HANDLE;
            }
            if (cmd_pool != VK_NULL_HANDLE) {
                vkDestroyCommandPool(vk_device, cmd_pool, nullptr);
                cmd_pool = VK_NULL_HANDLE;
                cmd_buf_in = VK_NULL_HANDLE;
                cmd_buf_out = VK_NULL_HANDLE;
            }
            vk_device = VK_NULL_HANDLE;
        }
    }

    bool ensure_initialized(Gfx::VulkanContext const& vk)
    {
        if (probed) {
            if (!available)
                return false;
            if (vk_device == vk.logical_device)
                return true;
            // Vulkan device changed; reinitialize resources for the new device.
            cleanup_gpu();
        }
        probed = true;
        available = false;

        if (!vk.ext_procs.get_memory_fd) {
            dbgln("Compositor VSR: vkGetMemoryFdKHR unavailable");
            return false;
        }
        if (!cuda.load()) {
            dbgln("Compositor VSR: libcuda.so.1 unavailable; VSR disabled");
            return false;
        }
        if (!vfx.load()) {
            dbgln("Compositor VSR: NVIDIA VFX libraries unavailable; VSR disabled");
            return false;
        }
        if (auto init_res = cuda.cuInit(0); init_res != CUDA_SUCCESS_VAL) {
            dbgln("Compositor VSR: cuInit failed ({})", init_res);
            return false;
        }

        int device_count = 0;
        if (cuda.cuDeviceGetCount(&device_count) != CUDA_SUCCESS_VAL || device_count <= 0) {
            dbgln("Compositor VSR: no CUDA devices found");
            return false;
        }

        // Match CUDA device UUID against the active Vulkan physical device.
        bool matched = false;
        for (int i = 0; i < device_count; ++i) {
            CUdevice dev = 0;
            if (cuda.cuDeviceGet(&dev, i) != CUDA_SUCCESS_VAL)
                continue;
            CUuuid_compat uuid {};
            if (cuda.cuDeviceGetUuid(&uuid, dev) != CUDA_SUCCESS_VAL)
                continue;
            if (vk.device_identity.bytes.size() >= 16 && memcmp(uuid.bytes, vk.device_identity.bytes.data(), 16) == 0) {
                cu_device = dev;
                matched = true;
                break;
            }
        }
        if (!matched) {
            dbgln("Compositor VSR: Vulkan GPU does not match any NVIDIA CUDA device; VSR disabled");
            return false;
        }

        if (cuda.cuDevicePrimaryCtxRetain(&cu_ctx, cu_device) != CUDA_SUCCESS_VAL || !cu_ctx) {
            dbgln("Compositor VSR: cuDevicePrimaryCtxRetain failed");
            return false;
        }
        if (cuda.cuCtxPushCurrent(cu_ctx) != CUDA_SUCCESS_VAL) {
            cleanup_gpu();
            return false;
        }
        auto stream_res = cuda.cuStreamCreate(&cu_stream, CU_STREAM_NON_BLOCKING_VAL);
        if (stream_res == CUDA_SUCCESS_VAL && cu_stream && cuda.has_events()) {
            if (cuda.cuEventCreate(&ev_start, 0) != CUDA_SUCCESS_VAL || cuda.cuEventCreate(&ev_end, 0) != CUDA_SUCCESS_VAL) {
                if (ev_start) {
                    cuda.cuEventDestroy(ev_start);
                    ev_start = nullptr;
                }
                if (ev_end) {
                    cuda.cuEventDestroy(ev_end);
                    ev_end = nullptr;
                }
            }
        }
        bool ext_sem_ok = (stream_res == CUDA_SUCCESS_VAL && cu_stream)
            && vk_to_cuda_sem.create(vk, cuda)
            && cuda_to_vk_sem.create(vk, cuda);
        if (!ext_sem_ok) {
            vk_to_cuda_sem.destroy(cuda);
            cuda_to_vk_sem.destroy(cuda);
        }
        use_external_semaphores = ext_sem_ok;
        CUcontext popped = nullptr;
        cuda.cuCtxPopCurrent(&popped);
        if (stream_res != CUDA_SUCCESS_VAL || !cu_stream) {
            dbgln("Compositor VSR: cuStreamCreate failed");
            cleanup_gpu();
            return false;
        }

        vk_device = vk.logical_device;
        VkCommandPoolCreateInfo pool_info {};
        pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool_info.queueFamilyIndex = vk.graphics_queue_family;
        if (vkCreateCommandPool(vk_device, &pool_info, nullptr, &cmd_pool) != VK_SUCCESS) {
            cleanup_gpu();
            return false;
        }

        VkCommandBuffer cbs[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
        VkCommandBufferAllocateInfo cb_info {};
        cb_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cb_info.commandPool = cmd_pool;
        cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb_info.commandBufferCount = 2;
        if (vkAllocateCommandBuffers(vk_device, &cb_info, cbs) != VK_SUCCESS) {
            cleanup_gpu();
            return false;
        }
        cmd_buf_in = cbs[0];
        cmd_buf_out = cbs[1];

        VkFenceCreateInfo fence_info {};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(vk_device, &fence_info, nullptr, &frame_fence) != VK_SUCCESS) {
            cleanup_gpu();
            return false;
        }

        available = true;
        status.available = true;
        emit_status(true);
        dbgln("Compositor VSR: initialized zero-copy Vulkan-CUDA NVIDIA NGX VSR (sync={})",
            use_external_semaphores ? "async-semaphore" : "fence-fallback");
        return true;
    }

    bool ensure_pipeline(Gfx::SkiaBackendContext& backend_context, int in_w, int in_h, int out_w, int out_h, unsigned int quality, sk_sp<SkColorSpace> const& color_space)
    {
        auto const& vk = backend_context.vulkan_context();
        bool dims_changed = (!vfx_loaded || cur_in_w != in_w || cur_in_h != in_h || cur_out_w != out_w || cur_out_h != out_h);
        bool cs_changed = !SkColorSpace::Equals(in_color_space.get(), color_space.get());

        if (!dims_changed) {
            if (cur_quality != quality) {
                cuda.cuCtxPushCurrent(cu_ctx);
                int r = vfx.NvVFX_SetU32(vfx_handle, "QualityLevel", quality);
                CUcontext popped = nullptr;
                cuda.cuCtxPopCurrent(&popped);
                if (r == 0)
                    cur_quality = quality;
            }
            if (cs_changed && in_vk_image) {
                if (!wrap_input_surface(backend_context, color_space))
                    return false;
            }
            return true;
        }

        // Wait for any prior work before resizing shared buffers.
        cuda.cuCtxPushCurrent(cu_ctx);
        cuda.cuStreamSynchronize(cu_stream);

        if (cur_in_w != in_w || cur_in_h != in_h || !in_shared.cu_ptr) {
            if (!in_shared.allocate(vk, cuda, in_w, in_h, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
                CUcontext popped = nullptr;
                cuda.cuCtxPopCurrent(&popped);
                return false;
            }
            in_surface.reset();
            in_vk_image = OwnedVkImage::create(vk, in_w, in_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
            if (!in_vk_image || !wrap_input_surface(backend_context, color_space)) {
                dbgln("Compositor VSR: failed to create/wrap input Vulkan image {}x{}", in_w, in_h);
                CUcontext popped = nullptr;
                cuda.cuCtxPopCurrent(&popped);
                return false;
            }
        }

        if (cur_out_w != out_w || cur_out_h != out_h || !out_shared.cu_ptr) {
            if (!out_shared.allocate(vk, cuda, out_w, out_h, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
                CUcontext popped = nullptr;
                cuda.cuCtxPopCurrent(&popped);
                return false;
            }
            out_pool.clear();
        }

        if (!vfx_handle) {
            if (vfx.NvVFX_CreateEffect("VideoSuperRes", &vfx_handle) != 0 || !vfx_handle) {
                dbgln("Compositor VSR: NvVFX_CreateEffect(VideoSuperRes) failed");
                CUcontext popped = nullptr;
                cuda.cuCtxPopCurrent(&popped);
                return false;
            }
            vfx.NvVFX_SetCudaStream(vfx_handle, "CudaStream", cu_stream);
        }

        vfx.NvVFX_SetU32(vfx_handle, "QualityLevel", quality);
        src_nvcv = in_shared.as_nvcv_image();
        dst_nvcv = out_shared.as_nvcv_image();
        int r_src = vfx.NvVFX_SetImage(vfx_handle, "SrcImage0", &src_nvcv);
        int r_dst = vfx.NvVFX_SetImage(vfx_handle, "DstImage0", &dst_nvcv);
        if (r_src != 0 || r_dst != 0) {
            dbgln("Compositor VSR: NvVFX_SetImage failed (src={}, dst={})", r_src, r_dst);
            CUcontext popped = nullptr;
            cuda.cuCtxPopCurrent(&popped);
            return false;
        }

        if (!vfx_loaded) {
            int r_load = vfx.NvVFX_Load(vfx_handle);
            if (r_load != 0) {
                dbgln("Compositor VSR: NvVFX_Load failed ({}); disabling VSR for this compositor session", r_load);
                vfx.NvVFX_DestroyEffect(vfx_handle);
                vfx_handle = nullptr;
                available = false;
                status.available = false;
                mark_inactive();
                emit_status(true);
                CUcontext popped = nullptr;
                cuda.cuCtxPopCurrent(&popped);
                return false;
            }
            vfx_loaded = true;
        }

        CUcontext popped = nullptr;
        cuda.cuCtxPopCurrent(&popped);

        cur_in_w = in_w;
        cur_in_h = in_h;
        cur_out_w = out_w;
        cur_out_h = out_h;
        cur_quality = quality;
        dbgln("Compositor VSR: active {}x{} -> {}x{} quality={}", in_w, in_h, out_w, out_h, quality);
        return true;
    }

    bool wrap_input_surface(Gfx::SkiaBackendContext& backend_context, sk_sp<SkColorSpace> const& color_space)
    {
        auto* gr_context = backend_context.sk_context();
        if (!gr_context || !in_vk_image)
            return false;

        GrVkImageInfo info {};
        info.fImage = in_vk_image->image;
        info.fImageTiling = VK_IMAGE_TILING_OPTIMAL;
        info.fImageLayout = in_vk_image->current_layout;
        info.fFormat = VK_FORMAT_R8G8B8A8_UNORM;
        info.fImageUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        info.fSampleCount = 1;
        info.fLevelCount = 1;
        info.fCurrentQueueFamily = VK_QUEUE_FAMILY_IGNORED;
        info.fProtected = skgpu::Protected::kNo;
        info.fSharingMode = VK_SHARING_MODE_EXCLUSIVE;

        auto rt = GrBackendRenderTargets::MakeVk(in_vk_image->width, in_vk_image->height, info);
        in_vk_image->ref();
        auto cs = color_space ? color_space : SkColorSpace::MakeSRGB();
        // SkSurfaces::WrapBackendRenderTarget always invokes releaseProc even on failure.
        in_surface = SkSurfaces::WrapBackendRenderTarget(gr_context, rt, kTopLeft_GrSurfaceOrigin, kRGBA_8888_SkColorType, cs, nullptr, release_owned_vk_image, in_vk_image.ptr());
        if (!in_surface) {
            dbgln("Compositor VSR: SkSurfaces::WrapBackendRenderTarget failed for {}x{}", in_vk_image->width, in_vk_image->height);
            return false;
        }
        in_color_space = cs;
        return true;
    }

    RefPtr<OwnedVkImage> acquire_output_image(Gfx::VulkanContext const& vk, int w, int h)
    {
        for (auto const& slot : out_pool) {
            if (slot->ref_count() == 1 && slot->width == w && slot->height == h)
                return slot;
        }
        auto fresh = OwnedVkImage::create(vk, w, h, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        if (!fresh)
            return nullptr;
        if (out_pool.size() < 4)
            out_pool.append(fresh);
        return fresh;
    }

    bool submit_copy_image_to_buffer(Gfx::VulkanContext const& vk, OwnedVkImage& src_image, SharedVkCudaBuffer const& dst_buf, VkSemaphore signal_sem, bool wait_fence)
    {
        vkResetCommandBuffer(cmd_buf_in, 0);
        VkCommandBufferBeginInfo begin {};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd_buf_in, &begin) != VK_SUCCESS)
            return false;

        // Ensure Skia's preceding render pass on graphics_queue is visible before transfer read.
        VkImageMemoryBarrier src_ready {};
        src_ready.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        src_ready.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        src_ready.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        src_ready.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        src_ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        src_ready.image = src_image.image;
        src_ready.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        src_ready.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        src_ready.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd_buf_in, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &src_ready);

        VkBufferImageCopy region {};
        region.bufferOffset = 0;
        region.bufferRowLength = static_cast<uint32_t>(dst_buf.pitch / 4);
        region.bufferImageHeight = static_cast<uint32_t>(dst_buf.height);
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { static_cast<uint32_t>(dst_buf.width), static_cast<uint32_t>(dst_buf.height), 1 };

        vkCmdCopyImageToBuffer(cmd_buf_in, src_image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_buf.buffer, 1, &region);

        VkMemoryBarrier barrier {};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd_buf_in, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);

        if (vkEndCommandBuffer(cmd_buf_in) != VK_SUCCESS)
            return false;

        VkSubmitInfo submit {};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd_buf_in;
        if (signal_sem != VK_NULL_HANDLE) {
            submit.signalSemaphoreCount = 1;
            submit.pSignalSemaphores = &signal_sem;
        }
        VkFence submit_fence = VK_NULL_HANDLE;
        if (wait_fence) {
            vkResetFences(vk_device, 1, &frame_fence);
            submit_fence = frame_fence;
        }
        if (vkQueueSubmit(vk.graphics_queue, 1, &submit, submit_fence) != VK_SUCCESS)
            return false;
        if (wait_fence)
            return vkWaitForFences(vk_device, 1, &frame_fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
        return true;
    }

    bool submit_copy_buffer_to_image(Gfx::VulkanContext const& vk, SharedVkCudaBuffer const& src_buf, OwnedVkImage& dst_image, VkSemaphore wait_sem, bool wait_fence)
    {
        vkResetCommandBuffer(cmd_buf_out, 0);
        VkCommandBufferBeginInfo begin {};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cmd_buf_out, &begin) != VK_SUCCESS)
            return false;

        VkImageMemoryBarrier to_dst {};
        to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_dst.oldLayout = dst_image.current_layout;
        to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_dst.image = dst_image.image;
        to_dst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        to_dst.srcAccessMask = dst_image.current_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ? VK_ACCESS_SHADER_READ_BIT : 0;
        to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd_buf_out, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_dst);

        VkBufferImageCopy region {};
        region.bufferOffset = 0;
        region.bufferRowLength = static_cast<uint32_t>(src_buf.pitch / 4);
        region.bufferImageHeight = static_cast<uint32_t>(src_buf.height);
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { static_cast<uint32_t>(src_buf.width), static_cast<uint32_t>(src_buf.height), 1 };
        vkCmdCopyBufferToImage(cmd_buf_out, src_buf.buffer, dst_image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        VkImageMemoryBarrier to_shader {};
        to_shader.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_shader.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        to_shader.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        to_shader.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_shader.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_shader.image = dst_image.image;
        to_shader.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        to_shader.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        to_shader.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd_buf_out, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_shader);

        if (vkEndCommandBuffer(cmd_buf_out) != VK_SUCCESS)
            return false;

        vkResetFences(vk_device, 1, &frame_fence);
        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo submit {};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd_buf_out;
        if (wait_sem != VK_NULL_HANDLE) {
            submit.waitSemaphoreCount = 1;
            submit.pWaitSemaphores = &wait_sem;
            submit.pWaitDstStageMask = &wait_stage;
        }
        if (vkQueueSubmit(vk.graphics_queue, 1, &submit, frame_fence) != VK_SUCCESS)
            return false;
        dst_image.current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (wait_fence) {
            if (vkWaitForFences(vk_device, 1, &frame_fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
                return false;
            frame_in_flight = false;
        } else {
            frame_in_flight = true;
        }
        return true;
    }

    sk_sp<SkImage> upscale(
        Media::VideoSinkHandle sink_handle,
        sk_sp<SkImage> const& source_image,
        Gfx::IntSize source_visible_size,
        Gfx::IntSize target_physical_size,
        RefPtr<Gfx::SkiaBackendContext> const& skia_backend_context)
    {
        auto mode = video_super_resolution_mode();
        if (mode == VideoSuperResolutionMode::Off || !source_image || !skia_backend_context || !skia_backend_context->sk_context())
            return nullptr;

        int in_w = min(source_visible_size.width(), source_image->width());
        int in_h = min(source_visible_size.height(), source_image->height());
        auto out_size = choose_video_super_resolution_output_size({ in_w, in_h }, target_physical_size, mode);
        if (out_size.is_empty())
            return nullptr;

        auto const& vk = skia_backend_context->vulkan_context();
        if (!ensure_initialized(vk))
            return nullptr;

        // Finish any previous pipelined frame before reusing shared Vulkan-CUDA resources,
        // and collect its exact GPU execution time without stalling mid-frame.
        wait_frame_in_flight();
        collect_completed_frame_timing();

        auto& adaptive = sink_states.ensure(sink_handle.value(), [] { return AdaptiveState {}; });
        unsigned int quality = adaptive.select_quality(mode);
        if (quality == 0)
            return nullptr;

        auto color_space = source_image->refColorSpace();
        if (!ensure_pipeline(*skia_backend_context, in_w, in_h, out_size.width(), out_size.height(), quality, color_space))
            return nullptr;

        auto out_vk = acquire_output_image(vk, out_size.width(), out_size.height());
        if (!out_vk)
            return nullptr;

        auto* gr_context = skia_backend_context->sk_context();

        // 1. Render source SkImage (YCbCr DMA-BUF or bitmap) into our optimal RGBA8 surface with exact CICP conversion.
        SkRect src_rect = SkRect::MakeIWH(in_w, in_h);
        SkRect dst_rect = SkRect::MakeIWH(in_w, in_h);
        SkPaint blit_paint;
        blit_paint.setBlendMode(SkBlendMode::kSrc);
        in_surface->getCanvas()->drawImageRect(source_image.get(), src_rect, dst_rect, SkSamplingOptions(SkFilterMode::kNearest), &blit_paint, SkCanvas::kStrict_SrcRectConstraint);

        // Flush Skia and let Skia transition in_vk_image cleanly into TRANSFER_SRC_OPTIMAL
        // without stalling the CPU (cmd_buf_in submits to the same graphics_queue).
        auto transfer_state = skgpu::MutableTextureStates::MakeVulkan(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED);
        gr_context->flush(in_surface.get(), GrFlushInfo {}, &transfer_state);
        gr_context->submit(GrSyncCpu::kNo);
        in_vk_image->current_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        double reported_cost = last_gpu_cost_ms;

        if (use_external_semaphores) {
            // 2. Copy optimal in_vk_image -> shared input buffer, signaling vk_to_cuda_sem on GPU.
            if (!submit_copy_image_to_buffer(vk, *in_vk_image, in_shared, vk_to_cuda_sem.vk_sem, /*wait_fence=*/false))
                return nullptr;

            // 3. Queue GPU wait -> NVIDIA NGX VSR inference -> GPU signal onto cu_stream with zero CPU stalls.
            cuda.cuCtxPushCurrent(cu_ctx);
            CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS_compat wait_params {};
            auto wait_res = cuda.cuWaitExternalSemaphoresAsync(&vk_to_cuda_sem.cu_sem, &wait_params, 1, cu_stream);
            bool record_events = (wait_res == CUDA_SUCCESS_VAL && ev_start && ev_end && cuda.cuEventRecord);
            if (record_events)
                (void)cuda.cuEventRecord(ev_start, cu_stream);
            int run_res = (wait_res == CUDA_SUCCESS_VAL) ? vfx.NvVFX_Run(vfx_handle, 1) : -1;
            if (record_events && run_res == 0)
                (void)cuda.cuEventRecord(ev_end, cu_stream);
            CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS_compat signal_params {};
            auto sig_res = (wait_res == CUDA_SUCCESS_VAL && run_res == 0)
                ? cuda.cuSignalExternalSemaphoresAsync(&cuda_to_vk_sem.cu_sem, &signal_params, 1, cu_stream)
                : -1;
            CUcontext popped = nullptr;
            cuda.cuCtxPopCurrent(&popped);

            if (wait_res != CUDA_SUCCESS_VAL || run_res != 0 || sig_res != CUDA_SUCCESS_VAL) {
                dbgln("Compositor VSR: async CUDA step failed (wait={}, run={}, sig={})", wait_res, run_res, sig_res);
                disable_external_semaphores_on_error(vk.graphics_queue);
                return nullptr;
            }

            // 4. Queue shared output buffer -> pooled optimal Vulkan image, waiting on cuda_to_vk_sem on GPU.
            if (!submit_copy_buffer_to_image(vk, out_shared, *out_vk, cuda_to_vk_sem.vk_sem, /*wait_fence=*/false)) {
                disable_external_semaphores_on_error(vk.graphics_queue);
                return nullptr;
            }

            if (record_events) {
                timing_pending = true;
                last_timing_sink_id = sink_handle.value();
                last_timing_mode = mode;
                last_timing_submit_time = MonotonicTime::now();
            }
            if (mode != VideoSuperResolutionMode::Adaptive)
                ++adaptive.processed_frames;
            reported_cost = mode == VideoSuperResolutionMode::Adaptive && adaptive.ewma_cost_ms > 0.0
                ? adaptive.ewma_cost_ms
                : last_gpu_cost_ms;
        } else {
            // Synchronous fallback when VK_KHR_external_semaphore_fd or CUDA external semaphores are unavailable.
            if (!submit_copy_image_to_buffer(vk, *in_vk_image, in_shared, VK_NULL_HANDLE, /*wait_fence=*/true))
                return nullptr;

            auto t0 = MonotonicTime::now();
            cuda.cuCtxPushCurrent(cu_ctx);
            bool record_events = (ev_start && ev_end && cuda.cuEventRecord && cuda.cuEventElapsedTime);
            if (record_events)
                (void)cuda.cuEventRecord(ev_start, cu_stream);
            int run_res = vfx.NvVFX_Run(vfx_handle, 1);
            if (record_events && run_res == 0)
                (void)cuda.cuEventRecord(ev_end, cu_stream);
            auto sync_res = cuda.cuStreamSynchronize(cu_stream);
            float gpu_ms = -1.0f;
            if (record_events && run_res == 0 && sync_res == CUDA_SUCCESS_VAL)
                (void)cuda.cuEventElapsedTime(&gpu_ms, ev_start, ev_end);
            CUcontext popped = nullptr;
            cuda.cuCtxPopCurrent(&popped);
            auto t1 = MonotonicTime::now();

            if (run_res != 0 || sync_res != CUDA_SUCCESS_VAL) {
                dbgln("Compositor VSR: NvVFX_Run failed (run={}, sync={})", run_res, sync_res);
                return nullptr;
            }

            double cost_ms = (gpu_ms >= 0.0f && isfinite(gpu_ms))
                ? static_cast<double>(gpu_ms)
                : static_cast<double>((t1 - t0).to_nanoseconds()) / 1e6;
            last_gpu_cost_ms = cost_ms;
            if (mode == VideoSuperResolutionMode::Adaptive)
                adaptive.record_frame(cost_ms, t1);
            else
                ++adaptive.processed_frames;

            if (!submit_copy_buffer_to_image(vk, out_shared, *out_vk, VK_NULL_HANDLE, /*wait_fence=*/true))
                return nullptr;

            reported_cost = mode == VideoSuperResolutionMode::Adaptive && adaptive.ewma_cost_ms > 0.0
                ? adaptive.ewma_cost_ms
                : cost_ms;
        }

        if (adaptive.processed_frames == 1 || (adaptive.processed_frames > 0 && adaptive.processed_frames % 120 == 0)) {
            dbgln("Compositor VSR: sink={} {}x{}->{}x{} mode={} q={} gpu={:.2f}ms sync={} frames={}",
                sink_handle.value(), in_w, in_h, out_size.width(), out_size.height(),
                video_super_resolution_mode_name(mode), quality, reported_cost,
                use_external_semaphores ? "async" : "fence", adaptive.processed_frames);
        }

        GrVkImageInfo out_info {};
        out_info.fImage = out_vk->image;
        out_info.fAlloc.fMemory = out_vk->memory;
        out_info.fAlloc.fSize = out_vk->memory_size;
        out_info.fImageTiling = VK_IMAGE_TILING_OPTIMAL;
        out_info.fImageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        out_info.fFormat = VK_FORMAT_R8G8B8A8_UNORM;
        out_info.fImageUsageFlags = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        out_info.fSampleCount = 1;
        out_info.fLevelCount = 1;
        out_info.fCurrentQueueFamily = VK_QUEUE_FAMILY_IGNORED;
        out_info.fProtected = skgpu::Protected::kNo;
        out_info.fSharingMode = VK_SHARING_MODE_EXCLUSIVE;

        auto backend_tex = GrBackendTextures::MakeVk(out_size.width(), out_size.height(), out_info);
        out_vk->ref();
        // SkImages::BorrowTextureFrom always invokes releaseProc even on failure.
        auto result = SkImages::BorrowTextureFrom(
            gr_context,
            backend_tex,
            kTopLeft_GrSurfaceOrigin,
            kRGBA_8888_SkColorType,
            kOpaque_SkAlphaType,
            color_space ? color_space : SkColorSpace::MakeSRGB(),
            release_owned_vk_image,
            out_vk.ptr());
        if (!result) {
            dbgln("Compositor VSR: SkImages::BorrowTextureFrom failed for {}x{}", out_size.width(), out_size.height());
            return result;
        }
        record_active_frame(static_cast<u8>(quality), in_w, in_h, out_size.width(), out_size.height(), reported_cost);
        return result;
    }

    void reset_quality_for_mode_change(VideoSuperResolutionMode mode)
    {
        if (mode == VideoSuperResolutionMode::Ultra || mode == VideoSuperResolutionMode::Adaptive) {
            for (auto& [_, state] : sink_states)
                state.reset_to_max();
        }
    }

    void forget_sink(Media::VideoSinkHandle handle)
    {
        sink_states.remove(handle.value());
        if (sink_states.is_empty())
            mark_inactive();
    }
};

#else

struct VideoSuperResolutionProcessor::Impl {
    AK_ALLOC_WITH_KMALLOC;
    VideoSuperResolutionStatus status {};
    Function<void(VideoSuperResolutionStatus const&)> status_callback;
    void mark_inactive() { }
    void emit_status(bool = false) { }
    void reset_quality_for_mode_change(VideoSuperResolutionMode) { }
    sk_sp<SkImage> upscale(Media::VideoSinkHandle, sk_sp<SkImage> const&, Gfx::IntSize, Gfx::IntSize, RefPtr<Gfx::SkiaBackendContext> const&)
    {
        return nullptr;
    }
    void forget_sink(Media::VideoSinkHandle) { }
};

#endif

VideoSuperResolutionProcessor::VideoSuperResolutionProcessor()
    : m_impl(make<Impl>())
{
}

VideoSuperResolutionProcessor::~VideoSuperResolutionProcessor() = default;

VideoSuperResolutionProcessor& VideoSuperResolutionProcessor::the()
{
    static NeverDestroyed<VideoSuperResolutionProcessor> instance;
    return *instance;
}

void VideoSuperResolutionProcessor::prewarm(Gfx::SkiaBackendContext& skia_backend_context)
{
#ifdef DERPBIRD_HAS_VULKAN_CUDA_VSR
    if (video_super_resolution_mode() == VideoSuperResolutionMode::Off)
        return;
    if (!skia_backend_context.sk_context())
        return;
    (void)m_impl->ensure_initialized(skia_backend_context.vulkan_context());
#else
    (void)skia_backend_context;
#endif
}

void VideoSuperResolutionProcessor::set_status_callback(Function<void(VideoSuperResolutionStatus const&)> callback)
{
    m_impl->status_callback = move(callback);
    m_impl->emit_status(true);
}

VideoSuperResolutionStatus VideoSuperResolutionProcessor::current_status() const
{
    return m_impl->status;
}

void VideoSuperResolutionProcessor::notify_mode_changed(VideoSuperResolutionMode mode)
{
    m_impl->reset_quality_for_mode_change(mode);
    if (mode == VideoSuperResolutionMode::Off)
        m_impl->mark_inactive();
    else
        m_impl->emit_status(true);
}

sk_sp<SkImage> VideoSuperResolutionProcessor::maybe_upscale(
    Media::VideoSinkHandle sink_handle,
    sk_sp<SkImage> const& source_image,
    Gfx::IntSize source_visible_size,
    Gfx::IntSize target_physical_size,
    RefPtr<Gfx::SkiaBackendContext> const& skia_backend_context)
{
    return m_impl->upscale(sink_handle, source_image, source_visible_size, target_physical_size, skia_backend_context);
}

void VideoSuperResolutionProcessor::forget_video_sink(Media::VideoSinkHandle handle)
{
    m_impl->forget_sink(handle);
}

}
