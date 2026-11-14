#include "ge_gpu_backend.hpp"
#include "ge_gpu_vulkan_shaders.hpp"
#include "ge_gpu_vulkan_post_shaders.hpp"
#include "vcs_config.hpp"
#include "vulkan_driver_android.hpp"
#include "display_window_android.hpp"

// Every vk* call goes through volk's function pointers, so the renderer runs on
// whichever driver vulkan_driver_android.cpp loaded (system or custom).
#include "volk.h"
#include <android/log.h>
#include <android/native_window.h>

#include <algorithm>
#include <map>
#include <iterator>
#include <memory>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <cmath>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace vcs {
namespace {

constexpr std::uint32_t kWidth = 480u;
constexpr std::uint32_t kHeight = 272u;
// VCS renders the world (and the HUD over it) into a 512x320 surface at
// 0x88000, then its 64 composition quads sample all of it back into the
// 480x272 display. Measured on device: world scissor 512,320, composition UVs
// up to 512,320. At 480x272 the world was cropped and the composition clamped
// past the edge - the streaks down the bottom and right of the screen.
constexpr std::uint32_t kWorldWidth = 512u;
constexpr std::uint32_t kWorldHeight = 320u;
constexpr VkDeviceSize kVertexCapacity = 32u * 1024u * 1024u;
// Indexed meshes and strips keep their unique vertices once and draw through
// 32-bit indices, instead of expanding into a triangle list of 60-byte vertices.
constexpr VkDeviceSize kIndexCapacity = 16u * 1024u * 1024u;
constexpr VkDeviceSize kStagingRingCapacity = 16u * 1024u * 1024u;

struct Buffer {
    VkBuffer handle{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    void *mapped{};
    VkDeviceSize size{};
    bool coherent{true};
};

struct DrawBatch {
    GeGpuDrawDescriptor draw{};
    std::uint32_t first{};
    std::uint32_t count{};
    std::uint64_t texture_key{};
    bool textured{};
    bool framebuffer_feedback{};
    // Drawn with vkCmdDrawIndexed from [index_first, index_first + index_count)
    // of the frame's index buffer; first/count still span its vertices.
    bool indexed{};
    std::uint32_t index_first{};
    std::uint32_t index_count{};
    // Resolved on the game thread when the frame is handed to the render
    // thread, which must not look at the texture cache: VK_NULL_HANDLE when the
    // texture is not resident.
    VkDescriptorSet descriptor{VK_NULL_HANDLE};
    bool texture_cached{};
    // Model-space vertices; the vertex shader applies `transform`.
    bool hardware{};
    GeGpuHardwareTransform transform{};
};

// A frame's vertices or indices, written straight into a persistently mapped
// GPU buffer as the draws arrive. Two such buffers alternate (the GPU reads
// one frame's while the next is built), so the frame no longer needs a second
// copy into GPU memory at submit time. Capacity is checked by the callers.
template <typename T>
struct MappedArray {
    T *base{};
    std::size_t count{};
    std::size_t capacity{};
    [[nodiscard]] std::size_t size() const noexcept { return count; }
    [[nodiscard]] bool empty() const noexcept { return count == 0u; }
    [[nodiscard]] T *data() noexcept { return base; }
    void clear() noexcept { count = 0u; }
    void resize(std::size_t n) noexcept { count = n; }  // new elements are left as they are
    void append(const T *source, std::size_t n) noexcept {
        if (n != 0u) std::memcpy(base + count, source, n * sizeof(T));
        count += n;
    }
};

// Accumulate counters, written by whichever thread records draws (the decode
// thread while deferral is on) and merged into the report when it is drained.
struct AccumulateStats {
    std::uint64_t draw_calls{}, hw_draw_calls{}, vertices{}, hw_vertices{}, triangles{};
};
AccumulateStats g_accumulate_stats;

// One hardware-transformed draw's constants, std430 as the vertex shader's
// Transform: model->clip folded with the PSP viewport into the target's NDC.
struct GpuTransform {
    std::array<float, 4> row0{}, row1{}, row2{}, row3{};
    std::array<float, 4> view_z{};
    std::array<float, 4> uv_scale_offset{};
    std::array<float, 4> fog{};
    std::array<std::uint32_t, 4> flags{};
    std::array<float, 4> color_mul{};
    std::array<float, 4> color_add{};
};
static_assert(sizeof(GpuTransform) == 160u, "must match the std430 Transform");
constexpr std::uint32_t kMaxHardwareTransforms = 8192u;
// Fragment push constants overlap the vertex range (0..95, which holds the
// hardware-transform control at 80), so their pushes name both stages.
constexpr VkShaderStageFlags kFragmentPushStages =
    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

struct Texture {
    std::uint64_t signature{};
    std::uint64_t checked_frame{UINT64_MAX};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t levels{1u};
    std::uint64_t bytes{};
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
    VkDescriptorSet descriptor{VK_NULL_HANDLE};
    // Where `memory` came from: a range of s.texture_blocks[memory_block], or
    // (UINT32_MAX) a dedicated allocation of its own.
    std::uint32_t memory_block{UINT32_MAX};
    VkDeviceSize memory_offset{};
    VkDeviceSize memory_size{};
    Buffer staging{};          // own staging buffer, when the ring was full
    VkBuffer staging_source{VK_NULL_HANDLE};
    VkDeviceSize staging_offset{};
    bool pending{};
    // Its upload has been recorded into a submitted frame; the staging buffer
    // can go once that frame's fence has signalled.
    bool recorded{};
};

// One texture upload recorded into a frame (see record_texture_uploads).
struct TextureUploadJob {
    VkImage image{VK_NULL_HANDLE};
    VkBuffer staging{VK_NULL_HANDLE};
    VkDeviceSize offset{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t levels{1u};   // mip levels, packed one after another in staging
};

// Draw counters gathered while recording, merged into the report on the game
// thread (the render thread never writes the report).
struct FrameRecordStats {
    std::uint64_t missing_texture{}, fogged{}, depth_tested{}, depth_writing{};
};

// Everything the render thread needs to record, submit and present one frame.
struct FrameJob {
    std::uint64_t vblank{};
    bool presents{};
    std::uint32_t slot{};
    // The frame's batches, moved over whole; the passes point into them.
    std::vector<DrawBatch> batches;
    std::vector<DrawBatch *> world_batches;
    std::vector<DrawBatch *> display_batches;
    std::vector<TextureUploadJob> uploads;
    FrameRecordStats stats{};
};

// Whether frames go through the swapchain; read by the host on the game thread
// while the render thread may be rebuilding it.
std::atomic<bool> g_swapchain_active{false};

// Render thread: records, submits and presents frame N while the game thread
// emulates frame N+1 (see ge_gpu_backend_finish_color_frame). Kept outside
// VulkanPreview, which destroy_backend resets by assignment.
struct RenderWorker {
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool pending{};
    bool busy{};
    bool stop{};
    FrameJob job;
    FrameRecordStats stats{};   // finished jobs', merged when they are waited for
};
RenderWorker &render_worker() {
    static RenderWorker worker;
    return worker;
}

struct VulkanPreview {
    GeGpuBackendReport report{};
    bool enabled{};
    bool authoritative{};
    bool software_menu_active{};
    // A 3D (non-through, non-clear) draw has been seen since the last vblank.
    // Menus draw none; they also double-buffer between two surfaces every
    // vblank, one of which is the gameplay world target, so the address alone
    // cannot tell a menu frame from a gameplay one.
    bool frame_has_scene{};
    // A frame submitted but not yet collected. The CPU no longer waits for the
    // GPU right after submitting: it goes on emulating the next vblank while
    // the GPU draws, and collects the result at the start of the next frame.
    // The last frame drew into the displayed surface through the world target
    // (interface drawn into 0x88000, then composited). Menus that double-buffer
    // draw straight into a surface instead, and must not be treated as world.
    bool composited_last_frame{};
    bool frame_in_flight{};
    bool fence_waited{};
    bool in_flight_direct{};     // the frame in flight went to the swapchain
    std::uint64_t in_flight_vblank{};
    bool in_flight_presents{};   // false: a world-only frame, no readback
    unsigned consecutive_2d_frames{};
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue queue{VK_NULL_HANDLE};
    std::uint32_t queue_family{};
    VkCommandPool command_pool{VK_NULL_HANDLE};
    VkCommandBuffer command{VK_NULL_HANDLE};
    VkFence fence{VK_NULL_HANDLE};
    VkImage color{VK_NULL_HANDLE};
    VkDeviceMemory color_memory{VK_NULL_HANDLE};
    VkImageView color_view{VK_NULL_HANDLE};
    VkImage world_color{VK_NULL_HANDLE};
    VkDeviceMemory world_color_memory{VK_NULL_HANDLE};
    VkImageView world_color_view{VK_NULL_HANDLE};
    VkFramebuffer world_framebuffer{VK_NULL_HANDLE};
    VkDescriptorSet world_descriptor{VK_NULL_HANDLE};
    std::uint32_t world_framebuffer_address{};
    VkImage depth{VK_NULL_HANDLE};
    VkDeviceMemory depth_memory{VK_NULL_HANDLE};
    VkImageView depth_view{VK_NULL_HANDLE};
    VkRenderPass render_pass{VK_NULL_HANDLE};
    VkFramebuffer framebuffer{VK_NULL_HANDLE};
    VkShaderModule vertex_shader{VK_NULL_HANDLE};
    VkShaderModule fragment_shader{VK_NULL_HANDLE};
    VkShaderModule textured_shader{VK_NULL_HANDLE};
    VkDescriptorSetLayout descriptor_layout{VK_NULL_HANDLE};
    VkDescriptorPool descriptor_pool{VK_NULL_HANDLE};
    VkSampler sampler{VK_NULL_HANDLE};
    // Per-texture sampling state, indexed by texture_sampler_index(): the PSP
    // chooses filtering and wrap/clamp per texture, and a single NEAREST+REPEAT
    // sampler for everything is what made the ground render as hard blocks.
    std::array<VkSampler, 16> texture_samplers{};
    // Descriptor sets available for textures (the pool also holds the world
    // target's), and so the hard ceiling on cached textures. See create_pipeline.
    std::uint32_t texture_capacity{};
    // Physical sizes of the two targets. Coordinates stay in PSP space (480x272
    // display, 512x320 world) and are mapped onto these, so raising the internal
    // resolution renders more pixels rather than stretching the PSP image.
    std::uint32_t display_width{kWidth};
    std::uint32_t display_height{kHeight};
    std::uint32_t world_width{kWorldWidth};
    std::uint32_t world_height{kWorldHeight};
    VkSampler world_sampler{VK_NULL_HANDLE};
    VkPipelineLayout pipeline_layout{VK_NULL_HANDLE};
    // Five PSP blend variants, each with 34 depth/texture combinations.
    std::array<VkPipeline, 170> pipelines{};
    std::array<Buffer, 2> vertex_buffers{};
    // Texture uploads staged in a persistently mapped ring per frame slot,
    // instead of a buffer allocated, mapped and freed for every new texture
    // (hundreds per frame when driving into a new area).
    std::array<Buffer, 2> staging_rings{};
    VkDeviceSize staging_used{};
    std::array<Buffer, 2> index_buffers{};
    std::uint32_t frame_slot{};   // which pair this frame writes into
    Buffer transforms_gpu{};
    VkDescriptorSetLayout transform_layout{VK_NULL_HANDLE};
    VkDescriptorPool transform_pool{VK_NULL_HANDLE};
    VkDescriptorSet transform_set{VK_NULL_HANDLE};
    // Two readback buffers used in turn, so the frame on screen can be handed
    // to the window straight from the one the GPU is not writing: the CPU no
    // longer copies every frame into frame_rgba first.
    std::array<Buffer, 2> readbacks{};
    std::uint32_t readback_next{};
    std::uint32_t in_flight_readback{};
    const std::byte *frame_view{};
    MappedArray<GeGpuVertex> vertices;
    MappedArray<std::uint32_t> indices;
    std::vector<DrawBatch> batches;
    std::unordered_map<std::uint64_t, Texture> textures;
    std::uint64_t texture_bytes{};
    std::vector<std::byte> last_texture_rgba;
    std::size_t frame_bytes{};
    std::uint32_t display_framebuffer{};
    // Textures created since the last prepared frame, and the ones whose
    // uploads the frame in flight recorded (freed when it is collected).
    std::vector<std::uint64_t> pending_texture_keys;
    // Texture images live in large device-memory blocks carved up here, and
    // descriptor sets of evicted textures are reused: a vkAllocateMemory (a
    // kernel call) and a descriptor free per texture made streaming into a new
    // area cost tens of milliseconds in one frame.
    struct MemoryBlock {
        VkDeviceMemory memory{VK_NULL_HANDLE};
        VkDeviceSize size{};
        std::uint32_t type{};
        std::map<VkDeviceSize, VkDeviceSize> free;  // offset -> size
    };
    std::vector<MemoryBlock> texture_blocks;
    std::vector<VkDescriptorSet> free_descriptors;
    std::vector<std::uint64_t> in_flight_texture_keys;
    // Swapchain presentation to the app's window (SwapchainPresenter below).
    bool surface_supported{};
    bool swapchain_supported{};
    std::uint64_t window_generation{};
    ANativeWindow *surface_window{};
    VkSurfaceKHR surface{VK_NULL_HANDLE};
    VkSwapchainKHR swapchain{VK_NULL_HANDLE};
    bool swapchain_dirty{};
    VkFormat swapchain_format{VK_FORMAT_UNDEFINED};
    VkExtent2D swapchain_extent{};
    std::vector<VkImage> swapchain_images;
    std::vector<VkSemaphore> present_semaphores;     // one per image
    std::array<VkSemaphore, 4> acquire_semaphores{};
    std::uint32_t acquire_index{};
    std::uint64_t direct_presents{};
    // CPU frames (menus, loading screens) uploaded and scaled into the swapchain.
    Buffer upload{};
    VkImage upload_image{VK_NULL_HANDLE};
    VkDeviceMemory upload_image_memory{VK_NULL_HANDLE};
    std::uint32_t upload_width{};
    std::uint32_t upload_height{};
    VkCommandBuffer upload_command{VK_NULL_HANDLE};
    VkFence upload_fence{VK_NULL_HANDLE};
    bool upload_pending{};

    // Image options (Rendering.*), fixed for the life of the backend.
    // MSAA: both passes render into one multisampled colour image (and a
    // multisampled depth image) that resolves into color / world_color.
    VkSampleCountFlagBits samples{VK_SAMPLE_COUNT_1_BIT};
    VkImage msaa_color{VK_NULL_HANDLE};
    VkDeviceMemory msaa_color_memory{VK_NULL_HANDLE};
    VkImageView msaa_color_view{VK_NULL_HANDLE};
    float anisotropy{1.0f};   // 1: off
    float max_anisotropy{1.0f};
    TextureFilterMode texture_filter{TextureFilterMode::Auto};
    bool mipmaps{true};

    // Post-processing between the rendered frame and the swapchain (see
    // record_post_chain): FXAA, scaling to the panel (FSR 1 EASU or bilinear)
    // and RCAS sharpening. Off: the frame is blitted and the compositor scales.
    struct PostTarget {
        VkImage image{VK_NULL_HANDLE};
        VkDeviceMemory memory{VK_NULL_HANDLE};
        VkImageView view{VK_NULL_HANDLE};
        VkFramebuffer framebuffer{VK_NULL_HANDLE};
        VkDescriptorSet descriptor{VK_NULL_HANDLE};
        std::uint32_t width{}, height{};
    };
    bool post_enabled{};
    bool post_fxaa{};
    bool post_fsr{};
    float post_sharpness{};   // RCAS, linear; 0: no sharpening pass
    VkExtent2D post_output{};
    VkRenderPass post_pass{VK_NULL_HANDLE};          // RGBA8 intermediates
    VkRenderPass post_present_pass{VK_NULL_HANDLE};  // swapchain images
    VkFormat post_present_format{VK_FORMAT_UNDEFINED};
    VkDescriptorSetLayout post_layout{VK_NULL_HANDLE};
    VkDescriptorPool post_pool{VK_NULL_HANDLE};
    VkPipelineLayout post_pipeline_layout{VK_NULL_HANDLE};
    VkSampler post_sampler{VK_NULL_HANDLE};
    std::array<VkShaderModule, 5> post_shaders{};       // vertex, copy, fxaa, easu, rcas
    std::array<VkPipeline, 4> post_pipelines{};         // copy, fxaa, easu, rcas into post_pass
    std::array<VkPipeline, 4> post_present_pipelines{}; // the same into post_present_pass
    VkDescriptorSet color_descriptor{VK_NULL_HANDLE};   // the display target, sampled
    PostTarget post_fxaa_target{};
    PostTarget post_scaled_target{};
    std::vector<VkImageView> swapchain_views;
    std::vector<VkFramebuffer> swapchain_framebuffers;
};

VulkanPreview &state() {
    static VulkanPreview preview;
    return preview;
}

void log_error(const char *operation, VkResult result) {
    __android_log_print(ANDROID_LOG_ERROR, "VCSVulkan", "%s failed: %d",
                        operation, static_cast<int>(result));
}

std::uint32_t blend_variant(const GeGpuDrawDescriptor &draw) noexcept {
    if (!draw.blend_enabled || draw.clear_mode) return 0u;
    const std::uint32_t eq = draw.blend_equation & 7u;
    const std::uint32_t src = draw.blend_source_factor & 0xFu;
    const std::uint32_t dst = draw.blend_dest_factor & 0xFu;
    if (eq == 0u && src == 2u && dst == 3u) return 1u;
    if (eq == 0u && src == 10u && dst == 10u) {
        const std::uint32_t fs = draw.blend_fix_source & 0x00FFFFFFu;
        const std::uint32_t fd = draw.blend_fix_dest & 0x00FFFFFFu;
        if (fs == 0x00FFFFFFu && fd == 0u) return 0u;
        if (fs == 0x00FFFFFFu && fd == 0x00FFFFFFu) return 2u;
        bool complements = true;
        for (std::uint32_t shift = 0u; shift < 24u; shift += 8u)
            complements &= (((fs >> shift) & 0xFFu) + ((fd >> shift) & 0xFFu)) == 0xFFu;
        if (complements) return 3u;
    }
    if (eq == 0u && src == 2u && dst == 10u &&
        (draw.blend_fix_dest & 0x00FFFFFFu) == 0x00FFFFFFu) return 4u;
    return 0u;
}

std::uint32_t memory_type(VkPhysicalDevice physical, std::uint32_t bits,
                          VkMemoryPropertyFlags required) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    for (std::uint32_t index = 0u; index < properties.memoryTypeCount; ++index) {
        if ((bits & (1u << index)) != 0u &&
            (properties.memoryTypes[index].propertyFlags & required) == required)
            return index;
    }
    return UINT32_MAX;
}

void attach_frame_buffers(VulkanPreview &s) noexcept {
    s.staging_used = 0u;
    s.vertices.base = static_cast<GeGpuVertex *>(s.vertex_buffers[s.frame_slot].mapped);
    s.vertices.capacity = static_cast<std::size_t>(kVertexCapacity / sizeof(GeGpuVertex));
    s.vertices.count = 0u;
    s.indices.base = static_cast<std::uint32_t *>(s.index_buffers[s.frame_slot].mapped);
    s.indices.capacity = static_cast<std::size_t>(kIndexCapacity / sizeof(std::uint32_t));
    s.indices.count = 0u;
}

void destroy_buffer(VulkanPreview &s, Buffer &buffer) {
    if (buffer.mapped != nullptr) vkUnmapMemory(s.device, buffer.memory);
    if (buffer.handle != VK_NULL_HANDLE) vkDestroyBuffer(s.device, buffer.handle, nullptr);
    if (buffer.memory != VK_NULL_HANDLE) vkFreeMemory(s.device, buffer.memory, nullptr);
    buffer = {};
}

constexpr VkDeviceSize kTextureBlockSize = 16u * 1024u * 1024u;

bool allocate_texture_memory(VulkanPreview &s, const VkMemoryRequirements &requirements,
                             std::uint32_t type, Texture &texture) {
    const VkDeviceSize alignment = std::max<VkDeviceSize>(requirements.alignment, 1u);
    const auto take = [&](std::uint32_t index) {
        VulkanPreview::MemoryBlock &block = s.texture_blocks[index];
        for (auto it = block.free.begin(); it != block.free.end(); ++it) {
            const VkDeviceSize start = it->first, size = it->second;
            const VkDeviceSize aligned = (start + alignment - 1u) / alignment * alignment;
            if (aligned + requirements.size > start + size) continue;
            const VkDeviceSize end = aligned + requirements.size;
            block.free.erase(it);
            if (aligned > start) block.free.emplace(start, aligned - start);
            if (end < start + size) block.free.emplace(end, start + size - end);
            texture.memory = block.memory;
            texture.memory_block = index;
            texture.memory_offset = aligned;
            texture.memory_size = requirements.size;
            return true;
        }
        return false;
    };
    for (std::uint32_t index = 0u; index < s.texture_blocks.size(); ++index)
        if (s.texture_blocks[index].type == type && take(index)) return true;
    VulkanPreview::MemoryBlock block{};
    block.size = std::max(kTextureBlockSize, (requirements.size + 0xFFFFFu) & ~VkDeviceSize{0xFFFFFu});
    block.type = type;
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = block.size;
    allocation.memoryTypeIndex = type;
    if (vkAllocateMemory(s.device, &allocation, nullptr, &block.memory) != VK_SUCCESS) return false;
    block.free.emplace(0u, block.size);
    s.texture_blocks.push_back(std::move(block));
    return take(static_cast<std::uint32_t>(s.texture_blocks.size() - 1u));
}

void free_texture_memory(VulkanPreview &s, Texture &texture) {
    if (texture.memory == VK_NULL_HANDLE) return;
    if (texture.memory_block >= s.texture_blocks.size()) {
        vkFreeMemory(s.device, texture.memory, nullptr);
        return;
    }
    auto &free = s.texture_blocks[texture.memory_block].free;
    VkDeviceSize start = texture.memory_offset, size = texture.memory_size;
    auto next = free.lower_bound(start);
    if (next != free.begin()) {
        auto previous = std::prev(next);
        if (previous->first + previous->second == start) {
            start = previous->first;
            size += previous->second;
            free.erase(previous);
        }
    }
    next = free.lower_bound(start);
    if (next != free.end() && start + size == next->first) {
        size += next->second;
        free.erase(next);
    }
    free.emplace(start, size);
}

void destroy_texture(VulkanPreview &s, Texture &texture) {
    destroy_buffer(s, texture.staging);
    // The set goes back for reuse; callers have waited for any frame that used it.
    if (texture.descriptor != VK_NULL_HANDLE && s.descriptor_pool != VK_NULL_HANDLE)
        s.free_descriptors.push_back(texture.descriptor);
    if (texture.view != VK_NULL_HANDLE) vkDestroyImageView(s.device, texture.view, nullptr);
    if (texture.image != VK_NULL_HANDLE) vkDestroyImage(s.device, texture.image, nullptr);
    free_texture_memory(s, texture);
    texture = {};
}

std::uint64_t hash_mix(std::uint64_t hash, std::uint64_t value) noexcept {
    hash ^= value + 0x9E3779B97F4A7C15ull + (hash << 6u) + (hash >> 2u);
    return hash;
}

std::uint64_t texture_key(const GeGpuDrawDescriptor &draw) noexcept {
    if (draw.texture_cache_key_hint != 0u) return draw.texture_cache_key_hint;
    std::uint64_t key = 0xCBF29CE484222325ull;
    const std::uint32_t levels = draw.texture_mipmap_enabled
        ? std::min<std::uint32_t>(8u, draw.texture_max_level + 1u) : 1u;
    key = hash_mix(key, levels);
    for (std::uint32_t level = 0u; level < levels; ++level) {
        key = hash_mix(key, draw.texture_level_addresses[level] != 0u
            ? draw.texture_level_addresses[level] : draw.texture_address);
        key = hash_mix(key, draw.texture_level_buffer_widths[level] != 0u
            ? draw.texture_level_buffer_widths[level] : draw.texture_buffer_width);
        key = hash_mix(key, draw.texture_level_widths[level] != 0u
            ? draw.texture_level_widths[level] : draw.texture_width);
        key = hash_mix(key, draw.texture_level_heights[level] != 0u
            ? draw.texture_level_heights[level] : draw.texture_height);
    }
    for (std::uint64_t value : {
             static_cast<std::uint64_t>(draw.texture_format),
             static_cast<std::uint64_t>(draw.clut_address),
             static_cast<std::uint64_t>(draw.clut_format),
             static_cast<std::uint64_t>(draw.clut_shift),
             static_cast<std::uint64_t>(draw.clut_mask),
             static_cast<std::uint64_t>(draw.clut_start),
             static_cast<std::uint64_t>(draw.clut_checksum),
             static_cast<std::uint64_t>(draw.texture_swizzled),
             static_cast<std::uint64_t>(draw.texture_min_linear),
             static_cast<std::uint64_t>(draw.texture_mag_linear),
             static_cast<std::uint64_t>(draw.texture_mipmap_enabled),
             static_cast<std::uint64_t>(draw.texture_mipmap_linear),
             static_cast<std::uint64_t>(draw.texture_max_level),
             static_cast<std::uint64_t>(draw.texture_level_mode),
             static_cast<std::uint64_t>(static_cast<std::uint32_t>(draw.texture_level_offset16)),
             static_cast<std::uint64_t>(draw.texture_selected_level),
             static_cast<std::uint64_t>(draw.texture_clamp_u),
             static_cast<std::uint64_t>(draw.texture_clamp_v)})
        key = hash_mix(key, value);
    return key;
}

bool create_buffer(VulkanPreview &s, VkDeviceSize bytes, VkBufferUsageFlags usage,
                   Buffer &buffer, VkMemoryPropertyFlags prefer = 0u);

// The descriptor set through which every draw's vertex shader reads the
// hardware-transform constants (set 1).
bool create_transform_set(VulkanPreview &s) {
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = 1u;
    pool.poolSizeCount = 1u;
    pool.pPoolSizes = &size;
    if (vkCreateDescriptorPool(s.device, &pool, nullptr, &s.transform_pool) != VK_SUCCESS)
        return false;
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = s.transform_pool;
    allocate.descriptorSetCount = 1u;
    allocate.pSetLayouts = &s.transform_layout;
    if (vkAllocateDescriptorSets(s.device, &allocate, &s.transform_set) != VK_SUCCESS)
        return false;
    VkDescriptorBufferInfo info{s.transforms_gpu.handle, 0u, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = s.transform_set;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &info;
    vkUpdateDescriptorSets(s.device, 1u, &write, 0u, nullptr);
    return true;
}

// `prefer` asks for extra memory properties when the device has them. Readback
// wants HOST_CACHED: on Adreno the default HOST_COHERENT memory is uncached, and
// reading a 1440x816 frame out of it took ~3 ms of the game thread per frame.
bool create_buffer(VulkanPreview &s, VkDeviceSize bytes, VkBufferUsageFlags usage,
                   Buffer &buffer, VkMemoryPropertyFlags prefer) {
    VkBufferCreateInfo description{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    description.size = bytes;
    description.usage = usage;
    description.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(s.device, &description, nullptr, &buffer.handle) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(s.device, buffer.handle, &requirements);
    std::uint32_t type = UINT32_MAX;
    if (prefer != 0u) {
        type = memory_type(s.physical, requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | prefer);
        if (type == UINT32_MAX)
            type = memory_type(s.physical, requirements.memoryTypeBits,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | prefer);
    }
    if (type == UINT32_MAX)
        type = memory_type(s.physical, requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX) return false;
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(s.physical, &properties);
    buffer.coherent = (properties.memoryTypes[type].propertyFlags &
                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0u;
    buffer.size = bytes;
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    if (vkAllocateMemory(s.device, &allocation, nullptr, &buffer.memory) != VK_SUCCESS) return false;
    if (vkBindBufferMemory(s.device, buffer.handle, buffer.memory, 0u) != VK_SUCCESS) return false;
    return vkMapMemory(s.device, buffer.memory, 0u, bytes, 0u, &buffer.mapped) == VK_SUCCESS;
}

void destroy_swapchain(VulkanPreview &s, bool with_surface);
void destroy_upload_resources(VulkanPreview &s);
void destroy_post_resources(VulkanPreview &s);
void stop_render_thread();
void stop_decode_thread();

void destroy_backend(VulkanPreview &s) {
    stop_decode_thread();
    stop_render_thread();
    if (s.device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(s.device);
        destroy_swapchain(s, true);
        destroy_post_resources(s);
        destroy_upload_resources(s);
        for (Buffer &buffer : s.vertex_buffers) destroy_buffer(s, buffer);
        for (Buffer &buffer : s.staging_rings) destroy_buffer(s, buffer);
        for (Buffer &buffer : s.index_buffers) destroy_buffer(s, buffer);
        s.vertices = {};
        s.indices = {};
        destroy_buffer(s, s.transforms_gpu);
        for (Buffer &readback : s.readbacks) destroy_buffer(s, readback);
        if (s.transform_pool != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(s.device, s.transform_pool, nullptr);
        if (s.transform_layout != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(s.device, s.transform_layout, nullptr);
        for (auto &[key, texture] : s.textures) destroy_texture(s, texture);
        for (VulkanPreview::MemoryBlock &block : s.texture_blocks)
            if (block.memory != VK_NULL_HANDLE) vkFreeMemory(s.device, block.memory, nullptr);
        s.texture_blocks.clear();
        s.free_descriptors.clear();  // freed with the descriptor pool
        for (VkPipeline pipeline : s.pipelines)
            if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(s.device, pipeline, nullptr);
        if (s.pipeline_layout != VK_NULL_HANDLE)
            vkDestroyPipelineLayout(s.device, s.pipeline_layout, nullptr);
        if (s.vertex_shader != VK_NULL_HANDLE)
            vkDestroyShaderModule(s.device, s.vertex_shader, nullptr);
        if (s.fragment_shader != VK_NULL_HANDLE)
            vkDestroyShaderModule(s.device, s.fragment_shader, nullptr);
        if (s.textured_shader != VK_NULL_HANDLE)
            vkDestroyShaderModule(s.device, s.textured_shader, nullptr);
    if (s.world_sampler != VK_NULL_HANDLE)
        vkDestroySampler(s.device, s.world_sampler, nullptr);
    if (s.sampler != VK_NULL_HANDLE) vkDestroySampler(s.device, s.sampler, nullptr);
    for (VkSampler sampler : s.texture_samplers)
        if (sampler != VK_NULL_HANDLE) vkDestroySampler(s.device, sampler, nullptr);
        if (s.descriptor_pool != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(s.device, s.descriptor_pool, nullptr);
        if (s.descriptor_layout != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(s.device, s.descriptor_layout, nullptr);
        if (s.framebuffer != VK_NULL_HANDLE)
            vkDestroyFramebuffer(s.device, s.framebuffer, nullptr);
        if (s.world_framebuffer != VK_NULL_HANDLE)
            vkDestroyFramebuffer(s.device, s.world_framebuffer, nullptr);
        if (s.render_pass != VK_NULL_HANDLE)
            vkDestroyRenderPass(s.device, s.render_pass, nullptr);
        if (s.color_view != VK_NULL_HANDLE)
            vkDestroyImageView(s.device, s.color_view, nullptr);
        if (s.world_color_view != VK_NULL_HANDLE)
            vkDestroyImageView(s.device, s.world_color_view, nullptr);
        if (s.depth_view != VK_NULL_HANDLE)
            vkDestroyImageView(s.device, s.depth_view, nullptr);
        if (s.msaa_color_view != VK_NULL_HANDLE)
            vkDestroyImageView(s.device, s.msaa_color_view, nullptr);
        if (s.msaa_color != VK_NULL_HANDLE) vkDestroyImage(s.device, s.msaa_color, nullptr);
        if (s.msaa_color_memory != VK_NULL_HANDLE)
            vkFreeMemory(s.device, s.msaa_color_memory, nullptr);
        if (s.color != VK_NULL_HANDLE) vkDestroyImage(s.device, s.color, nullptr);
        if (s.world_color != VK_NULL_HANDLE) vkDestroyImage(s.device, s.world_color, nullptr);
        if (s.depth != VK_NULL_HANDLE) vkDestroyImage(s.device, s.depth, nullptr);
        if (s.color_memory != VK_NULL_HANDLE)
            vkFreeMemory(s.device, s.color_memory, nullptr);
        if (s.world_color_memory != VK_NULL_HANDLE)
            vkFreeMemory(s.device, s.world_color_memory, nullptr);
        if (s.depth_memory != VK_NULL_HANDLE)
            vkFreeMemory(s.device, s.depth_memory, nullptr);
        if (s.fence != VK_NULL_HANDLE) vkDestroyFence(s.device, s.fence, nullptr);
        if (s.command_pool != VK_NULL_HANDLE)
            vkDestroyCommandPool(s.device, s.command_pool, nullptr);
        vkDestroyDevice(s.device, nullptr);
    }
    if (s.instance != VK_NULL_HANDLE) vkDestroyInstance(s.instance, nullptr);
    s = {};
}

bool create_color_image(VulkanPreview &s, VkImage &handle,
                        VkDeviceMemory &memory, VkImageView &image_view,
                        VkImageUsageFlags extra_usage,
                        std::uint32_t width = kWidth, std::uint32_t height = kHeight) {
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {width, height, 1u};
    image.mipLevels = 1u;
    image.arrayLayers = 1u;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                  extra_usage;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s.device, &image, nullptr, &handle) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(s.device, handle, &requirements);
    const std::uint32_t type = memory_type(s.physical, requirements.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    if (vkAllocateMemory(s.device, &allocation, nullptr, &memory) != VK_SUCCESS) return false;
    if (vkBindImageMemory(s.device, handle, memory, 0u) != VK_SUCCESS) return false;

    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = handle;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = image.format;
    view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view.subresourceRange.levelCount = 1u;
    view.subresourceRange.layerCount = 1u;
    return vkCreateImageView(s.device, &view, nullptr, &image_view) == VK_SUCCESS;
}

bool create_depth_image(VulkanPreview &s) {
    VkFormatProperties format{};
    vkGetPhysicalDeviceFormatProperties(s.physical, VK_FORMAT_D16_UNORM, &format);
    if ((format.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0u)
        return false;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_D16_UNORM;
    // Shared by both passes, so sized for the larger world one; an attachment
    // may be bigger than the framebuffer that uses it.
    image.extent = {std::max(s.world_width, s.display_width),
                    std::max(s.world_height, s.display_height), 1u};
    image.mipLevels = 1u;
    image.arrayLayers = 1u;
    image.samples = s.samples;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    // Depth never leaves the render pass (stored DONT_CARE): on a tiler it
    // can live in tile memory alone, which matters most for MSAA.
    image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s.device, &image, nullptr, &s.depth) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(s.device, s.depth, &requirements);
    std::uint32_t type = memory_type(s.physical, requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
    if (type == UINT32_MAX)
        type = memory_type(s.physical, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    if (vkAllocateMemory(s.device, &allocation, nullptr, &s.depth_memory) != VK_SUCCESS ||
        vkBindImageMemory(s.device, s.depth, s.depth_memory, 0u) != VK_SUCCESS) return false;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = s.depth;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = VK_FORMAT_D16_UNORM;
    view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    view.subresourceRange.levelCount = 1u;
    view.subresourceRange.layerCount = 1u;
    return vkCreateImageView(s.device, &view, nullptr, &s.depth_view) == VK_SUCCESS;
}

// The multisampled colour target both passes draw into, resolved at the end of
// each pass into world_color / color. Sized for the larger pass; transient.
bool create_msaa_color_image(VulkanPreview &s) {
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {std::max(s.world_width, s.display_width),
                    std::max(s.world_height, s.display_height), 1u};
    image.mipLevels = 1u;
    image.arrayLayers = 1u;
    image.samples = s.samples;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s.device, &image, nullptr, &s.msaa_color) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(s.device, s.msaa_color, &requirements);
    std::uint32_t type = memory_type(s.physical, requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
    if (type == UINT32_MAX)
        type = memory_type(s.physical, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    if (vkAllocateMemory(s.device, &allocation, nullptr, &s.msaa_color_memory) != VK_SUCCESS ||
        vkBindImageMemory(s.device, s.msaa_color, s.msaa_color_memory, 0u) != VK_SUCCESS) return false;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = s.msaa_color;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = image.format;
    view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view.subresourceRange.levelCount = 1u;
    view.subresourceRange.layerCount = 1u;
    return vkCreateImageView(s.device, &view, nullptr, &s.msaa_color_view) == VK_SUCCESS;
}

// The scene render pass (with MSAA resolve when on) and the world and display
// framebuffers. Rebuilt with the pipelines when MSAA changes.
bool create_scene_pass(VulkanPreview &s) {
    const bool msaa = s.samples != VK_SAMPLE_COUNT_1_BIT;
    VkAttachmentDescription attachment{};
    attachment.format = VK_FORMAT_R8G8B8A8_UNORM;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentDescription depth_attachment{};
    depth_attachment.format = VK_FORMAT_D16_UNORM;
    depth_attachment.samples = s.samples;
    depth_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth_attachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    depth_attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth_attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    depth_attachment.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    // With MSAA, attachment 0 is the multisampled image (never stored) and the
    // single-sample target the rest of the frame reads becomes the resolve
    // attachment 2, with the layout it had as attachment 0.
    VkAttachmentDescription resolve_attachment = attachment;
    if (msaa) {
        attachment.samples = s.samples;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        resolve_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
    const std::array<VkAttachmentDescription, 3> attachments{attachment, depth_attachment, resolve_attachment};
    VkAttachmentReference color_reference{0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depth_reference{1u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkAttachmentReference resolve_reference{2u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1u;
    subpass.pColorAttachments = &color_reference;
    subpass.pResolveAttachments = msaa ? &resolve_reference : nullptr;
    subpass.pDepthStencilAttachment = &depth_reference;
    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0u;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dependency.dstStageMask = dependency.srcStageMask;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    pass.attachmentCount = msaa ? 3u : 2u;
    pass.pAttachments = attachments.data();
    pass.subpassCount = 1u;
    pass.pSubpasses = &subpass;
    pass.dependencyCount = 1u;
    pass.pDependencies = &dependency;
    if (vkCreateRenderPass(s.device, &pass, nullptr, &s.render_pass) != VK_SUCCESS) return false;

    VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass = s.render_pass;
    const std::array<VkImageView, 3> views = msaa
        ? std::array<VkImageView, 3>{s.msaa_color_view, s.depth_view, s.color_view}
        : std::array<VkImageView, 3>{s.color_view, s.depth_view, VK_NULL_HANDLE};
    framebuffer.attachmentCount = pass.attachmentCount;
    framebuffer.pAttachments = views.data();
    framebuffer.width = s.display_width;
    framebuffer.height = s.display_height;
    framebuffer.layers = 1u;
    if (vkCreateFramebuffer(s.device, &framebuffer, nullptr, &s.framebuffer) != VK_SUCCESS) return false;
    const std::array<VkImageView, 3> world_views = msaa
        ? std::array<VkImageView, 3>{s.msaa_color_view, s.depth_view, s.world_color_view}
        : std::array<VkImageView, 3>{s.world_color_view, s.depth_view, VK_NULL_HANDLE};
    framebuffer.pAttachments = world_views.data();
    framebuffer.width = s.world_width;
    framebuffer.height = s.world_height;
    return vkCreateFramebuffer(s.device, &framebuffer, nullptr, &s.world_framebuffer) == VK_SUCCESS;
}

bool create_scene_pipelines(VulkanPreview &s);

bool create_pipeline(VulkanPreview &s) {
    if (!create_scene_pass(s)) return false;
    const auto make_shader = [&](const std::uint32_t *words, std::size_t bytes,
                                 VkShaderModule &output) {
        VkShaderModuleCreateInfo description{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        description.codeSize = bytes;
        description.pCode = words;
        return vkCreateShaderModule(s.device, &description, nullptr, &output) == VK_SUCCESS;
    };
    if (!make_shader(vulkan_shaders::vertex, sizeof(vulkan_shaders::vertex), s.vertex_shader) ||
        !make_shader(vulkan_shaders::fragment, sizeof(vulkan_shaders::fragment), s.fragment_shader) ||
        !make_shader(vulkan_shaders::textured_fragment,
                     sizeof(vulkan_shaders::textured_fragment), s.textured_shader))
        return false;

    VkDescriptorSetLayoutBinding texture_binding{};
    texture_binding.binding = 0u;
    texture_binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    texture_binding.descriptorCount = 1u;
    texture_binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo descriptor_layout{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    descriptor_layout.bindingCount = 1u;
    descriptor_layout.pBindings = &texture_binding;
    if (vkCreateDescriptorSetLayout(s.device, &descriptor_layout, nullptr,
                                    &s.descriptor_layout) != VK_SUCCESS) return false;
    // One descriptor set per cached texture. This was a fixed 1024, below the
    // texture cache's own limit, so once a city scene held that many textures
    // every new one failed to allocate its set and its draws - the HUD text
    // among them - lost their texture. Sized from the cache limit now, which
    // is itself capped by how many separate allocations the driver allows
    // (each texture owns its image memory).
    VkPhysicalDeviceProperties device_properties{};
    vkGetPhysicalDeviceProperties(s.physical, &device_properties);
    const std::uint32_t allocation_budget =
        device_properties.limits.maxMemoryAllocationCount > 256u
            ? device_properties.limits.maxMemoryAllocationCount - 256u : 256u;
    s.texture_capacity = std::max<std::uint32_t>(256u, std::min<std::uint32_t>(
        vcs_configuration().rendering.texture_cache_entries, std::min(allocation_budget, 8192u)));
    const std::uint32_t pool_sets = s.texture_capacity + 16u;
    VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, pool_sets};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool.maxSets = pool_sets;
    pool.poolSizeCount = 1u;
    pool.pPoolSizes = &pool_size;
    if (vkCreateDescriptorPool(s.device, &pool, nullptr, &s.descriptor_pool) != VK_SUCCESS)
        return false;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = VK_FILTER_NEAREST;
    sampler.minFilter = VK_FILTER_NEAREST;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampler.maxLod = 0.0f;
    if (vkCreateSampler(s.device, &sampler, nullptr, &s.sampler) != VK_SUCCESS) return false;
    // The composition quads can address outside the 480x272 visible part of
    // the PSP framebuffer. Repeating the GPU image duplicated the scene at
    // the sides and bottom of the screen.
    sampler.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(s.device, &sampler, nullptr, &s.world_sampler) != VK_SUCCESS)
        return false;
    VkDescriptorSetAllocateInfo world_set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    world_set.descriptorPool = s.descriptor_pool;
    world_set.descriptorSetCount = 1u;
    world_set.pSetLayouts = &s.descriptor_layout;
    if (vkAllocateDescriptorSets(s.device, &world_set, &s.world_descriptor) != VK_SUCCESS)
        return false;
    VkDescriptorImageInfo world_image_info{s.world_sampler, s.world_color_view,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet world_write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    world_write.dstSet = s.world_descriptor;
    world_write.descriptorCount = 1u;
    world_write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    world_write.pImageInfo = &world_image_info;
    vkUpdateDescriptorSets(s.device, 1u, &world_write, 0u, nullptr);

    VkDescriptorSetLayoutBinding transform_binding{};
    transform_binding.binding = 0u;
    transform_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    transform_binding.descriptorCount = 1u;
    transform_binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    VkDescriptorSetLayoutCreateInfo transform_layout{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    transform_layout.bindingCount = 1u;
    transform_layout.pBindings = &transform_binding;
    if (vkCreateDescriptorSetLayout(s.device, &transform_layout, nullptr,
                                    &s.transform_layout) != VK_SUCCESS) return false;

    // Vertex: scale at 0 and the hardware-transform control at 80. Two ranges
    // may not share a stage, so the vertex range spans the fragment one.
    std::array<VkPushConstantRange, 2> push{};
    push[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    push[0].size = 24u * sizeof(float);
    push[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    push[1].offset = 4u * sizeof(float);
    push[1].size = 16u * sizeof(float);
    const std::array<VkDescriptorSetLayout, 2> set_layouts{s.descriptor_layout, s.transform_layout};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = static_cast<std::uint32_t>(set_layouts.size());
    layout.pSetLayouts = set_layouts.data();
    layout.pushConstantRangeCount = static_cast<std::uint32_t>(push.size());
    layout.pPushConstantRanges = push.data();
    if (vkCreatePipelineLayout(s.device, &layout, nullptr, &s.pipeline_layout) != VK_SUCCESS)
        return false;
    return create_scene_pipelines(s);
}

// The 170 draw pipelines (5 blend variants x 34 depth/texture states).
bool create_scene_pipelines(VulkanPreview &s) {
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    for (std::size_t index = 0u; index < stages.size(); ++index) {
        stages[index].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[index].stage = index == 0u ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[index].module = index == 0u ? s.vertex_shader : s.fragment_shader;
        stages[index].pName = "main";
    }
    VkVertexInputBindingDescription binding{0u, sizeof(GeGpuVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    std::array<VkVertexInputAttributeDescription, 5> attributes{};
    attributes[0] = {0u, 0u, VK_FORMAT_R32G32B32A32_SFLOAT,
                     static_cast<std::uint32_t>(offsetof(GeGpuVertex, x))};
    attributes[1] = {1u, 0u, VK_FORMAT_R8G8B8A8_UNORM,
                     static_cast<std::uint32_t>(offsetof(GeGpuVertex, rgba))};
    attributes[2] = {2u, 0u, VK_FORMAT_R32G32_SFLOAT,
                     static_cast<std::uint32_t>(offsetof(GeGpuVertex, u))};
    attributes[3] = {3u, 0u, VK_FORMAT_R32_SFLOAT,
                     static_cast<std::uint32_t>(offsetof(GeGpuVertex, q))};
    attributes[4] = {4u, 0u, VK_FORMAT_R32_SFLOAT,
                     static_cast<std::uint32_t>(offsetof(GeGpuVertex, fog_factor))};
    VkPipelineVertexInputStateCreateInfo vertex_input{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = 1u;
    vertex_input.pVertexBindingDescriptions = &binding;
    vertex_input.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes.size());
    vertex_input.pVertexAttributeDescriptions = attributes.data();
    VkPipelineInputAssemblyStateCreateInfo assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport viewport{0.0f, 0.0f, static_cast<float>(kWidth),
                        static_cast<float>(kHeight), 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, {kWidth, kHeight}};
    VkPipelineViewportStateCreateInfo viewport_state{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport_state.viewportCount = 1u;
    viewport_state.pViewports = &viewport;
    viewport_state.scissorCount = 1u;
    viewport_state.pScissors = &scissor;
    VkPipelineRasterizationStateCreateInfo raster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = s.samples;
    VkPipelineColorBlendAttachmentState blend_attachment{};
    blend_attachment.blendEnable = VK_TRUE;
    blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend_attachment.colorBlendOp = VK_BLEND_OP_ADD;
    blend_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend_attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    blend_attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blending{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = 1u;
    blending.pAttachments = &blend_attachment;
    const std::array<VkDynamicState, 3> dynamic_states{
        VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_VIEWPORT};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size());
    dynamic.pDynamicStates = dynamic_states.data();
    VkGraphicsPipelineCreateInfo description{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    description.stageCount = static_cast<std::uint32_t>(stages.size());
    description.pStages = stages.data();
    description.pVertexInputState = &vertex_input;
    description.pInputAssemblyState = &assembly;
    description.pViewportState = &viewport_state;
    description.pRasterizationState = &raster;
    description.pMultisampleState = &multisample;
    description.pColorBlendState = &blending;
    description.pDynamicState = &dynamic;
    description.layout = s.pipeline_layout;
    description.renderPass = s.render_pass;
    VkPipelineDepthStencilStateCreateInfo depth_state{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    description.pDepthStencilState = &depth_state;
    constexpr std::array<VkCompareOp, 8> compare{
        VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL,
        VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL,
        VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL};
    for (std::uint32_t index = 0u; index < s.pipelines.size(); ++index) {
        const std::uint32_t base = index % 34u;
        const std::uint32_t blend = index / 34u;
        const bool depth_enabled = base >= 2u;
        const std::uint32_t state = depth_enabled ? base - 2u : 0u;
        const bool textured = (base & 1u) != 0u;
        blend_attachment.blendEnable = blend != 0u ? VK_TRUE : VK_FALSE;
        blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        blend_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        switch (blend) {
        case 1u:
            blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            break;
        case 2u:
            blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
            blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            break;
        case 3u:
            blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
            blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
            break;
        case 4u:
            blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
            blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            break;
        default: break;
        }
        depth_state.depthTestEnable = depth_enabled ? VK_TRUE : VK_FALSE;
        depth_state.depthWriteEnable = depth_enabled && ((state >> 1u) & 1u) != 0u
            ? VK_TRUE : VK_FALSE;
        depth_state.depthCompareOp = depth_enabled ? compare[state >> 2u] : VK_COMPARE_OP_ALWAYS;
        stages[1].module = textured ? s.textured_shader : s.fragment_shader;
        if (vkCreateGraphicsPipelines(s.device, VK_NULL_HANDLE, 1u, &description,
                                      nullptr, &s.pipelines[index]) != VK_SUCCESS) return false;
        if (depth_enabled) ++s.report.depth_pipeline_variants_created;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Post-processing, after PPSSPP's image options. Between the rendered frame
// (s.color, the internal resolution) and the swapchain, up to three
// fullscreen passes: FXAA at the internal resolution, scaling to the panel
// (FSR 1 EASU or bilinear), and FSR 1 RCAS sharpening at the panel's
// resolution. The swapchain then has the panel's size; with every option off
// it keeps the frame's own size and the compositor scales it, as before.

enum PostShader : std::uint32_t { kPostCopy = 0u, kPostFxaa = 1u, kPostEasu = 2u, kPostRcas = 3u };

struct PostPush {
    std::array<float, 4> source{};   // width, height, 1/width, 1/height
    std::array<float, 4> target{};   // width, height, RCAS sharpness, unused
};

bool create_post_render_pass(VulkanPreview &s, VkFormat format, bool present, VkRenderPass &out) {
    VkAttachmentDescription attachment{};
    attachment.format = format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;   // every pixel is written
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = present ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                                     : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkAttachmentReference reference{0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1u;
    subpass.pColorAttachments = &reference;
    std::array<VkSubpassDependency, 2> dependencies{};
    // In: after earlier reads of this image and, for the swapchain, after the
    // acquire semaphore (waited at colour output).
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0u;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    // Out: the next pass samples it, or the presentation engine takes it.
    dependencies[1].srcSubpass = 0u;
    dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].dstStageMask = present ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                                           : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dependencies[1].dstAccessMask = present ? 0u : VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = 1u;
    info.pAttachments = &attachment;
    info.subpassCount = 1u;
    info.pSubpasses = &subpass;
    info.dependencyCount = static_cast<std::uint32_t>(dependencies.size());
    info.pDependencies = dependencies.data();
    return vkCreateRenderPass(s.device, &info, nullptr, &out) == VK_SUCCESS;
}

bool create_post_pipelines(VulkanPreview &s, VkRenderPass render_pass, std::array<VkPipeline, 4> &out) {
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    for (std::size_t index = 0u; index < stages.size(); ++index) {
        stages[index].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[index].stage = index == 0u ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[index].module = s.post_shaders[0];
        stages[index].pName = "main";
    }
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1u;
    viewport.scissorCount = 1u;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = 1u;
    blending.pAttachments = &blend;
    const std::array<VkDynamicState, 2> dynamic_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size());
    dynamic.pDynamicStates = dynamic_states.data();
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = static_cast<std::uint32_t>(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blending;
    info.pDynamicState = &dynamic;
    info.layout = s.post_pipeline_layout;
    info.renderPass = render_pass;
    for (std::uint32_t shader = 0u; shader < out.size(); ++shader) {
        stages[1].module = s.post_shaders[1u + shader];
        if (vkCreateGraphicsPipelines(s.device, VK_NULL_HANDLE, 1u, &info, nullptr, &out[shader]) != VK_SUCCESS) {
            out[shader] = VK_NULL_HANDLE;
            return false;
        }
    }
    return true;
}

void destroy_post_pipelines(VulkanPreview &s, std::array<VkPipeline, 4> &pipelines) {
    for (VkPipeline &pipeline : pipelines) {
        if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(s.device, pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
    }
}

void write_post_descriptor(VulkanPreview &s, VkDescriptorSet set, VkImageView view) {
    VkDescriptorImageInfo image{s.post_sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image;
    vkUpdateDescriptorSets(s.device, 1u, &write, 0u, nullptr);
}

VkDescriptorSet allocate_post_descriptor(VulkanPreview &s) {
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = s.post_pool;
    allocate.descriptorSetCount = 1u;
    allocate.pSetLayouts = &s.post_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    return vkAllocateDescriptorSets(s.device, &allocate, &set) == VK_SUCCESS ? set : VK_NULL_HANDLE;
}

void destroy_post_target(VulkanPreview &s, VulkanPreview::PostTarget &target) {
    if (target.framebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(s.device, target.framebuffer, nullptr);
    if (target.view != VK_NULL_HANDLE) vkDestroyImageView(s.device, target.view, nullptr);
    if (target.image != VK_NULL_HANDLE) vkDestroyImage(s.device, target.image, nullptr);
    if (target.memory != VK_NULL_HANDLE) vkFreeMemory(s.device, target.memory, nullptr);
    const VkDescriptorSet descriptor = target.descriptor;  // kept: the pool is not freeable
    target = {};
    target.descriptor = descriptor;
}

// An RGBA8 intermediate one post pass renders into and the next samples.
bool create_post_target(VulkanPreview &s, std::uint32_t width, std::uint32_t height,
                        VulkanPreview::PostTarget &target) {
    destroy_post_target(s, target);
    if (target.descriptor == VK_NULL_HANDLE) target.descriptor = allocate_post_descriptor(s);
    if (target.descriptor == VK_NULL_HANDLE) return false;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {width, height, 1u};
    image.mipLevels = 1u;
    image.arrayLayers = 1u;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s.device, &image, nullptr, &target.image) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(s.device, target.image, &requirements);
    const std::uint32_t type = memory_type(s.physical, requirements.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = type;
    if (vkAllocateMemory(s.device, &allocation, nullptr, &target.memory) != VK_SUCCESS ||
        vkBindImageMemory(s.device, target.image, target.memory, 0u) != VK_SUCCESS) return false;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = target.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = image.format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (vkCreateImageView(s.device, &view, nullptr, &target.view) != VK_SUCCESS) return false;
    VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass = s.post_pass;
    framebuffer.attachmentCount = 1u;
    framebuffer.pAttachments = &target.view;
    framebuffer.width = width;
    framebuffer.height = height;
    framebuffer.layers = 1u;
    if (vkCreateFramebuffer(s.device, &framebuffer, nullptr, &target.framebuffer) != VK_SUCCESS) return false;
    write_post_descriptor(s, target.descriptor, target.view);
    target.width = width;
    target.height = height;
    return true;
}

void destroy_post_resources(VulkanPreview &s) {
    destroy_post_target(s, s.post_fxaa_target);
    destroy_post_target(s, s.post_scaled_target);
    destroy_post_pipelines(s, s.post_pipelines);
    destroy_post_pipelines(s, s.post_present_pipelines);
    if (s.post_pass != VK_NULL_HANDLE) vkDestroyRenderPass(s.device, s.post_pass, nullptr);
    if (s.post_present_pass != VK_NULL_HANDLE) vkDestroyRenderPass(s.device, s.post_present_pass, nullptr);
    if (s.post_pipeline_layout != VK_NULL_HANDLE)
        vkDestroyPipelineLayout(s.device, s.post_pipeline_layout, nullptr);
    if (s.post_pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(s.device, s.post_pool, nullptr);
    if (s.post_layout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(s.device, s.post_layout, nullptr);
    if (s.post_sampler != VK_NULL_HANDLE) vkDestroySampler(s.device, s.post_sampler, nullptr);
    for (VkShaderModule &module : s.post_shaders) {
        if (module != VK_NULL_HANDLE) vkDestroyShaderModule(s.device, module, nullptr);
        module = VK_NULL_HANDLE;
    }
    s.post_pass = s.post_present_pass = VK_NULL_HANDLE;
    s.post_pipeline_layout = VK_NULL_HANDLE;
    s.post_pool = VK_NULL_HANDLE;
    s.post_layout = VK_NULL_HANDLE;
    s.post_sampler = VK_NULL_HANDLE;
    s.post_present_format = VK_FORMAT_UNDEFINED;
    s.post_fxaa_target = {};
    s.post_scaled_target = {};
    s.color_descriptor = VK_NULL_HANDLE;
}

// Everything that does not depend on the swapchain. A failure only turns the
// options off: the game still runs, with the plain blit.
bool create_post_resources(VulkanPreview &s) {
    const RenderingConfiguration &rendering = vcs_configuration().rendering;
    s.post_fxaa = rendering.fxaa;
    s.post_fsr = rendering.upscaler == Upscaler::Fsr;
    // 0-100 onto RCAS's stops: 2 (weak) at 1 .. 0 (strongest) at 100.
    s.post_sharpness = rendering.sharpening == 0u ? 0.0f
        : std::exp2(-2.0f * (1.0f - static_cast<float>(rendering.sharpening) / 100.0f));
    s.post_enabled = s.swapchain_supported && (s.post_fxaa || s.post_fsr || s.post_sharpness > 0.0f);
    if (!s.post_enabled) return true;
    const auto make_shader = [&](const std::uint32_t *words, std::size_t bytes, VkShaderModule &output) {
        VkShaderModuleCreateInfo description{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        description.codeSize = bytes;
        description.pCode = words;
        return vkCreateShaderModule(s.device, &description, nullptr, &output) == VK_SUCCESS;
    };
    namespace post = vulkan_post_shaders;
    bool ok = make_shader(post::vertex, sizeof(post::vertex), s.post_shaders[0]) &&
              make_shader(post::copy, sizeof(post::copy), s.post_shaders[1]) &&
              make_shader(post::fxaa, sizeof(post::fxaa), s.post_shaders[2]) &&
              make_shader(post::easu, sizeof(post::easu), s.post_shaders[3]) &&
              make_shader(post::rcas, sizeof(post::rcas), s.post_shaders[4]);
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = VK_FILTER_LINEAR;
    sampler.minFilter = VK_FILTER_LINEAR;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW =
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ok = ok && vkCreateSampler(s.device, &sampler, nullptr, &s.post_sampler) == VK_SUCCESS;
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0u;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1u;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout.bindingCount = 1u;
    layout.pBindings = &binding;
    ok = ok && vkCreateDescriptorSetLayout(s.device, &layout, nullptr, &s.post_layout) == VK_SUCCESS;
    VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4u};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = 4u;
    pool.poolSizeCount = 1u;
    pool.pPoolSizes = &pool_size;
    ok = ok && vkCreateDescriptorPool(s.device, &pool, nullptr, &s.post_pool) == VK_SUCCESS;
    VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0u, sizeof(PostPush)};
    VkPipelineLayoutCreateInfo pipeline_layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeline_layout.setLayoutCount = 1u;
    pipeline_layout.pSetLayouts = &s.post_layout;
    pipeline_layout.pushConstantRangeCount = 1u;
    pipeline_layout.pPushConstantRanges = &push;
    ok = ok && vkCreatePipelineLayout(s.device, &pipeline_layout, nullptr, &s.post_pipeline_layout) == VK_SUCCESS;
    ok = ok && create_post_render_pass(s, VK_FORMAT_R8G8B8A8_UNORM, false, s.post_pass) &&
         create_post_pipelines(s, s.post_pass, s.post_pipelines);
    if (ok) {
        s.color_descriptor = allocate_post_descriptor(s);
        ok = s.color_descriptor != VK_NULL_HANDLE;
        if (ok) write_post_descriptor(s, s.color_descriptor, s.color_view);
    }
    if (ok && s.post_fxaa)
        ok = create_post_target(s, s.display_width, s.display_height, s.post_fxaa_target);
    if (!ok) {
        __android_log_print(ANDROID_LOG_WARN, "VCSVulkan", "post-processing unavailable; plain present");
        destroy_post_resources(s);
        s.post_enabled = false;
    }
    return true;
}

// The swapchain-dependent part: a render pass and pipelines in its format,
// a framebuffer per image, and the sharpening input at its size.
bool create_post_swapchain_resources(VulkanPreview &s) {
    if (s.post_present_format != s.swapchain_format) {
        destroy_post_pipelines(s, s.post_present_pipelines);
        if (s.post_present_pass != VK_NULL_HANDLE) vkDestroyRenderPass(s.device, s.post_present_pass, nullptr);
        s.post_present_pass = VK_NULL_HANDLE;
        s.post_present_format = VK_FORMAT_UNDEFINED;
        if (!create_post_render_pass(s, s.swapchain_format, true, s.post_present_pass) ||
            !create_post_pipelines(s, s.post_present_pass, s.post_present_pipelines)) return false;
        s.post_present_format = s.swapchain_format;
    }
    for (VkImage image : s.swapchain_images) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = s.swapchain_format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        VkImageView handle = VK_NULL_HANDLE;
        if (vkCreateImageView(s.device, &view, nullptr, &handle) != VK_SUCCESS) return false;
        s.swapchain_views.push_back(handle);
        VkFramebufferCreateInfo framebuffer{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        framebuffer.renderPass = s.post_present_pass;
        framebuffer.attachmentCount = 1u;
        framebuffer.pAttachments = &handle;
        framebuffer.width = s.swapchain_extent.width;
        framebuffer.height = s.swapchain_extent.height;
        framebuffer.layers = 1u;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (vkCreateFramebuffer(s.device, &framebuffer, nullptr, &fb) != VK_SUCCESS) return false;
        s.swapchain_framebuffers.push_back(fb);
    }
    if (s.post_sharpness > 0.0f &&
        (s.post_scaled_target.width != s.swapchain_extent.width ||
         s.post_scaled_target.height != s.swapchain_extent.height ||
         s.post_scaled_target.image == VK_NULL_HANDLE))
        return create_post_target(s, s.swapchain_extent.width, s.swapchain_extent.height,
                                  s.post_scaled_target);
    return true;
}

void destroy_post_swapchain_resources(VulkanPreview &s) {
    for (VkFramebuffer framebuffer : s.swapchain_framebuffers)
        if (framebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(s.device, framebuffer, nullptr);
    for (VkImageView view : s.swapchain_views)
        if (view != VK_NULL_HANDLE) vkDestroyImageView(s.device, view, nullptr);
    s.swapchain_framebuffers.clear();
    s.swapchain_views.clear();
}

void record_post_pass(VulkanPreview &s, VkCommandBuffer command, VkRenderPass render_pass,
                      VkFramebuffer framebuffer, VkPipeline pipeline, VkDescriptorSet source,
                      std::uint32_t source_width, std::uint32_t source_height,
                      std::uint32_t width, std::uint32_t height) {
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass = render_pass;
    begin.framebuffer = framebuffer;
    begin.renderArea = {{0, 0}, {width, height}};
    vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    vkCmdSetViewport(command, 0u, 1u, &viewport);
    vkCmdSetScissor(command, 0u, 1u, &begin.renderArea);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, s.post_pipeline_layout,
                            0u, 1u, &source, 0u, nullptr);
    PostPush push{};
    push.source = {static_cast<float>(source_width), static_cast<float>(source_height),
                   1.0f / static_cast<float>(source_width), 1.0f / static_cast<float>(source_height)};
    push.target = {static_cast<float>(width), static_cast<float>(height), s.post_sharpness, 0.0f};
    vkCmdPushConstants(command, s.post_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0u,
                       sizeof(push), &push);
    vkCmdDraw(command, 3u, 1u, 0u, 0u);
    vkCmdEndRenderPass(command);
}

// s.color (TRANSFER_SRC_OPTIMAL, as the display pass leaves it) through the
// chosen passes into swapchain image `image`, left ready to present.
void record_post_chain(VulkanPreview &s, VkCommandBuffer command, std::uint32_t image) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = s.color;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
    VkDescriptorSet source = s.color_descriptor;
    const std::uint32_t width = s.display_width, height = s.display_height;
    const VkExtent2D output = s.swapchain_extent;
    if (s.post_fxaa) {
        record_post_pass(s, command, s.post_pass, s.post_fxaa_target.framebuffer,
                         s.post_pipelines[kPostFxaa], source, width, height, width, height);
        source = s.post_fxaa_target.descriptor;
    }
    const PostShader scale = s.post_fsr ? kPostEasu : kPostCopy;
    const VkFramebuffer swap = s.swapchain_framebuffers[image];
    if (s.post_sharpness > 0.0f) {
        record_post_pass(s, command, s.post_pass, s.post_scaled_target.framebuffer,
                         s.post_pipelines[scale], source, width, height, output.width, output.height);
        record_post_pass(s, command, s.post_present_pass, swap, s.post_present_pipelines[kPostRcas],
                         s.post_scaled_target.descriptor, output.width, output.height,
                         output.width, output.height);
    } else {
        record_post_pass(s, command, s.post_present_pass, swap, s.post_present_pipelines[scale],
                         source, width, height, output.width, output.height);
    }
}

bool create_backend(VulkanPreview &s, std::string &error) {
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "VCS Android";
    application.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo instance{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instance.pApplicationInfo = &application;
    // Presenting straight to the app's window (see the swapchain presenter)
    // needs the surface extensions; without them frames go through the CPU.
    std::vector<const char *> instance_extensions;
    {
        std::uint32_t available_count = 0u;
        vkEnumerateInstanceExtensionProperties(nullptr, &available_count, nullptr);
        std::vector<VkExtensionProperties> available(available_count);
        vkEnumerateInstanceExtensionProperties(nullptr, &available_count, available.data());
        const auto has = [&](const char *name) {
            return std::any_of(available.begin(), available.end(),
                [&](const VkExtensionProperties &e) { return std::strcmp(e.extensionName, name) == 0; });
        };
        if (has(VK_KHR_SURFACE_EXTENSION_NAME) && has(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME)) {
            instance_extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
            instance_extensions.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
            s.surface_supported = true;
        }
    }
    instance.enabledExtensionCount = static_cast<std::uint32_t>(instance_extensions.size());
    instance.ppEnabledExtensionNames = instance_extensions.data();
    if (vkCreateInstance(&instance, nullptr, &s.instance) != VK_SUCCESS) {
        error = "vkCreateInstance failed";
        return false;
    }
    volkLoadInstance(s.instance);
    std::uint32_t count{};
    if (vkEnumeratePhysicalDevices(s.instance, &count, nullptr) != VK_SUCCESS || count == 0u) {
        error = "No Vulkan GPU found";
        return false;
    }
    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(s.instance, &count, devices.data()) != VK_SUCCESS) {
        error = "vkEnumeratePhysicalDevices failed";
        return false;
    }
    s.report.physical_device_count = count;
    for (VkPhysicalDevice physical : devices) {
        std::uint32_t families{};
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
        std::vector<VkQueueFamilyProperties> queues(families);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, queues.data());
        for (std::uint32_t index = 0u; index < families; ++index) {
            if ((queues[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0u) continue;
            s.physical = physical;
            s.queue_family = index;
            break;
        }
        if (s.physical != VK_NULL_HANDLE) break;
    }
    if (s.physical == VK_NULL_HANDLE) {
        error = "No Vulkan graphics queue found";
        return false;
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = s.queue_family;
    queue.queueCount = 1u;
    queue.pQueuePriorities = &priority;
    VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    device.queueCreateInfoCount = 1u;
    device.pQueueCreateInfos = &queue;
    // Image options: anisotropic filtering needs its device feature; MSAA
    // takes the largest sample count both target formats support up to the
    // one asked for.
    const RenderingConfiguration &rendering = vcs_configuration().rendering;
    VkPhysicalDeviceFeatures supported_features{};
    vkGetPhysicalDeviceFeatures(s.physical, &supported_features);
    VkPhysicalDeviceFeatures enabled_features{};
    VkPhysicalDeviceProperties limits_properties{};
    vkGetPhysicalDeviceProperties(s.physical, &limits_properties);
    // Enabled whenever supported, so the setting can change while running.
    if (supported_features.samplerAnisotropy == VK_TRUE) {
        enabled_features.samplerAnisotropy = VK_TRUE;
        s.max_anisotropy = limits_properties.limits.maxSamplerAnisotropy;
        s.anisotropy = std::min(static_cast<float>(rendering.anisotropic_filtering), s.max_anisotropy);
    }
    s.texture_filter = rendering.texture_filter;
    s.mipmaps = rendering.mipmaps;
    device.pEnabledFeatures = &enabled_features;
    {
        const VkSampleCountFlags counts = limits_properties.limits.framebufferColorSampleCounts &
                                          limits_properties.limits.framebufferDepthSampleCounts;
        s.samples = VK_SAMPLE_COUNT_1_BIT;
        for (VkSampleCountFlagBits candidate : {VK_SAMPLE_COUNT_16_BIT, VK_SAMPLE_COUNT_8_BIT,
                                                VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT}) {
            if (rendering.msaa >= static_cast<std::uint32_t>(candidate) && (counts & candidate) != 0u) {
                s.samples = candidate;
                break;
            }
        }
    }
    const char *swapchain_extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (s.surface_supported) {
        std::uint32_t available_count = 0u;
        vkEnumerateDeviceExtensionProperties(s.physical, nullptr, &available_count, nullptr);
        std::vector<VkExtensionProperties> available(available_count);
        vkEnumerateDeviceExtensionProperties(s.physical, nullptr, &available_count, available.data());
        s.swapchain_supported = std::any_of(available.begin(), available.end(),
            [&](const VkExtensionProperties &e) { return std::strcmp(e.extensionName, swapchain_extension) == 0; });
        if (s.swapchain_supported) {
            device.enabledExtensionCount = 1u;
            device.ppEnabledExtensionNames = &swapchain_extension;
        }
    }
    if (vkCreateDevice(s.physical, &device, nullptr, &s.device) != VK_SUCCESS) {
        error = "vkCreateDevice failed";
        return false;
    }
    volkLoadDevice(s.device);
    vkGetDeviceQueue(s.device, s.queue_family, 0u, &s.queue);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = s.queue_family;
    if (vkCreateCommandPool(s.device, &pool, nullptr, &s.command_pool) != VK_SUCCESS) {
        error = "vkCreateCommandPool failed";
        return false;
    }
    VkCommandBufferAllocateInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commands.commandPool = s.command_pool;
    commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commands.commandBufferCount = 1u;
    if (vkAllocateCommandBuffers(s.device, &commands, &s.command) != VK_SUCCESS) {
        error = "vkAllocateCommandBuffers failed";
        return false;
    }
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(s.device, &fence, nullptr, &s.fence) != VK_SUCCESS ||
        !create_color_image(s, s.color, s.color_memory, s.color_view, VK_IMAGE_USAGE_SAMPLED_BIT,
                            s.display_width, s.display_height) ||
        !create_color_image(s, s.world_color, s.world_color_memory,
                            s.world_color_view, VK_IMAGE_USAGE_SAMPLED_BIT,
                            s.world_width, s.world_height) ||
        !create_depth_image(s) ||
        (s.samples != VK_SAMPLE_COUNT_1_BIT && !create_msaa_color_image(s)) ||
        !create_pipeline(s) ||
        !create_buffer(s, kVertexCapacity, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, s.vertex_buffers[0]) ||
        !create_buffer(s, kVertexCapacity, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, s.vertex_buffers[1]) ||
        !create_buffer(s, kIndexCapacity, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, s.index_buffers[0]) ||
        !create_buffer(s, kIndexCapacity, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, s.index_buffers[1]) ||
        !create_buffer(s, kStagingRingCapacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, s.staging_rings[0]) ||
        !create_buffer(s, kStagingRingCapacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, s.staging_rings[1]) ||
        !create_buffer(s, sizeof(GpuTransform) * kMaxHardwareTransforms,
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, s.transforms_gpu) ||
        !create_transform_set(s) ||
        !create_buffer(s, static_cast<VkDeviceSize>(s.display_width) * s.display_height * 4u,
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT, s.readbacks[0],
                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ||
        !create_buffer(s, static_cast<VkDeviceSize>(s.display_width) * s.display_height * 4u,
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT, s.readbacks[1],
                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
        error = "Vulkan preview resource creation failed";
        return false;
    }
    s.frame_bytes = static_cast<std::size_t>(s.display_width) * s.display_height * 4u;
    s.frame_slot = 0u;
    attach_frame_buffers(s);
    create_post_resources(s);
    s.frame_view = nullptr;
    __android_log_print(ANDROID_LOG_INFO, "VCSVulkan", "frame readback memory: %s",
                        s.readbacks[0].coherent ? "cached+coherent" : "cached (invalidated per frame)");
    return true;
}

// The draw's filtering after Rendering.TextureFilter: as the game asks, or
// forced linear / nearest for every texture.
void texture_filters(const GeGpuDrawDescriptor &draw, bool &min_linear, bool &mag_linear) noexcept {
    switch (state().texture_filter) {
    case TextureFilterMode::Linear: min_linear = mag_linear = true; break;
    case TextureFilterMode::Nearest: min_linear = mag_linear = false; break;
    default:
        min_linear = draw.texture_min_linear;
        mag_linear = draw.texture_mag_linear;
        break;
    }
}

std::uint32_t texture_sampler_index(const GeGpuDrawDescriptor &draw) noexcept {
    bool min_linear = false, mag_linear = false;
    texture_filters(draw, min_linear, mag_linear);
    return (min_linear ? 1u : 0u) | (mag_linear ? 2u : 0u) |
           (draw.texture_clamp_u ? 4u : 0u) | (draw.texture_clamp_v ? 8u : 0u);
}

// The sampler for this draw's PSP filter/wrap state, created on first use.
// Falls back to the shared nearest sampler if creation fails.
VkSampler texture_sampler_for(VulkanPreview &s, const GeGpuDrawDescriptor &draw) {
    const std::uint32_t index = texture_sampler_index(draw);
    VkSampler &slot = s.texture_samplers[index];
    if (slot != VK_NULL_HANDLE) return slot;
    const bool min_linear = (index & 1u) != 0u, mag_linear = (index & 2u) != 0u;
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.minFilter = min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.magFilter = mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    // The game's own mip levels are uploaded when it supplies them (see
    // create_texture); a single-level image simply clamps to its one level.
    info.mipmapMode = min_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = draw.texture_clamp_u ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                             : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    info.addressModeV = draw.texture_clamp_v ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                             : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.maxLod = VK_LOD_CLAMP_NONE;
    if (s.anisotropy > 1.0f && min_linear) {
        info.anisotropyEnable = VK_TRUE;
        info.maxAnisotropy = s.anisotropy;
    }
    if (vkCreateSampler(s.device, &info, nullptr, &slot) != VK_SUCCESS) {
        slot = VK_NULL_HANDLE;
        return s.sampler;
    }
    return slot;
}

// Bytes of `levels` mip levels of a width x height RGBA8 image, each half the
// one before (at least 1x1), packed one after another.
VkDeviceSize mip_chain_bytes(std::uint32_t width, std::uint32_t height, std::uint32_t levels) noexcept {
    VkDeviceSize bytes = 0u;
    for (std::uint32_t level = 0u; level < levels; ++level)
        bytes += static_cast<VkDeviceSize>(std::max(1u, width >> level)) *
                 std::max(1u, height >> level) * 4u;
    return bytes;
}

// `levels` > 1: `rgba` holds the game's mip chain. Used only when its levels
// are the halved sizes Vulkan expects (the PSP lets a game declare any size per
// level); otherwise only the base level is uploaded, as before.
bool create_texture(VulkanPreview &s, std::uint32_t width, std::uint32_t height,
                    std::span<const std::byte> rgba, Texture &texture,
                    VkSampler sampler = VK_NULL_HANDLE, std::uint32_t levels = 1u) {
    if (width == 0u || height == 0u || width > 2048u || height > 2048u) return false;
    if (levels > 1u && rgba.size() != mip_chain_bytes(width, height, levels)) levels = 1u;
    const VkDeviceSize bytes = mip_chain_bytes(width, height, levels);
    if (rgba.size() < bytes) return false;
    texture.width = width;
    texture.height = height;
    texture.levels = levels;
    texture.bytes = bytes;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {width, height, 1u};
    image.mipLevels = levels;
    image.arrayLayers = 1u;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s.device, &image, nullptr, &texture.image) != VK_SUCCESS) return false;
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(s.device, texture.image, &requirements);
    const std::uint32_t type = memory_type(s.physical, requirements.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) return false;
    if (!allocate_texture_memory(s, requirements, type, texture) ||
        vkBindImageMemory(s.device, texture.image, texture.memory, texture.memory_offset) != VK_SUCCESS)
        return false;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = texture.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = image.format;
    view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view.subresourceRange.levelCount = levels;
    view.subresourceRange.layerCount = 1u;
    if (vkCreateImageView(s.device, &view, nullptr, &texture.view) != VK_SUCCESS) return false;
    const Buffer &ring = s.staging_rings[s.frame_slot];
    const VkDeviceSize offset = (s.staging_used + 255u) & ~VkDeviceSize{255u};
    if (ring.mapped != nullptr && offset + bytes <= ring.size) {
        std::memcpy(static_cast<std::byte *>(ring.mapped) + offset, rgba.data(),
                    static_cast<std::size_t>(bytes));
        s.staging_used = offset + bytes;
        texture.staging_source = ring.handle;
        texture.staging_offset = offset;
    } else {
        if (!create_buffer(s, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, texture.staging)) return false;
        std::memcpy(texture.staging.mapped, rgba.data(), static_cast<std::size_t>(bytes));
        texture.staging_source = texture.staging.handle;
        texture.staging_offset = 0u;
    }
    if (!s.free_descriptors.empty()) {
        texture.descriptor = s.free_descriptors.back();
        s.free_descriptors.pop_back();
    } else {
        VkDescriptorSetAllocateInfo descriptor{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        descriptor.descriptorPool = s.descriptor_pool;
        descriptor.descriptorSetCount = 1u;
        descriptor.pSetLayouts = &s.descriptor_layout;
        if (vkAllocateDescriptorSets(s.device, &descriptor, &texture.descriptor) != VK_SUCCESS)
            return false;
    }
    VkDescriptorImageInfo image_info{sampler != VK_NULL_HANDLE ? sampler : s.sampler, texture.view,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = texture.descriptor;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image_info;
    vkUpdateDescriptorSets(s.device, 1u, &write, 0u, nullptr);
    texture.pending = true;
    return true;
}

void record_texture_uploads(VulkanPreview &s, const std::vector<TextureUploadJob> &uploads) {
    for (const TextureUploadJob &texture : uploads) {
        VkImageMemoryBarrier before{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        before.srcAccessMask = 0u;
        before.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        before.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        before.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        before.image = texture.image;
        before.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        before.subresourceRange.levelCount = texture.levels;
        before.subresourceRange.layerCount = 1u;
        vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &before);
        std::array<VkBufferImageCopy, 8> copies{};
        VkDeviceSize offset = texture.offset;
        const std::uint32_t levels = std::min<std::uint32_t>(texture.levels, copies.size());
        for (std::uint32_t level = 0u; level < levels; ++level) {
            VkBufferImageCopy &copy = copies[level];
            const std::uint32_t w = std::max(1u, texture.width >> level);
            const std::uint32_t h = std::max(1u, texture.height >> level);
            copy.bufferOffset = offset;
            copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            copy.imageSubresource.mipLevel = level;
            copy.imageSubresource.layerCount = 1u;
            copy.imageExtent = {w, h, 1u};
            offset += static_cast<VkDeviceSize>(w) * h * 4u;
        }
        vkCmdCopyBufferToImage(s.command, texture.staging, texture.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, copies.data());
        VkImageMemoryBarrier after = before;
        after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        after.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        after.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        after.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &after);
    }
}

} // namespace

bool initialize_ge_gpu_backend(std::string &error) {
    VulkanPreview &s = state();
    destroy_backend(s);
    s.report.requested = GeGpuBackendKind::Software;
    s.report.active = GeGpuBackendKind::Software;
    // This bring-up path draws real GE triangle lists into a Vulkan image.
    // Texture, depth and framebuffer feedback are still handled by the software
    // renderer. Opt in to capture/inspect the image without changing gameplay.
    const char *preview = std::getenv("PSPRECOMP_ANDROID_VULKAN_PREVIEW");
    const bool preview_enabled =
        (preview != nullptr && *preview != '\0' && *preview != '0') ||
        vcs_configuration().rendering.backend == RenderingBackend::VulkanPreview ||
        vcs_configuration().rendering.backend == RenderingBackend::Vulkan;
    if (!preview_enabled) {
        s.report.message = "Software GE active; Vulkan preview disabled";
        error.clear();
        return true;
    }
    s.report.requested = GeGpuBackendKind::Vulkan;
    {
        // The configured internal resolution is the display target; the world
        // surface gets the same scale factor over its own 512x320.
        const InternalResolutionDimensions dims =
            resolve_internal_resolution(vcs_configuration().rendering);
        s.display_height = std::clamp<std::uint32_t>(dims.height, kHeight, 4096u);
        s.display_width = std::clamp<std::uint32_t>(dims.width, kWidth, 4096u);
        // Widescreen: the game widens its own frustum to the panel's aspect
        // and the picture is shown full-screen, so the target takes the
        // panel's shape too - otherwise its pixels are stretched sideways.
        const VcsConfiguration &config = vcs_configuration();
        const DisplaySurfaceDimensions panel = resolve_display_surface_dimensions(config.display);
        if (widescreen_stretch_factor(config, panel.width, panel.height) > 1.0001f &&
            panel.width != 0u && panel.height != 0u) {
            s.display_width = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(s.display_height) * panel.width + panel.height / 2u) /
                panel.height), kWidth, 4096u);
        }
        s.world_width = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(kWorldWidth) * s.display_width + kWidth / 2u) / kWidth);
        s.world_height = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(kWorldHeight) * s.display_height + kHeight / 2u) / kHeight);
    }
    bool created = load_vulkan_driver(error) && create_backend(s, error);
    if (!created && vulkan_custom_driver_active()) {
        // A custom driver that loads but cannot drive this GPU: the system
        // driver still can, so the game keeps its GPU renderer.
        __android_log_print(ANDROID_LOG_WARN, "VCSVulkan",
                            "Custom driver failed (%s); retrying on the system driver", error.c_str());
        destroy_backend(s);
        error.clear();
        created = fall_back_to_system_vulkan_driver(error) && create_backend(s, error);
    }
    if (!created) {
        __android_log_print(ANDROID_LOG_WARN, "VCSVulkan", "Falling back to software: %s",
                            error.c_str());
        destroy_backend(s);
        s.report.requested = GeGpuBackendKind::Vulkan;
        s.report.active = GeGpuBackendKind::Software;
        s.report.message = "Vulkan initialization failed; using software GE";
        error.clear();
        return true;
    }
    confirm_vulkan_custom_driver();
    s.enabled = true;
    s.authoritative = vcs_configuration().rendering.backend == RenderingBackend::Vulkan;
    s.report.requested = GeGpuBackendKind::Vulkan;
    s.report.active = GeGpuBackendKind::Vulkan;
    s.report.loader_opened = true;
    s.report.instance_created = true;
    s.report.device_created = true;
    s.report.graphics_queue_family = s.queue_family;
    s.report.command_pool_created = true;
    s.report.offscreen_image_created = true;
    s.report.offscreen_image_memory_bound = true;
    s.report.offscreen_image_view_created = true;
    s.report.depth_image_created = true;
    s.report.depth_image_memory_bound = true;
    s.report.depth_image_view_created = true;
    s.report.depth_attachment_active = true;
    s.report.transfer_buffer_created = true;
    s.report.transfer_memory_mapped = true;
    s.report.render_pass_created = true;
    s.report.framebuffer_created = true;
    s.report.shader_modules_created = true;
    s.report.graphics_pipeline_created = true;
    s.report.texture_descriptor_layout_created = true;
    s.report.texture_descriptor_pool_created = true;
    s.report.textured_shader_modules_created = true;
    s.report.textured_pipeline_created = true;
    s.report.alpha_test_shader_active = true;
    s.report.observed_texture_function_shader_active = true;
    s.report.offscreen_width = s.display_width;
    s.report.offscreen_height = s.display_height;
    s.report.message = s.authoritative
        ? "Vulkan GE active: displayed framebuffer is rasterized on GPU"
        : "Vulkan GE preview: color, RGBA textures, alpha and D16 depth";
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(s.physical, &properties);
    set_vulkan_device_summary(std::string(properties.deviceName) + " · Vulkan " +
        std::to_string(VK_API_VERSION_MAJOR(properties.apiVersion)) + "." +
        std::to_string(VK_API_VERSION_MINOR(properties.apiVersion)) + "." +
        std::to_string(VK_API_VERSION_PATCH(properties.apiVersion)));
    __android_log_print(ANDROID_LOG_INFO, "VCSVulkan",
        "%s initialized on %s (%s driver, Vulkan %u.%u.%u, driver 0x%08x): "
        "%zu pipelines, display %ux%u, world %ux%u",
        s.authoritative ? "Renderer" : "Preview", properties.deviceName,
        vulkan_custom_driver_active() ? "custom" : "system",
        VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion),
        VK_API_VERSION_PATCH(properties.apiVersion), properties.driverVersion,
        s.pipelines.size(), s.display_width, s.display_height, s.world_width, s.world_height);
    __android_log_print(ANDROID_LOG_INFO, "VCSVulkan",
        "image options: MSAA %ux, anisotropy %.0fx, texture filter %d, FXAA %d, upscaler %s, sharpness %.2f",
        static_cast<unsigned>(s.samples), s.anisotropy,
        static_cast<int>(vcs_configuration().rendering.texture_filter), s.post_fxaa ? 1 : 0,
        s.post_fsr ? "FSR" : "bilinear", s.post_sharpness);
    error.clear();
    return true;
}

void shutdown_ge_gpu_backend() noexcept { destroy_backend(state()); }
bool ge_gpu_backend_active() noexcept { return state().enabled; }
bool ge_gpu_backend_transfer_ready() noexcept { return state().enabled; }
bool ge_gpu_backend_graphics_ready() noexcept { return state().enabled; }
void ge_gpu_backend_record_draw(const GeGpuDrawDescriptor &draw) noexcept {
    auto &s = state();
    if (!s.enabled) return;
    ++s.report.draw_calls;
    s.report.vertices += draw.vertex_count;
    if (s.authoritative && !draw.through && !draw.clear_mode &&
        (draw.framebuffer_address & 0x001FFFF0u) != s.display_framebuffer) {
        s.world_framebuffer_address = draw.framebuffer_address & 0x001FFFF0u;
        s.frame_has_scene = true;
    }
}
void ge_gpu_backend_observe_camera(const std::array<float, 12> &,
                                   const std::array<float, 16> &,
                                   const std::array<float, 6> &,
                                   const std::array<float, 3> &,
                                   const GeGpuDrawDescriptor &,
                                   std::uint32_t) noexcept {}
bool ge_gpu_backend_stage_vertices(const GeGpuDrawDescriptor &,
                                   std::span<const GeGpuVertex>) noexcept { return false; }
bool ge_gpu_backend_texture_needed(const GeGpuDrawDescriptor &draw) noexcept {
    auto &s = state();
    if (ge_gpu_backend_is_framebuffer_feedback_texture(draw)) return false;
    if (!s.enabled || !draw.texture_enabled || draw.texture_width == 0u ||
        draw.texture_height == 0u || draw.texture_format > 10u) return false;
    ++s.report.texture_decode_requests;
    const auto found = s.textures.find(texture_key(draw));
    if (found == s.textures.end() || found->second.image == VK_NULL_HANDLE) return true;
    found->second.checked_frame = s.report.game_frames;
    if (draw.texture_content_signature != 0u &&
        found->second.signature != draw.texture_content_signature) return true;
    ++s.report.texture_cache_hits;
    return false;
}
void ge_gpu_backend_prepare_texture_keys(GeGpuDrawDescriptor &draw) noexcept {
    if (!draw.texture_enabled) {
        draw.texture_cache_key_hint = 0u;
        draw.texture_image_key_hint = 0u;
        return;
    }
    draw.texture_cache_key_hint = 0u;
    draw.texture_image_key_hint = 0u;
    draw.texture_cache_key_hint = texture_key(draw);
    draw.texture_image_key_hint = draw.texture_cache_key_hint;
}
bool ge_gpu_backend_texture_signature_needed(const GeGpuDrawDescriptor &draw) noexcept {
    auto &s = state();
    if (ge_gpu_backend_is_framebuffer_feedback_texture(draw)) return false;
    if (!s.enabled || !draw.texture_enabled || draw.texture_width == 0u ||
        draw.texture_height == 0u) return false;
    const auto found = s.textures.find(texture_key(draw));
    return found == s.textures.end() || found->second.checked_frame != s.report.game_frames;
}
bool ge_gpu_backend_is_framebuffer_feedback_texture(const GeGpuDrawDescriptor &draw) noexcept {
    const auto &s = state();
    return s.enabled && s.authoritative && !s.software_menu_active &&
        s.world_framebuffer_address != 0u && draw.texture_enabled &&
        (draw.texture_address & 0x001FFFF0u) == s.world_framebuffer_address &&
        (draw.framebuffer_address & 0x001FFFF0u) == s.display_framebuffer;
}
GeGpuWidescreenHud ge_gpu_backend_widescreen_hud(const GeGpuDrawDescriptor &draw) noexcept {
    // The widened frustum fixes the 3D view; the 2D interface has no
    // projection, so without this it is stretched across the wider screen
    // along with everything else. Same correction as the DX12 backend: pull
    // through-mode draws back toward the centre of their own target.
    GeGpuWidescreenHud hud{};
    const auto &s = state();
    if (!s.enabled || !s.authoritative) return hud;
    hud.gameplay_world = s.frame_has_scene && s.world_framebuffer_address != 0u &&
        (draw.framebuffer_address & 0x001FFFF0u) == s.world_framebuffer_address;
    const VcsConfiguration &config = vcs_configuration();
    if (!config.initialized || !config.widescreen.enabled) return hud;
    const DisplaySurfaceDimensions panel = resolve_display_surface_dimensions(config.display);
    const float shrink = widescreen_stretch_factor(config, panel.width, panel.height);
    if (!std::isfinite(shrink) || shrink <= 0.0f || std::abs(shrink - 1.0f) < 1.0e-5f) return hud;
    // The HUD is drawn into the 512-wide world surface, which the composition
    // maps onto the 480-wide display.
    const std::uint32_t target = draw.framebuffer_address & 0x001FFFF0u;
    const bool world = (s.frame_has_scene || s.composited_last_frame) &&
        s.world_framebuffer_address != 0u && target == s.world_framebuffer_address;
    const std::uint32_t logical_width = world ? kWorldWidth : kWidth;
    hud.shrink = shrink;
    hud.display_scale_x = static_cast<float>(kWidth) / static_cast<float>(logical_width);
    hud.source_center = static_cast<float>(logical_width) * 0.5f;
    return hud;
}
void ge_gpu_backend_note_through_extent(const GeGpuDrawDescriptor &, float, float) noexcept {}
bool ge_gpu_backend_adopt_shared_texture(const GeGpuDrawDescriptor &) noexcept { return false; }
bool ge_gpu_backend_texture_available(const GeGpuDrawDescriptor &draw) noexcept {
    auto &s = state();
    if (ge_gpu_backend_is_framebuffer_feedback_texture(draw)) return true;
    if (!s.enabled || !draw.texture_enabled) return false;
    const auto found = s.textures.find(texture_key(draw));
    return found != s.textures.end() && found->second.image != VK_NULL_HANDLE;
}
bool ge_gpu_backend_upload_decoded_texture(const GeGpuDrawDescriptor &draw,
                                           std::uint32_t width, std::uint32_t height,
                                           std::span<const std::byte> rgba) noexcept {
    try {
        return ge_gpu_backend_upload_decoded_texture_chain_packed(
            draw, width, height, 1u, {rgba.begin(), rgba.end()});
    } catch (...) { return false; }
}
bool ge_gpu_backend_upload_decoded_texture_chain(const GeGpuDrawDescriptor &draw,
                                                 std::span<const GeGpuDecodedMipLevel> levels) noexcept {
    if (levels.empty()) return false;
    return ge_gpu_backend_upload_decoded_texture(draw, levels.front().width,
                                                 levels.front().height, levels.front().rgba8);
}
void wait_in_flight(VulkanPreview &s);  // defined with the frame submission below
void wait_render_idle(VulkanPreview &s);

bool ge_gpu_backend_upload_decoded_texture_chain_packed(const GeGpuDrawDescriptor &draw,
    std::uint32_t width, std::uint32_t height, std::uint32_t level_count,
    std::vector<std::byte> rgba) noexcept {
    auto &s = state();
    if (!s.enabled || !draw.texture_enabled || width == 0u || height == 0u) return false;
    const std::uint64_t key = texture_key(draw);
    auto found = s.textures.find(key);
    // Same limits the DX12 backend reads (Rendering.TextureCacheEntries/MB).
    // A fixed 512 entries was fine for a quiet street, but a drive through
    // the city draws more distinct textures than that in ONE frame: nothing
    // could be evicted, uploads were refused, and those draws fell back to
    // flat colour - the radar and HUD blinking in as solid blocks.
    const std::uint64_t kTextureBudget = static_cast<std::uint64_t>(
        vcs_configuration().rendering.texture_cache_mb) * 1024ull * 1024ull;
    const std::size_t kTextureEntries = std::min<std::size_t>(
        vcs_configuration().rendering.texture_cache_entries, s.texture_capacity);
    // The whole chain when its levels can be used (see create_texture).
    const std::uint32_t levels = s.mipmaps && level_count > 1u && level_count <= 8u &&
        rgba.size() == mip_chain_bytes(width, height, level_count) ? level_count : 1u;
    const std::uint64_t base_bytes = mip_chain_bytes(width, height, levels);
    if (base_bytes > kTextureBudget) return false;
    const std::uint64_t replaced_bytes = found == s.textures.end() ? 0u : found->second.bytes;
    while ((found == s.textures.end() && s.textures.size() >= kTextureEntries) ||
           s.texture_bytes - replaced_bytes + base_bytes > kTextureBudget) {
        auto victim = s.textures.end();
        for (auto it = s.textures.begin(); it != s.textures.end(); ++it) {
            if (it->first == key) continue;
            if (it->second.checked_frame >= s.report.game_frames) continue;
            if (victim == s.textures.end() ||
                it->second.checked_frame < victim->second.checked_frame) victim = it;
        }
        if (victim == s.textures.end()) {
            static unsigned logged_refusals = 0u;
            if (logged_refusals < 20u) {
                ++logged_refusals;
                __android_log_print(ANDROID_LOG_WARN, "VCSVulkan",
                    "texture upload refused: cache full of this frame's textures (%zu entries, %llu bytes)",
                    s.textures.size(), static_cast<unsigned long long>(s.texture_bytes));
            }
            return false;
        }
        s.texture_bytes -= victim->second.bytes;
        wait_in_flight(s);  // the frame in flight may still sample it
        destroy_texture(s, victim->second);
        s.textures.erase(victim);
        ++s.report.evicted_textures;
    }
    Texture texture{};
    try {
        if (!create_texture(s, width, height, rgba, texture, texture_sampler_for(s, draw), levels)) {
            static unsigned logged_failures = 0u;
            if (logged_failures < 20u) {
                ++logged_failures;
                __android_log_print(ANDROID_LOG_WARN, "VCSVulkan",
                    "texture create failed %ux%u fmt=%u cached=%zu/%u bytes=%llu",
                    width, height, draw.texture_format, s.textures.size(), s.texture_capacity,
                    static_cast<unsigned long long>(s.texture_bytes));
            }
            destroy_texture(s, texture);
            return false;
        }
        texture.signature = draw.texture_content_signature;
        texture.checked_frame = s.report.game_frames;
        s.pending_texture_keys.push_back(key);
        if (found == s.textures.end()) {
            s.textures.emplace(key, texture);
            s.texture_bytes += base_bytes;
            ++s.report.unique_texture_keys;
            ++s.report.unique_texture_image_keys;
        } else {
            s.texture_bytes -= found->second.bytes;
            wait_in_flight(s);
            destroy_texture(s, found->second);
            found->second = texture;
            s.texture_bytes += base_bytes;
        }
        ++s.report.decoded_texture_uploads;
        s.report.decoded_texture_bytes += base_bytes;
        ++s.report.texture_images_created;
        ++s.report.texture_image_uploads;
        s.report.texture_image_upload_bytes += base_bytes;
        return true;
    } catch (...) {
        destroy_texture(s, texture);
        return false;
    }
}
bool ge_gpu_backend_copy_last_texture_rgba(std::span<std::byte> destination) noexcept {
    const auto &rgba = state().last_texture_rgba;
    if (rgba.empty() || destination.size() < rgba.size()) return false;
    std::memcpy(destination.data(), rgba.data(), rgba.size());
    return true;
}

// Measured extents of the world surface and of the composition that samples it,
// reset every time they are logged. The world target is still a fixed 480x272,
// and these numbers decide what size it has to be instead.
struct ExtentDiagnostics {
    float world_max_x{}, world_max_y{};
    std::int32_t world_scissor_x1{}, world_scissor_y1{};
    std::uint32_t world_stride{};
    std::uint32_t feedback_texture_width{}, feedback_texture_height{};
    float feedback_max_u{}, feedback_max_v{};
    float feedback_max_x{}, feedback_max_y{};
};
ExtentDiagnostics g_extent_diag;

void accumulate_color_now(const GeGpuDrawDescriptor &draw, std::span<const GeGpuVertex> triangles,
                          const GeGpuTextureResolution &texture) noexcept {
    VulkanPreview &s = state();
    if (!s.enabled || triangles.empty()) return;
    {
        ExtentDiagnostics &d = g_extent_diag;
        const std::uint32_t target = draw.framebuffer_address & 0x001FFFF0u;
        (void)target;
        if (texture.world_target && !draw.through && !draw.clear_mode) {
            for (const GeGpuVertex &v : triangles) {
                d.world_max_x = std::max(d.world_max_x, v.x);
                d.world_max_y = std::max(d.world_max_y, v.y);
            }
            d.world_scissor_x1 = std::max(d.world_scissor_x1, draw.scissor_x1);
            d.world_scissor_y1 = std::max(d.world_scissor_y1, draw.scissor_y1);
            d.world_stride = std::max(d.world_stride, draw.framebuffer_stride);
        }
        if (draw.texture_enabled && texture.feedback) {
            d.feedback_texture_width = std::max(d.feedback_texture_width, draw.texture_width);
            d.feedback_texture_height = std::max(d.feedback_texture_height, draw.texture_height);
            for (const GeGpuVertex &v : triangles) {
                d.feedback_max_u = std::max(d.feedback_max_u, v.u);
                d.feedback_max_v = std::max(d.feedback_max_v, v.v);
                d.feedback_max_x = std::max(d.feedback_max_x, v.x);
                d.feedback_max_y = std::max(d.feedback_max_y, v.y);
            }
        }
    }
    const std::size_t max_vertices = static_cast<std::size_t>(kVertexCapacity / sizeof(GeGpuVertex));
    if (triangles.size() > max_vertices ||
        s.vertices.size() > max_vertices - triangles.size()) return;
    try {
        const auto first = static_cast<std::uint32_t>(s.vertices.size());
        const std::uint64_t key = texture.key;
        const bool feedback = texture.feedback;
        const bool textured = texture.textured;
        s.vertices.append(triangles.data(), triangles.size());
        if (textured && draw.texture_width != 0u && draw.texture_height != 0u) {
            // Normalized from the source: the destination is write-combined GPU
            // memory, slow to read back.
            const float width = static_cast<float>(feedback ? kWorldWidth : draw.texture_width);
            const float height = static_cast<float>(feedback ? kWorldHeight : draw.texture_height);
            GeGpuVertex *out = s.vertices.data() + first;
            for (std::size_t index = 0u; index < triangles.size(); ++index) {
                out[index].u = triangles[index].u / width;
                out[index].v = triangles[index].v / height;
            }
        }
        s.batches.push_back({draw, first, static_cast<std::uint32_t>(triangles.size()),
                             key, textured, feedback});
        ++g_accumulate_stats.draw_calls;
        g_accumulate_stats.vertices += triangles.size();
        g_accumulate_stats.triangles += triangles.size() / 3u;
    } catch (...) {
        s.vertices.clear();
        s.indices.clear();
        s.batches.clear();
    }
}
// The DX12 backend's make_transform_constants, for Vulkan's Y-down NDC.
GpuTransform make_gpu_transform(const DrawBatch &batch, std::uint32_t logical_width,
                                std::uint32_t logical_height) noexcept {
    const GeGpuHardwareTransform &hw = batch.transform;
    const float width = static_cast<float>(std::max<std::uint32_t>(1u, logical_width));
    const float height = static_cast<float>(std::max<std::uint32_t>(1u, logical_height));
    const auto row = [&](std::size_t r) {
        return std::array<float, 4>{hw.model_to_clip[r], hw.model_to_clip[4u + r],
                                    hw.model_to_clip[8u + r], hw.model_to_clip[12u + r]};
    };
    const auto add_scaled = [](const std::array<float, 4> &a, float sa,
                               const std::array<float, 4> &b, float sb) {
        return std::array<float, 4>{a[0] * sa + b[0] * sb, a[1] * sa + b[1] * sb,
                                    a[2] * sa + b[2] * sb, a[3] * sa + b[3] * sb};
    };
    const float x_a = hw.viewport_scale_x * (2.0f / width);
    const float x_b = (hw.viewport_center_x - hw.viewport_offset_x) * (2.0f / width) - 1.0f;
    const float y_a = hw.viewport_scale_y * (2.0f / height);
    const float y_b = (hw.viewport_center_y - hw.viewport_offset_y) * (2.0f / height) - 1.0f;
    constexpr float inv_depth = 1.0f / 65535.0f;
    GpuTransform t{};
    t.row0 = add_scaled(row(0u), x_a, row(3u), x_b);
    t.row1 = add_scaled(row(1u), y_a, row(3u), y_b);
    t.row2 = add_scaled(row(2u), hw.viewport_scale_z * inv_depth, row(3u),
                        hw.viewport_center_z * inv_depth);
    t.row3 = row(3u);
    t.view_z = hw.model_to_view_z;
    float us = hw.uv_scale_u, vs = hw.uv_scale_v, uo = hw.uv_offset_u, vo = hw.uv_offset_v;
    if (batch.framebuffer_feedback && batch.draw.texture_width != 0u && batch.draw.texture_height != 0u) {
        // The world image is 512x320 of the texture's normalized space.
        const float su = static_cast<float>(batch.draw.texture_width) / static_cast<float>(kWorldWidth);
        const float sv = static_cast<float>(batch.draw.texture_height) / static_cast<float>(kWorldHeight);
        us *= su; uo *= su; vs *= sv; vo *= sv;
    }
    t.uv_scale_offset = {us, vs, uo, vo};
    t.fog = {hw.fog_end, hw.fog_slope, 0.0f, 0.0f};
    t.flags = {hw.depth_clip_enabled ? 1u : 0u, hw.vertex_color_affine ? 1u : 0u, 0u, 0u};
    t.color_mul = hw.vertex_color_mul;
    t.color_add = hw.vertex_color_add;
    return t;
}

void accumulate_hardware_now(const GeGpuDrawDescriptor &draw,
    const GeGpuHardwareTransform &transform, std::span<const GeGpuVertex> vertices,
    std::span<const std::uint32_t> triangle_indices, const GeGpuTextureResolution &texture) noexcept {
    VulkanPreview &s = state();
    if (!s.enabled || vertices.empty()) return;
    // The pipelines draw triangle lists. Index streams and strips become 32-bit
    // triangle-list indices over the draw's unique vertices; plain lists go in
    // as they are.
    const bool strip = transform.primitive == 4u && triangle_indices.empty();
    const bool indexed = !triangle_indices.empty() || strip;
    std::size_t emitted = !triangle_indices.empty() ? triangle_indices.size()
                        : strip ? (vertices.size() > 2u ? (vertices.size() - 2u) * 3u : 0u)
                        : vertices.size();
    if (emitted == 0u || (emitted % 3u) != 0u) return;
    const std::size_t max_vertices = static_cast<std::size_t>(kVertexCapacity / sizeof(GeGpuVertex));
    const std::size_t max_indices = static_cast<std::size_t>(kIndexCapacity / sizeof(std::uint32_t));
    if (vertices.size() > max_vertices || s.vertices.size() > max_vertices - vertices.size()) return;
    if (indexed && (emitted > max_indices || s.indices.size() > max_indices - emitted)) return;
    try {
        const auto first = static_cast<std::uint32_t>(s.vertices.size());
        const auto index_first = static_cast<std::uint32_t>(s.indices.size());
        const auto unique = static_cast<std::uint32_t>(vertices.size());
        if (indexed) {
            s.indices.resize(index_first + emitted);
            std::uint32_t *out = s.indices.data() + index_first;
            if (!triangle_indices.empty()) {
                for (const std::uint32_t index : triangle_indices) {
                    if (index >= unique) { s.indices.resize(index_first); return; }
                    *out++ = first + index;
                }
            } else {
                for (std::uint32_t i = 0u; i + 2u < unique; ++i) {
                    const bool odd = (i & 1u) != 0u;
                    *out++ = first + (odd ? i + 1u : i);
                    *out++ = first + (odd ? i : i + 1u);
                    *out++ = first + i + 2u;
                }
            }
        }
        s.vertices.append(vertices.data(), vertices.size());
        DrawBatch batch{draw, first, unique, texture.key, texture.textured, texture.feedback};
        batch.indexed = indexed;
        batch.index_first = index_first;
        batch.index_count = indexed ? static_cast<std::uint32_t>(emitted) : 0u;
        batch.hardware = true;
        batch.transform = transform;
        s.batches.push_back(batch);
        ++g_accumulate_stats.draw_calls;
        ++g_accumulate_stats.hw_draw_calls;
        g_accumulate_stats.vertices += emitted;
        g_accumulate_stats.hw_vertices += vertices.size();
        g_accumulate_stats.triangles += emitted / 3u;
    } catch (...) {
        s.vertices.clear();
        s.indices.clear();
        s.batches.clear();
    }
}

// ---------------------------------------------------------------------------
// Deferred GE work: one ordered queue drained by the VCSGeDecode thread. The
// game thread queues draws (and whole hardware-draw decodes, from
// ge_renderer.cpp) and goes on emulating; finish_color_frame drains the queue
// before the frame is prepared. Only the decode thread touches the frame's
// batches, vertices, indices and g_accumulate_stats while deferral is on.
struct DeferredWork {
    void (*run)(void *){};
    void *context{};
};
struct DecodeWorker {
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<DeferredWork> queue;
    bool running{};
    bool waiting{};
    bool stop{};
};
DecodeWorker &decode_worker() {
    static DecodeWorker worker;
    return worker;
}
thread_local bool g_on_decode_thread = false;

bool deferral_enabled_now() noexcept {
    static const bool enabled = [] {
        const char *text = std::getenv("PSPRECOMP_GE_DEFERRED_DECODE");
        return text == nullptr || *text == '\0' || std::strcmp(text, "0") != 0;
    }();
    return enabled && state().enabled;
}

void decode_thread_main() {
    g_on_decode_thread = true;
    DecodeWorker &w = decode_worker();
    std::vector<DeferredWork> batch;
    for (;;) {
        {
            std::unique_lock lock(w.mutex);
            w.running = false;
            w.cv.notify_all();
            w.waiting = true;
            w.cv.wait(lock, [&] { return !w.queue.empty() || w.stop; });
            w.waiting = false;
            if (w.queue.empty()) return;  // stop
            batch.swap(w.queue);
            w.running = true;
        }
        for (const DeferredWork &item : batch) item.run(item.context);
        batch.clear();
    }
}

void drain_deferred() {
    DecodeWorker &w = decode_worker();
    if (!w.thread.joinable()) return;
    std::unique_lock lock(w.mutex);
    if (w.waiting && !w.queue.empty()) w.cv.notify_all();
    w.cv.wait(lock, [&] { return w.queue.empty() && !w.running; });
}

namespace {
void stop_decode_thread() {
    DecodeWorker &w = decode_worker();
    if (!w.thread.joinable()) return;
    drain_deferred();
    {
        std::lock_guard lock(w.mutex);
        w.stop = true;
    }
    w.cv.notify_all();
    w.thread.join();
    std::lock_guard lock(w.mutex);
    w.stop = false;
    w.queue.clear();
}
} // namespace

// Color triangles queued with their own copy of the vertices.
struct ColorWork {
    GeGpuDrawDescriptor draw;
    GeGpuTextureResolution texture;
    std::vector<GeGpuVertex> triangles;
};
void run_color_work(void *context) {
    std::unique_ptr<ColorWork> work(static_cast<ColorWork *>(context));
    accumulate_color_now(work->draw, work->triangles, work->texture);
}
bool ge_gpu_backend_accumulate_hardware_packed_0115(const GeGpuDrawDescriptor &,
    const GeGpuHardwareTransform &, std::span<const std::byte>, std::uint32_t,
    std::span<const std::uint32_t>) noexcept { return false; }

GeGpuTextureResolution resolve_texture_now(const GeGpuDrawDescriptor &draw) noexcept {
    VulkanPreview &s = state();
    GeGpuTextureResolution texture{};
    texture.key = draw.texture_enabled ? texture_key(draw) : 0u;
    texture.feedback = ge_gpu_backend_is_framebuffer_feedback_texture(draw);
    texture.textured = texture.feedback ||
        (draw.texture_enabled && s.textures.contains(texture.key));
    texture.world_target = (draw.framebuffer_address & 0x001FFFF0u) == s.world_framebuffer_address;
    return texture;
}

GeGpuTextureResolution ge_gpu_backend_begin_hardware_draw(const GeGpuDrawDescriptor &draw) noexcept {
    VulkanPreview &s = state();
    // Was set when the hardware draw was accumulated; the decode thread must not.
    if (s.enabled && !draw.through && !draw.clear_mode) s.frame_has_scene = true;
    return resolve_texture_now(draw);
}

void ge_gpu_backend_accumulate_hardware_triangles_resolved(
    const GeGpuDrawDescriptor &draw, const GeGpuHardwareTransform &transform,
    std::span<const GeGpuVertex> vertices, std::span<const std::uint32_t> triangle_indices,
    const GeGpuTextureResolution &texture) noexcept {
    accumulate_hardware_now(draw, transform, vertices, triangle_indices, texture);
}

bool ge_gpu_backend_deferral_enabled() noexcept { return deferral_enabled_now(); }

bool ge_gpu_backend_defer(void (*work)(void *), void *context) noexcept {
    if (!deferral_enabled_now()) return false;
    DecodeWorker &w = decode_worker();
    try {
        if (!w.thread.joinable()) {
            w.stop = false;
            w.thread = std::thread(&decode_thread_main);
            pthread_setname_np(w.thread.native_handle(), "VCSGeDecode");
        }
        bool wake = false;
        {
            std::lock_guard lock(w.mutex);
            w.queue.push_back({work, context});
            // Woken every few draws, not per draw: each wake is a futex call.
            // A short tail waits for the drain at the end of the frame.
            wake = w.waiting && w.queue.size() >= 8u;
        }
        if (wake) w.cv.notify_all();
        return true;
    } catch (...) {
        return false;
    }
}

void ge_gpu_backend_accumulate_color_triangles(const GeGpuDrawDescriptor &draw,
                                                std::span<const GeGpuVertex> triangles) noexcept {
    VulkanPreview &s = state();
    if (!s.enabled || triangles.empty()) return;
    const GeGpuTextureResolution texture = resolve_texture_now(draw);
    if (deferral_enabled_now()) {
        try {
            auto work = std::make_unique<ColorWork>();
            work->draw = draw;
            work->texture = texture;
            work->triangles.assign(triangles.begin(), triangles.end());
            if (ge_gpu_backend_defer(&run_color_work, work.get())) {
                (void)work.release();
                return;
            }
        } catch (...) {
            return;
        }
    }
    accumulate_color_now(draw, triangles, texture);
}

void ge_gpu_backend_accumulate_hardware_triangles(const GeGpuDrawDescriptor &draw,
    const GeGpuHardwareTransform &transform, std::span<const GeGpuVertex> vertices,
    std::span<const std::uint32_t> triangle_indices) noexcept {
    // Callers that decode on the game thread: queue a copy so it stays in order.
    VulkanPreview &s = state();
    if (!s.enabled || vertices.empty()) return;
    const GeGpuTextureResolution texture = ge_gpu_backend_begin_hardware_draw(draw);
    if (deferral_enabled_now()) {
        struct HardwareCopy {
            GeGpuDrawDescriptor draw;
            GeGpuHardwareTransform transform;
            GeGpuTextureResolution texture;
            std::vector<GeGpuVertex> vertices;
            std::vector<std::uint32_t> indices;
        };
        try {
            auto work = std::make_unique<HardwareCopy>();
            work->draw = draw;
            work->transform = transform;
            work->texture = texture;
            work->vertices.assign(vertices.begin(), vertices.end());
            work->indices.assign(triangle_indices.begin(), triangle_indices.end());
            const auto run = [](void *context) {
                std::unique_ptr<HardwareCopy> item(static_cast<HardwareCopy *>(context));
                accumulate_hardware_now(item->draw, item->transform, item->vertices,
                                        item->indices, item->texture);
            };
            if (ge_gpu_backend_defer(run, work.get())) {
                (void)work.release();
                return;
            }
        } catch (...) {
            return;
        }
    }
    accumulate_hardware_now(draw, transform, vertices, triangle_indices, texture);
}
void ge_gpu_backend_set_native_window(void *) noexcept {}
void ge_gpu_backend_set_display_framebuffer(std::uint32_t address) noexcept {
    auto &s = state();
    const std::uint32_t masked = address & 0x001FFFF0u;
    if (masked != s.display_framebuffer) {
        static unsigned logged_switches = 0u;
        if (logged_switches < 60u) {
            ++logged_switches;
            __android_log_print(ANDROID_LOG_INFO, "VCSVulkan", "display framebuffer %05x -> %05x (world %05x)",
                                s.display_framebuffer, masked, s.world_framebuffer_address);
        }
    }
    s.display_framebuffer = masked;
}

// Frame-time breakdown, logged every 120 vblanks with the extent diagnostics.
struct FrameTiming {
    std::uint64_t finish_ns{}, wait_ns{}, copy_ns{}, frames{};
};
FrameTiming g_frame_timing;
std::uint64_t steady_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Blocks until the frame in flight (if any) has finished on the GPU. Needed
// before anything it may still be reading is destroyed or overwritten.
void wait_in_flight(VulkanPreview &s) {
    wait_render_idle(s);  // the frame may still be on its way to the queue
    if (!s.frame_in_flight || s.fence_waited) return;
    const std::uint64_t wait_start = steady_ns();
    const VkResult result = vkWaitForFences(s.device, 1u, &s.fence, VK_TRUE, 2'000'000'000ull);
    g_frame_timing.wait_ns += steady_ns() - wait_start;
    if (result != VK_SUCCESS) log_error("vkWaitForFences", result);
    s.fence_waited = true;
}

// Collects the frame in flight: frees the staging buffers its uploads used and
// copies its readback out. Returns true when a finished frame is now available.
bool collect_in_flight(VulkanPreview &s) {
    if (!s.frame_in_flight) return false;
    wait_in_flight(s);
    for (const std::uint64_t key : s.in_flight_texture_keys) {
        const auto found = s.textures.find(key);
        if (found == s.textures.end()) continue;
        Texture &texture = found->second;
        if (!texture.pending || !texture.recorded) continue;
        destroy_buffer(s, texture.staging);
        texture.pending = false;
        texture.recorded = false;
    }
    s.in_flight_texture_keys.clear();
    if (!s.in_flight_presents) {
        // A world-only frame: nothing new to show.
        s.frame_in_flight = false;
        return false;
    }
    if (s.in_flight_direct) {
        // Already on screen through the swapchain: nothing to read back.
        ++s.report.game_frames;
        s.report.game_frame_vblank = s.in_flight_vblank;
        s.frame_in_flight = false;
        return true;
    }
    const std::uint64_t copy_start = steady_ns();
    Buffer &readback = s.readbacks[s.in_flight_readback];
    if (!readback.coherent) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = readback.memory;
        range.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(s.device, 1u, &range);
    }
    s.frame_view = static_cast<const std::byte *>(readback.mapped);
    g_frame_timing.copy_ns += steady_ns() - copy_start;
    ++s.report.game_frames;
    s.report.game_frame_readback_bytes = s.frame_bytes;
    s.report.game_frame_vblank = s.in_flight_vblank;
    s.frame_in_flight = false;
    return true;
}

bool prepare_color_frame(std::uint64_t vblank, FrameJob &job) noexcept;
bool record_and_submit_frame(FrameJob &job) noexcept;

// Waits until the render thread has submitted everything handed to it; the
// game thread then owns the queue, the command pool and the swapchain again.
void wait_render_idle(VulkanPreview &s) {
    RenderWorker &w = render_worker();
    if (!w.thread.joinable()) return;
    std::unique_lock lock(w.mutex);
    w.cv.wait(lock, [&] { return !w.pending && !w.busy; });
    s.report.missing_texture_draw_calls += w.stats.missing_texture;
    s.report.fogged_game_draw_calls += w.stats.fogged;
    s.report.depth_tested_game_draw_calls += w.stats.depth_tested;
    s.report.depth_writing_game_draw_calls += w.stats.depth_writing;
    w.stats = {};
}

void render_thread_main() {
    RenderWorker &w = render_worker();
    for (;;) {
        FrameJob job;
        {
            std::unique_lock lock(w.mutex);
            w.cv.wait(lock, [&] { return w.pending || w.stop; });
            if (!w.pending) return;
            job = std::move(w.job);
            w.pending = false;
            w.busy = true;
        }
        (void)record_and_submit_frame(job);
        {
            std::lock_guard lock(w.mutex);
            w.stats.missing_texture += job.stats.missing_texture;
            w.stats.fogged += job.stats.fogged;
            w.stats.depth_tested += job.stats.depth_tested;
            w.stats.depth_writing += job.stats.depth_writing;
            w.busy = false;
        }
        w.cv.notify_all();
    }
}

void dispatch_frame(FrameJob &&job) {
    RenderWorker &w = render_worker();
    if (!w.thread.joinable()) {
        w.stop = false;
        w.thread = std::thread(&render_thread_main);
        pthread_setname_np(w.thread.native_handle(), "VCSRender");
    }
    {
        std::lock_guard lock(w.mutex);
        w.job = std::move(job);
        w.pending = true;
    }
    w.cv.notify_all();
}

namespace {
void stop_render_thread() {
    RenderWorker &w = render_worker();
    if (!w.thread.joinable()) return;
    {
        std::lock_guard lock(w.mutex);
        w.stop = true;
    }
    w.cv.notify_all();
    w.thread.join();
    std::lock_guard lock(w.mutex);
    w.stop = false;
    w.pending = false;
    w.busy = false;
    w.stats = {};
}
} // namespace

namespace {
std::atomic<bool> g_image_options_dirty{false};

// Graphics options changed in the menu, applied between two frames with the
// GPU idle: only what the change touches is rebuilt, so there is no restart.
void apply_image_options(VulkanPreview &s) {
    const RenderingConfiguration &rendering = vcs_configuration().rendering;
    wait_render_idle(s);
    wait_in_flight(s);
    vkDeviceWaitIdle(s.device);

    // Filtering lives in each texture's descriptor: drop the cache and the
    // samplers; textures are decoded again as they are drawn.
    const float anisotropy = std::min(static_cast<float>(rendering.anisotropic_filtering),
                                      s.max_anisotropy);
    if (rendering.texture_filter != s.texture_filter || anisotropy != s.anisotropy ||
        rendering.mipmaps != s.mipmaps) {
        s.texture_filter = rendering.texture_filter;
        s.mipmaps = rendering.mipmaps;
        s.anisotropy = std::max(1.0f, anisotropy);
        for (auto &[key, texture] : s.textures) destroy_texture(s, texture);
        s.textures.clear();
        s.texture_bytes = 0u;
        s.pending_texture_keys.clear();
        s.in_flight_texture_keys.clear();
        for (VkSampler &sampler : s.texture_samplers) {
            if (sampler != VK_NULL_HANDLE) vkDestroySampler(s.device, sampler, nullptr);
            sampler = VK_NULL_HANDLE;
        }
    }

    // MSAA: new targets, scene pass and pipelines.
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(s.physical, &properties);
    const VkSampleCountFlags counts = properties.limits.framebufferColorSampleCounts &
                                      properties.limits.framebufferDepthSampleCounts;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    for (VkSampleCountFlagBits candidate : {VK_SAMPLE_COUNT_16_BIT, VK_SAMPLE_COUNT_8_BIT,
                                            VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT}) {
        if (rendering.msaa >= static_cast<std::uint32_t>(candidate) && (counts & candidate) != 0u) {
            samples = candidate;
            break;
        }
    }
    if (samples != s.samples) {
        for (VkPipeline &pipeline : s.pipelines) {
            if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(s.device, pipeline, nullptr);
            pipeline = VK_NULL_HANDLE;
        }
        vkDestroyFramebuffer(s.device, s.framebuffer, nullptr);
        vkDestroyFramebuffer(s.device, s.world_framebuffer, nullptr);
        vkDestroyRenderPass(s.device, s.render_pass, nullptr);
        vkDestroyImageView(s.device, s.depth_view, nullptr);
        vkDestroyImage(s.device, s.depth, nullptr);
        vkFreeMemory(s.device, s.depth_memory, nullptr);
        if (s.msaa_color_view != VK_NULL_HANDLE) vkDestroyImageView(s.device, s.msaa_color_view, nullptr);
        if (s.msaa_color != VK_NULL_HANDLE) vkDestroyImage(s.device, s.msaa_color, nullptr);
        if (s.msaa_color_memory != VK_NULL_HANDLE) vkFreeMemory(s.device, s.msaa_color_memory, nullptr);
        s.framebuffer = s.world_framebuffer = VK_NULL_HANDLE;
        s.render_pass = VK_NULL_HANDLE;
        s.depth = VK_NULL_HANDLE;
        s.depth_view = VK_NULL_HANDLE;
        s.depth_memory = VK_NULL_HANDLE;
        s.msaa_color = VK_NULL_HANDLE;
        s.msaa_color_view = VK_NULL_HANDLE;
        s.msaa_color_memory = VK_NULL_HANDLE;
        s.samples = samples;
        const bool rebuilt = create_depth_image(s) &&
            (samples == VK_SAMPLE_COUNT_1_BIT || create_msaa_color_image(s)) &&
            create_scene_pass(s) && create_scene_pipelines(s);
        if (!rebuilt) {
            // Should not happen; without a scene pass the GPU renderer is gone.
            __android_log_print(ANDROID_LOG_ERROR, "VCSVulkan", "MSAA change failed; GPU renderer stopped");
            s.enabled = false;
            return;
        }
    }

    // Post-processing: rebuilt with the swapchain on the next present.
    const bool fsr = rendering.upscaler == Upscaler::Fsr;
    const float sharpness = rendering.sharpening == 0u ? 0.0f
        : std::exp2(-2.0f * (1.0f - static_cast<float>(rendering.sharpening) / 100.0f));
    if (rendering.fxaa != s.post_fxaa || fsr != s.post_fsr || sharpness != s.post_sharpness) {
        destroy_swapchain(s, false);
        destroy_post_resources(s);
        s.post_enabled = false;
        create_post_resources(s);
    }
    __android_log_print(ANDROID_LOG_INFO, "VCSVulkan",
        "image options applied: MSAA %ux, anisotropy %.0fx, texture filter %d, mipmaps %d, FXAA %d, upscaler %s, sharpness %.2f",
        static_cast<unsigned>(s.samples), s.anisotropy, static_cast<int>(s.texture_filter), s.mipmaps ? 1 : 0,
        s.post_fxaa ? 1 : 0, s.post_fsr ? "FSR" : "bilinear", s.post_sharpness);
}
} // namespace

bool ge_gpu_backend_finish_color_frame(std::uint64_t vblank) noexcept {
    VulkanPreview &s = state();
    // The previous frame has had a whole vblank of emulation to be recorded on
    // the render thread and drawn by the GPU; collect it, then hand this one
    // over and go on emulating while it is recorded, submitted and presented.
    drain_deferred();
    s.report.game_draw_calls += g_accumulate_stats.draw_calls;
    s.report.hw_transform_draw_calls += g_accumulate_stats.hw_draw_calls;
    s.report.game_vertices += g_accumulate_stats.vertices;
    s.report.hw_transform_vertices += g_accumulate_stats.hw_vertices;
    s.report.game_triangles += g_accumulate_stats.triangles;
    g_accumulate_stats = {};
    wait_render_idle(s);
    const bool frame_ready = s.enabled && collect_in_flight(s);
    FrameJob job;
    if (s.enabled && prepare_color_frame(vblank, job)) dispatch_frame(std::move(job));
    if (s.enabled && g_image_options_dirty.exchange(false, std::memory_order_acq_rel))
        apply_image_options(s);
    return frame_ready;
}

void ge_gpu_backend_request_image_options_reload() noexcept {
    g_image_options_dirty.store(true, std::memory_order_release);
}

namespace {
// ---------------------------------------------------------------------------
// Swapchain presenter. Frames go from the GPU straight to the app's window: the
// rendered image is blitted into a swapchain image and presented. Before, the
// game thread read every frame back (~4.7 MB at 1440x816) and copied it into
// the window through ANativeWindow_lock, ~4 ms of every frame. CPU frames
// (menus, loading screens) are uploaded and scaled into the same swapchain,
// since a window connected to Vulkan cannot be locked by the CPU. The window
// comes from display_window_android (UI thread); all of this runs on the game
// thread. Any failure falls back to the readback path.

void destroy_swapchain(VulkanPreview &s, bool with_surface) {
    if (s.device != VK_NULL_HANDLE) vkDeviceWaitIdle(s.device);
    s.upload_pending = false;
    for (VkSemaphore semaphore : s.present_semaphores)
        if (semaphore != VK_NULL_HANDLE) vkDestroySemaphore(s.device, semaphore, nullptr);
    s.present_semaphores.clear();
    for (VkSemaphore &semaphore : s.acquire_semaphores) {
        if (semaphore != VK_NULL_HANDLE) vkDestroySemaphore(s.device, semaphore, nullptr);
        semaphore = VK_NULL_HANDLE;
    }
    destroy_post_swapchain_resources(s);
    s.post_output = {};
    if (s.swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(s.device, s.swapchain, nullptr);
    s.swapchain = VK_NULL_HANDLE;
    g_swapchain_active.store(false, std::memory_order_release);
    s.swapchain_images.clear();
    if (with_surface) {
        if (s.surface != VK_NULL_HANDLE) vkDestroySurfaceKHR(s.instance, s.surface, nullptr);
        s.surface = VK_NULL_HANDLE;
        if (s.surface_window != nullptr) ANativeWindow_release(s.surface_window);
        s.surface_window = nullptr;
    }
}

bool create_swapchain(VulkanPreview &s) {
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(s.physical, s.queue_family, s.surface, &supported);
    VkSurfaceCapabilitiesKHR caps{};
    if (!supported ||
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s.physical, s.surface, &caps) != VK_SUCCESS)
        return false;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((caps.supportedUsageFlags & usage) != usage) return false;
    // Post-processing draws into the swapchain images at the panel's size.
    const bool post = s.post_enabled &&
        (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u;
    if (post) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    std::uint32_t format_count = 0u;
    vkGetPhysicalDeviceSurfaceFormatsKHR(s.physical, s.surface, &format_count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(format_count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(s.physical, s.surface, &format_count, formats.data());
    if (formats.empty()) return false;
    VkSurfaceFormatKHR chosen = formats[0];
    for (VkFormat wanted : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}) {
        const auto found = std::find_if(formats.begin(), formats.end(),
            [&](const VkSurfaceFormatKHR &f) { return f.format == wanted; });
        if (found != formats.end()) { chosen = *found; break; }
    }
    // The frame's own size; the compositor scales it to the screen, exactly as
    // it did the CPU-filled window buffer. Post-processing scales it itself, to
    // the panel's size.
    std::uint32_t wanted_width = s.display_width, wanted_height = s.display_height;
    if (post) {
        const DisplaySurfaceDimensions panel =
            resolve_display_surface_dimensions(vcs_configuration().display);
        if (panel.width >= kWidth && panel.height >= kHeight) {
            wanted_width = panel.width;
            wanted_height = panel.height;
        }
    }
    const VkExtent2D extent{
        std::clamp(wanted_width, caps.minImageExtent.width, caps.maxImageExtent.width),
        std::clamp(wanted_height, caps.minImageExtent.height, caps.maxImageExtent.height)};
    std::uint32_t images = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount != 0u) images = std::min(images, caps.maxImageCount);
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    for (VkCompositeAlphaFlagBitsKHR candidate :
         {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
          VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR}) {
        if ((caps.supportedCompositeAlpha & candidate) != 0u) { alpha = candidate; break; }
    }
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = s.surface;
    info.minImageCount = images;
    info.imageFormat = chosen.format;
    info.imageColorSpace = chosen.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1u;
    info.imageUsage = usage;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // The compositor rotates when the display needs it, as for the CPU path.
    info.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0u
        ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    info.compositeAlpha = alpha;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;  // always available, never tears
    info.clipped = VK_TRUE;
    VkResult result = vkCreateSwapchainKHR(s.device, &info, nullptr, &s.swapchain);
    if (result != VK_SUCCESS) { log_error("vkCreateSwapchainKHR", result); s.swapchain = VK_NULL_HANDLE; return false; }
    std::uint32_t count = 0u;
    vkGetSwapchainImagesKHR(s.device, s.swapchain, &count, nullptr);
    s.swapchain_images.resize(count);
    vkGetSwapchainImagesKHR(s.device, s.swapchain, &count, s.swapchain_images.data());
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    s.present_semaphores.assign(count, VK_NULL_HANDLE);
    for (VkSemaphore &item : s.present_semaphores)
        if (vkCreateSemaphore(s.device, &semaphore, nullptr, &item) != VK_SUCCESS) return false;
    for (VkSemaphore &item : s.acquire_semaphores)
        if (vkCreateSemaphore(s.device, &semaphore, nullptr, &item) != VK_SUCCESS) return false;
    s.swapchain_format = chosen.format;
    s.swapchain_extent = extent;
    s.acquire_index = 0u;
    s.post_output = {};
    if (post) {
        if (create_post_swapchain_resources(s)) {
            s.post_output = extent;
        } else {
            __android_log_print(ANDROID_LOG_WARN, "VCSVulkan", "post-processing swapchain setup failed");
            destroy_post_swapchain_resources(s);
        }
    }
    g_swapchain_active.store(true, std::memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, "VCSVulkan",
        "presenting through a swapchain: %ux%u, format %d, %u images%s", extent.width,
        extent.height, static_cast<int>(chosen.format), count,
        s.post_output.width != 0u ? ", post-processed" : "");
    return true;
}

// Picks up a new window from the UI thread and (re)creates the swapchain.
// False: no window, or Vulkan cannot present to it - use the CPU path.
bool ensure_swapchain(VulkanPreview &s) {
    if (!s.enabled || !s.swapchain_supported) return false;
    ANativeWindow *window = nullptr;
    if (display_window_surface_changed(s.window_generation, window)) {
        destroy_swapchain(s, true);
        s.surface_window = window;
        if (window != nullptr) {
            VkAndroidSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
            info.window = window;
            const VkResult result = vkCreateAndroidSurfaceKHR(s.instance, &info, nullptr, &s.surface);
            if (result != VK_SUCCESS) {
                log_error("vkCreateAndroidSurfaceKHR", result);
                s.surface = VK_NULL_HANDLE;
            }
        }
    }
    if (s.surface == VK_NULL_HANDLE) return false;
    if (s.swapchain != VK_NULL_HANDLE && !s.swapchain_dirty) return true;
    destroy_swapchain(s, false);
    s.swapchain_dirty = false;
    if (create_swapchain(s)) return true;
    // Not presentable: give the window back to the CPU path until it changes.
    destroy_swapchain(s, true);
    return false;
}

bool acquire_swapchain_image(VulkanPreview &s, std::uint32_t &image, VkSemaphore &acquired) {
    acquired = s.acquire_semaphores[s.acquire_index];
    const VkResult result = vkAcquireNextImageKHR(s.device, s.swapchain, 100'000'000ull,
                                                  acquired, VK_NULL_HANDLE, &image);
    // SUBOPTIMAL is Android saying the swapchain's size or transform differs
    // from the window's. That is deliberate here (the compositor scales the
    // frame, as it did the CPU-filled buffer), and rebuilding cannot change it,
    // so it is success, not a reason to recreate.
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
        s.acquire_index = (s.acquire_index + 1u) % static_cast<std::uint32_t>(s.acquire_semaphores.size());
        return true;
    }
    if (result == VK_ERROR_SURFACE_LOST_KHR) destroy_swapchain(s, true);  // wait for a new window
    else s.swapchain_dirty = true;  // out of date, timeout: rebuild and drop this frame
    return false;
}

// Scales `source` (TRANSFER_SRC_OPTIMAL) onto the whole swapchain image.
void record_swapchain_blit(VulkanPreview &s, VkCommandBuffer command, VkImage source,
                           std::uint32_t width, std::uint32_t height, std::uint32_t image) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0u;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = s.swapchain_images[image];
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(width), static_cast<std::int32_t>(height), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    blit.dstOffsets[1] = {static_cast<std::int32_t>(s.swapchain_extent.width),
                          static_cast<std::int32_t>(s.swapchain_extent.height), 1};
    const bool same_size = width == s.swapchain_extent.width && height == s.swapchain_extent.height;
    vkCmdBlitImage(command, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   s.swapchain_images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit,
                   same_size ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0u;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u, 0u, nullptr, 0u, nullptr,
                         1u, &barrier);
}

void present_swapchain_image(VulkanPreview &s, std::uint32_t image) {
    VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    info.waitSemaphoreCount = 1u;
    info.pWaitSemaphores = &s.present_semaphores[image];
    info.swapchainCount = 1u;
    info.pSwapchains = &s.swapchain;
    info.pImageIndices = &image;
    const VkResult result = vkQueuePresentKHR(s.queue, &info);
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
        display_window_note_frame_presented();  // the first frame tells the app the game is up
    if (result == VK_SUCCESS) {
        ++s.direct_presents;
    } else if (result == VK_SUBOPTIMAL_KHR) {
        ++s.direct_presents;  // see acquire_swapchain_image
    } else if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        s.swapchain_dirty = true;
    } else if (result == VK_ERROR_SURFACE_LOST_KHR) {
        destroy_swapchain(s, true);
    } else {
        log_error("vkQueuePresentKHR", result);
        s.swapchain_dirty = true;
    }
}

bool ensure_upload_resources(VulkanPreview &s, std::uint32_t width, std::uint32_t height) {
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4u;
    if (s.upload.handle == VK_NULL_HANDLE || s.upload.size < bytes) {
        destroy_buffer(s, s.upload);
        if (!create_buffer(s, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, s.upload)) return false;
    }
    if (s.upload_image == VK_NULL_HANDLE || s.upload_width != width || s.upload_height != height) {
        if (s.upload_image != VK_NULL_HANDLE) vkDestroyImage(s.device, s.upload_image, nullptr);
        if (s.upload_image_memory != VK_NULL_HANDLE) vkFreeMemory(s.device, s.upload_image_memory, nullptr);
        s.upload_image = VK_NULL_HANDLE;
        s.upload_image_memory = VK_NULL_HANDLE;
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {width, height, 1u};
        image.mipLevels = 1u;
        image.arrayLayers = 1u;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(s.device, &image, nullptr, &s.upload_image) != VK_SUCCESS) {
            s.upload_image = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(s.device, s.upload_image, &requirements);
        std::uint32_t type = memory_type(s.physical, requirements.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) type = memory_type(s.physical, requirements.memoryTypeBits, 0u);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        if (type == UINT32_MAX ||
            vkAllocateMemory(s.device, &allocation, nullptr, &s.upload_image_memory) != VK_SUCCESS ||
            vkBindImageMemory(s.device, s.upload_image, s.upload_image_memory, 0u) != VK_SUCCESS)
            return false;
        s.upload_width = width;
        s.upload_height = height;
    }
    if (s.upload_command == VK_NULL_HANDLE) {
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = s.command_pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1u;
        if (vkAllocateCommandBuffers(s.device, &allocate, &s.upload_command) != VK_SUCCESS) {
            s.upload_command = VK_NULL_HANDLE;
            return false;
        }
    }
    if (s.upload_fence == VK_NULL_HANDLE) {
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(s.device, &fence, nullptr, &s.upload_fence) != VK_SUCCESS) {
            s.upload_fence = VK_NULL_HANDLE;
            return false;
        }
    }
    return true;
}

void destroy_upload_resources(VulkanPreview &s) {
    destroy_buffer(s, s.upload);
    if (s.upload_image != VK_NULL_HANDLE) vkDestroyImage(s.device, s.upload_image, nullptr);
    if (s.upload_image_memory != VK_NULL_HANDLE) vkFreeMemory(s.device, s.upload_image_memory, nullptr);
    if (s.upload_fence != VK_NULL_HANDLE) vkDestroyFence(s.device, s.upload_fence, nullptr);
    s.upload_image = VK_NULL_HANDLE;
    s.upload_image_memory = VK_NULL_HANDLE;
    s.upload_fence = VK_NULL_HANDLE;
    s.upload_command = VK_NULL_HANDLE;  // freed with the command pool
    s.upload_width = s.upload_height = 0u;
}
} // namespace

// Game thread: picks this frame's batches, resolves their textures and the
// uploads to record, and hands over the vertex/index pair. False: nothing to draw.
bool prepare_color_frame(std::uint64_t vblank, FrameJob &job) noexcept {
    const std::uint64_t finish_start = steady_ns();
    struct FinishTimer {
        std::uint64_t start;
        ~FinishTimer() { g_frame_timing.finish_ns += steady_ns() - start; ++g_frame_timing.frames; }
    } finish_timer{finish_start};
    VulkanPreview &s = state();
    s.report.software_fallback_frame = s.software_menu_active;
    if (!s.enabled || s.batches.empty()) {
        s.frame_has_scene = false;
        return false;
    }
    const bool has_scene_draws = std::any_of(s.batches.begin(), s.batches.end(),
        [](const DrawBatch &batch) {
            return !batch.draw.through && !batch.draw.clear_mode;
        });
    if (s.authoritative && vblank % 120u == 0u) {
        struct TargetCount { std::uint32_t address{}; unsigned world{}; unsigned through{}; };
        std::array<TargetCount, 4> targets{};
        unsigned world_textured = 0u;
        unsigned world_missing_texture = 0u;
        for (const DrawBatch &batch : s.batches) {
            const auto address = batch.draw.framebuffer_address & 0x001FFFF0u;
            if (address == s.world_framebuffer_address && !batch.draw.through &&
                batch.draw.texture_enabled) {
                if (batch.textured) ++world_textured;
                else ++world_missing_texture;
            }
            auto it = std::find_if(targets.begin(), targets.end(),
                [address](const TargetCount &target) {
                    return target.address == address;
                });
            if (it == targets.end()) {
                it = std::find_if(targets.begin(), targets.end(),
                    [](const TargetCount &target) { return target.address == 0u; });
                if (it == targets.end()) continue;
                it->address = address;
            }
            if (batch.draw.through) ++it->through;
            else ++it->world;
        }
        std::array<std::uint32_t, 4> display_textures{};
        unsigned display_texture_count = 0u;
        for (const DrawBatch &batch : s.batches) {
            if ((batch.draw.framebuffer_address & 0x001FFFF0u) != s.display_framebuffer ||
                !batch.draw.texture_enabled) continue;
            const std::uint32_t texture = batch.draw.texture_address & 0x001FFFF0u;
            if (std::find(display_textures.begin(), display_textures.end(), texture) !=
                display_textures.end()) continue;
            if (display_texture_count < display_textures.size())
                display_textures[display_texture_count++] = texture;
        }
        __android_log_print(ANDROID_LOG_INFO, "VCSVulkan",
            "vblank=%llu display=%05x targets=%05x:%u/%u,%05x:%u/%u,%05x:%u/%u,%05x:%u/%u textures=%05x,%05x,%05x,%05x world_textured=%u world_missing=%u uploads=%llu hits=%llu menu=%d",
            static_cast<unsigned long long>(vblank), s.display_framebuffer,
            targets[0].address, targets[0].world, targets[0].through,
            targets[1].address, targets[1].world, targets[1].through,
            targets[2].address, targets[2].world, targets[2].through,
            targets[3].address, targets[3].world, targets[3].through,
            display_textures[0], display_textures[1], display_textures[2],
            display_textures[3],
            world_textured, world_missing_texture,
            static_cast<unsigned long long>(s.report.decoded_texture_uploads),
            static_cast<unsigned long long>(s.report.texture_cache_hits),
            s.software_menu_active ? 1 : 0);
        const ExtentDiagnostics &d = g_extent_diag;
        __android_log_print(ANDROID_LOG_INFO, "VCSVulkan",
            "extent world=%05x max_xy=%.1f,%.1f scissor=%d,%d stride=%u | feedback tex=%ux%u max_uv=%.1f,%.1f max_xy=%.1f,%.1f",
            s.world_framebuffer_address, d.world_max_x, d.world_max_y,
            d.world_scissor_x1, d.world_scissor_y1, d.world_stride,
            d.feedback_texture_width, d.feedback_texture_height,
            d.feedback_max_u, d.feedback_max_v, d.feedback_max_x, d.feedback_max_y);
        g_extent_diag = {};
        const FrameTiming &t = g_frame_timing;
        if (t.frames != 0u)
            __android_log_print(ANDROID_LOG_INFO, "VCSVulkan",
                "timing per GPU frame: finish=%.2fms (gpu wait=%.2fms, readback copy=%.2fms) over %llu frames",
                t.finish_ns / 1e6 / t.frames, t.wait_ns / 1e6 / t.frames, t.copy_ns / 1e6 / t.frames,
                static_cast<unsigned long long>(t.frames));
        g_frame_timing = {};
    }
    // Batches keep their offsets into s.vertices, which is uploaded whole in
    // one copy. Gathering each selected batch into a second vector first cost
    // an extra copy of every vertex (and its allocations) on every frame.
    std::vector<DrawBatch *> world_batches;
    std::vector<DrawBatch *> display_batches;
    try {
        // Pointers into s.batches, which moves to the job whole (its buffer, and
        // so the pointers, stay valid): copying every ~600-byte batch into the
        // two pass lists was a measurable part of the frame.
        const auto select_target = [&](std::uint32_t address,
                                       std::vector<DrawBatch *> &output) {
            output.reserve(s.batches.size());
            for (DrawBatch &batch : s.batches) {
                if ((batch.draw.framebuffer_address & 0x001FFFF0u) != address)
                    continue;
                output.push_back(&batch);
            }
        };
        const bool display_has_draws = std::any_of(s.batches.begin(), s.batches.end(),
            [&](const DrawBatch &batch) {
                return (batch.draw.framebuffer_address & 0x001FFFF0u) == s.display_framebuffer;
            });
        if (has_scene_draws || display_has_draws) {
            // Gameplay, and the 2D screens built the same way - save prompts,
            // "continue game", mission titles: drawn into the world surface and
            // composited into the display. Both passes, or the interface drawn
            // into the world surface is lost and the screen stays black while
            // the game waits for an answer to a prompt nobody can see.
            if (s.authoritative && s.world_framebuffer_address != 0u &&
                s.world_framebuffer_address != s.display_framebuffer)
                select_target(s.world_framebuffer_address, world_batches);
            select_target(s.display_framebuffer, display_batches);
        } else {
            // Nothing drawn into the displayed surface: a menu double-buffering
            // between two surfaces every vblank, so the one being displayed is
            // not the one just drawn. Present whichever received the draws.
            std::uint32_t best = s.display_framebuffer;
            std::size_t best_count = 0u;
            for (const DrawBatch &candidate : s.batches) {
                const std::uint32_t address = candidate.draw.framebuffer_address & 0x001FFFF0u;
                std::size_t count = 0u;
                for (const DrawBatch &other : s.batches)
                    if ((other.draw.framebuffer_address & 0x001FFFF0u) == address) ++count;
                if (count > best_count) { best = address; best_count = count; }
            }
            select_target(best, display_batches);
        }
    } catch (...) {
        s.vertices.clear();
        s.indices.clear();
        s.batches.clear();
        return false;
    }
    // The vertices and indices are already in s.vertex_buffers/index_buffers
    // [frame_slot]; the next frame switches to the other pair after submit.
    const std::size_t vertex_bytes = s.vertices.size() * sizeof(GeGpuVertex);
    s.vertices.clear();
    s.indices.clear();
    job.batches = std::move(s.batches);
    s.batches.clear();
    s.batches.reserve(job.batches.size());
    s.frame_has_scene = false;
    s.composited_last_frame = !world_batches.empty();
    // A vblank can draw the world without composing it: LCS renders the world
    // on one vblank and composites it into the display on the next, where VCS
    // does both at once. That world still has to reach the GPU image the next
    // composition samples -- dropping it (as this used to) composed an empty
    // world, and LCS showed a black screen. Such a frame renders the world
    // pass only and presents nothing.
    const bool presents = !display_batches.empty();
    if (vertex_bytes == 0u || (!presents && world_batches.empty()) ||
        vertex_bytes > kVertexCapacity) return false;
    // Menus are rendered here too. They used to be handed back to the software
    // rasterizer after two 2D-only frames, but the CPU raster of the surface
    // the menu draws into is skipped while the GPU owns it - so the picture
    // switched between a GPU frame and a half-painted guest framebuffer
    // (garbled menu text, unstable pause menu), and at 480x272 stretched to
    // the panel. Drawing them on the GPU keeps one source, in HD, with the
    // same widescreen HUD correction as gameplay.
    (void)has_scene_draws;
    s.consecutive_2d_frames = 0u;
    s.software_menu_active = false;
    s.report.software_fallback_frame = false;
    for (std::vector<DrawBatch *> *list : {&world_batches, &display_batches}) {
        for (DrawBatch *batch : *list) {
            if (!batch->textured) continue;
            const auto texture = s.textures.find(batch->texture_key);
            batch->texture_cached = texture != s.textures.end();
            batch->descriptor = batch->texture_cached ? texture->second.descriptor : VK_NULL_HANDLE;
        }
    }
    try {
        for (const std::uint64_t key : s.pending_texture_keys) {
            const auto found = s.textures.find(key);
            if (found == s.textures.end()) continue;
            Texture &texture = found->second;
            if (!texture.pending || texture.recorded) continue;
            texture.recorded = true;
            job.uploads.push_back({texture.image, texture.staging_source, texture.staging_offset,
                                   texture.width, texture.height, texture.levels});
            s.in_flight_texture_keys.push_back(key);
        }
        s.pending_texture_keys.clear();
    } catch (...) {
        return false;
    }
    job.vblank = vblank;
    job.presents = presents;
    job.slot = s.frame_slot;
    job.world_batches = std::move(world_batches);
    job.display_batches = std::move(display_batches);
    // The next frame is built in the other vertex/index pair. Its previous user
    // was collected (fence waited) before this frame was prepared.
    s.frame_slot ^= 1u;
    attach_frame_buffers(s);
    return true;
}

// Render thread (or inline): records, submits and presents a prepared frame.
// Touches only Vulkan objects and the job, never the texture cache or report.
bool record_and_submit_frame(FrameJob &job) noexcept {
    VulkanPreview &s = state();
    const std::uint64_t vblank = job.vblank;
    const bool presents = job.presents;
    const std::vector<DrawBatch *> &world_batches = job.world_batches;
    const std::vector<DrawBatch *> &display_batches = job.display_batches;
    // The window-upload command buffer comes from the same pool; it must not be
    // pending when the pool is reset.
    if (s.upload_pending) {
        vkWaitForFences(s.device, 1u, &s.upload_fence, VK_TRUE, UINT64_MAX);
        s.upload_pending = false;
    }
    VkResult result = vkResetCommandPool(s.device, s.command_pool, 0u);
    if (result != VK_SUCCESS) { log_error("vkResetCommandPool", result); return false; }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = vkBeginCommandBuffer(s.command, &begin);
    if (result != VK_SUCCESS) { log_error("vkBeginCommandBuffer", result); return false; }
    record_texture_uploads(s, job.uploads);
    std::array<VkClearValue, 2> clear{};
    // VCS uses reversed PSP depth (GE_GREATER/GE_GEQUAL). Match the software
    // framebuffer and the established DX12 path: far depth clears to zero.
    clear[1].depthStencil.depth = 0.0f;
    VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    pass.renderPass = s.render_pass;
    pass.framebuffer = s.framebuffer;
    pass.renderArea = {{0, 0}, {s.display_width, s.display_height}};
    pass.clearValueCount = static_cast<std::uint32_t>(clear.size());
    pass.pClearValues = clear.data();
    const VkBuffer vertex_buffer = s.vertex_buffers[job.slot].handle;
    const VkDeviceSize offset = 0u;
    vkCmdBindVertexBuffers(s.command, 0u, 1u, &vertex_buffer, &offset);
    vkCmdBindIndexBuffer(s.command, s.index_buffers[job.slot].handle, 0u, VK_INDEX_TYPE_UINT32);
    // Each pass maps PSP screen coordinates onto its own surface: the world at
    // 512x320, the display at 480x272. Viewport, vertex scale and scissor limits
    // all follow the pass.
    std::uint32_t transform_count = 0u;
    const auto record_batches = [&](const std::vector<DrawBatch *> &batches,
                                    std::uint32_t width, std::uint32_t height,
                                    std::uint32_t physical_width,
                                    std::uint32_t physical_height) {
    const VkViewport viewport{0.0f, 0.0f, static_cast<float>(physical_width),
                              static_cast<float>(physical_height), 0.0f, 1.0f};
    vkCmdSetViewport(s.command, 0u, 1u, &viewport);
    const std::array<float, 4> scale{
        2.0f / static_cast<float>(width), 2.0f / static_cast<float>(height), -1.0f, -1.0f};
    vkCmdPushConstants(s.command, s.pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT,
                       0u, sizeof(scale), scale.data());
    vkCmdBindDescriptorSets(s.command, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipeline_layout,
                            1u, 1u, &s.transform_set, 0u, nullptr);
    std::uint32_t last_control_mode = UINT32_MAX;
    // State already set in this pass. A frame is ~1700 draws and most repeat
    // their neighbour's pipeline, texture, fog, alpha test and scissor; issuing
    // all of it again for every draw was ~10 driver calls per draw. Push
    // constants and descriptor sets stay bound across pipeline changes, since
    // every pipeline shares s.pipeline_layout.
    VkPipeline bound_pipeline = VK_NULL_HANDLE;
    VkDescriptorSet bound_descriptor = VK_NULL_HANDLE;
    std::array<std::uint32_t, 4> pushed_alpha{};
    std::array<float, 4> pushed_fog{};
    std::array<std::uint32_t, 4> pushed_texture_control{};
    std::array<float, 4> pushed_environment{};
    std::array<float, 4> pushed_blend_constants{};
    VkRect2D pushed_scissor{};
    bool alpha_valid = false, fog_valid = false, texture_valid = false;
    bool blend_constants_valid = false, scissor_valid = false;
    for (const DrawBatch *batch_pointer : batches) {
        const DrawBatch &batch = *batch_pointer;
        // A GE clear ignores texturing, alpha test, fog, blending and the depth
        // test: it paints its colour and, if asked, resets depth. Drawn with the
        // state the previous draw left behind, a clear after depth-tested
        // geometry was discarded -- LCS paints its sky with one, and the sky
        // came out black. Depth- or alpha-only clears are left to the pass,
        // which starts cleared; the pipelines have no colour-masked variant.
        GeGpuDrawDescriptor draw = batch.draw;
        {
            // Hardware transform: the rows depend on this pass's logical extent,
            // so they are built here, one slot per draw.
            std::array<std::uint32_t, 4> control{0u, 0u, 0u, 0u};
            if (batch.hardware && transform_count < kMaxHardwareTransforms) {
                auto *slots = static_cast<GpuTransform *>(s.transforms_gpu.mapped);
                slots[transform_count] = make_gpu_transform(batch, width, height);
                control = {1u, transform_count, 0u, 0u};
                ++transform_count;
            } else if (batch.hardware) {
                continue;   // out of slots this frame: drop rather than draw untransformed
            }
            if (control[0] != 0u || last_control_mode != 0u) {
                vkCmdPushConstants(s.command, s.pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT,
                                   80u, sizeof(control), control.data());
                last_control_mode = control[0];
            }
        }
        if (draw.clear_mode) {
            if (!draw.clear_color) continue;
            draw.texture_enabled = false;
            draw.alpha_test_enabled = false;
            draw.fog_enabled = false;
            draw.blend_enabled = false;
            draw.depth_test_enabled = draw.clear_depth;
            draw.depth_function = 1u;   // always
            draw.depth_write_enabled = draw.clear_depth;
        }
        const std::array<std::uint32_t, 4> alpha{
            draw.alpha_test_enabled ? 1u : 0u,
            draw.alpha_function, draw.alpha_reference,
            draw.alpha_mask};
        if (!alpha_valid || alpha != pushed_alpha) {
            vkCmdPushConstants(s.command, s.pipeline_layout, kFragmentPushStages,
                               48u, sizeof(alpha), alpha.data());
            pushed_alpha = alpha;
            alpha_valid = true;
        }
        const std::uint32_t fog_color = draw.fog_color;
        const std::array<float, 4> fog{
            static_cast<float>(fog_color & 0xFFu) / 255.0f,
            static_cast<float>((fog_color >> 8u) & 0xFFu) / 255.0f,
            static_cast<float>((fog_color >> 16u) & 0xFFu) / 255.0f,
            draw.fog_enabled ? 1.0f : 0.0f};
        if (!fog_valid || fog != pushed_fog) {
            vkCmdPushConstants(s.command, s.pipeline_layout, kFragmentPushStages,
                               64u, sizeof(fog), fog.data());
            pushed_fog = fog;
            fog_valid = true;
        }
        if (draw.fog_enabled) ++job.stats.fogged;
        const bool textured = !draw.clear_mode && (batch.framebuffer_feedback ||
            (batch.textured && batch.descriptor != VK_NULL_HANDLE));
        // A textured draw whose image is not resident (refused or evicted since
        // it was queued) is skipped rather than drawn untextured: missing for a
        // frame is far less visible than a block of its flat vertex colour.
        if (draw.texture_enabled && !textured) {
            ++job.stats.missing_texture;
            static unsigned logged_missing = 0u;
            if (logged_missing < 40u) {
                ++logged_missing;
                __android_log_print(ANDROID_LOG_INFO, "VCSVulkan",
                    "skip untextured target=%05x tex=%08x fmt=%u %ux%u bw=%u clut=%08x through=%d queued_textured=%d cached=%d",
                    draw.framebuffer_address & 0x001FFFF0u, draw.texture_address,
                    draw.texture_format, draw.texture_width, draw.texture_height,
                    draw.texture_buffer_width, draw.clut_address,
                    draw.through ? 1 : 0, batch.textured ? 1 : 0,
                    batch.texture_cached ? 1 : 0);
            }
            continue;
        }
        const std::uint32_t pipeline_index = draw.depth_test_enabled
            ? 2u + (draw.depth_function & 7u) * 4u +
                (draw.depth_write_enabled ? 2u : 0u) + (textured ? 1u : 0u)
            : (textured ? 1u : 0u);
        const std::uint32_t blend = blend_variant(batch.draw);
        const VkPipeline pipeline = s.pipelines[pipeline_index + blend * 34u];
        if (pipeline != bound_pipeline) {
            vkCmdBindPipeline(s.command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            bound_pipeline = pipeline;
        }
        if (blend == 3u) {
            const std::uint32_t fix = draw.blend_fix_source;
            const std::array<float, 4> constants{
                static_cast<float>(fix & 0xFFu) / 255.0f,
                static_cast<float>((fix >> 8u) & 0xFFu) / 255.0f,
                static_cast<float>((fix >> 16u) & 0xFFu) / 255.0f, 1.0f};
            if (!blend_constants_valid || constants != pushed_blend_constants) {
                vkCmdSetBlendConstants(s.command, constants.data());
                pushed_blend_constants = constants;
                blend_constants_valid = true;
            }
        }
        if (draw.depth_test_enabled) ++job.stats.depth_tested;
        if (draw.depth_write_enabled) ++job.stats.depth_writing;
        if (textured) {
            const VkDescriptorSet descriptor = batch.framebuffer_feedback
                ? s.world_descriptor : batch.descriptor;
            if (descriptor != bound_descriptor) {
                vkCmdBindDescriptorSets(s.command, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    s.pipeline_layout, 0u, 1u, &descriptor, 0u, nullptr);
                bound_descriptor = descriptor;
            }
            const std::array<std::uint32_t, 4> control{
                draw.texture_function, draw.texture_use_alpha ? 1u : 0u,
                draw.texture_double_color ? 1u : 0u, 0u};
            const std::uint32_t env = draw.texture_env;
            const std::array<float, 4> environment{
                static_cast<float>(env & 0xFFu) / 255.0f,
                static_cast<float>((env >> 8u) & 0xFFu) / 255.0f,
                static_cast<float>((env >> 16u) & 0xFFu) / 255.0f, 1.0f};
            if (!texture_valid || control != pushed_texture_control ||
                environment != pushed_environment) {
                vkCmdPushConstants(s.command, s.pipeline_layout, kFragmentPushStages,
                                   16u, sizeof(control), control.data());
                vkCmdPushConstants(s.command, s.pipeline_layout, kFragmentPushStages,
                                   32u, sizeof(environment), environment.data());
                pushed_texture_control = control;
                pushed_environment = environment;
                texture_valid = true;
            }
        }
        // Scissor arrives in PSP pixels; scale it onto the physical target.
        const auto sx = [&](std::int32_t value) {
            return static_cast<std::int32_t>(std::clamp<std::int64_t>(
                static_cast<std::int64_t>(value) * physical_width / width, 0, physical_width));
        };
        const auto sy = [&](std::int32_t value) {
            return static_cast<std::int32_t>(std::clamp<std::int64_t>(
                static_cast<std::int64_t>(value) * physical_height / height, 0, physical_height));
        };
        const std::int32_t x0 = sx(draw.scissor_x0);
        const std::int32_t y0 = sy(draw.scissor_y0);
        const std::int32_t x1 = sx(draw.scissor_x1 + 1);
        const std::int32_t y1 = sy(draw.scissor_y1 + 1);
        if (x1 <= x0 || y1 <= y0) continue;
        VkRect2D scissor{{x0, y0},
                         {static_cast<std::uint32_t>(x1 - x0),
                          static_cast<std::uint32_t>(y1 - y0)}};
        if (!scissor_valid || scissor.offset.x != pushed_scissor.offset.x ||
            scissor.offset.y != pushed_scissor.offset.y ||
            scissor.extent.width != pushed_scissor.extent.width ||
            scissor.extent.height != pushed_scissor.extent.height) {
            vkCmdSetScissor(s.command, 0u, 1u, &scissor);
            pushed_scissor = scissor;
            scissor_valid = true;
        }
        if (batch.indexed)
            vkCmdDrawIndexed(s.command, batch.index_count, 1u, batch.index_first, 0, 0u);
        else
            vkCmdDraw(s.command, batch.count, 1u, batch.first, 0u);
    }
    };
    if (!world_batches.empty()) {
        pass.framebuffer = s.world_framebuffer;
        pass.renderArea = {{0, 0}, {s.world_width, s.world_height}};
        vkCmdBeginRenderPass(s.command, &pass, VK_SUBPASS_CONTENTS_INLINE);
        record_batches(world_batches, kWorldWidth, kWorldHeight, s.world_width, s.world_height);
        vkCmdEndRenderPass(s.command);
        VkImageMemoryBarrier world_barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        world_barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        world_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        world_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        world_barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        world_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        world_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        world_barrier.image = s.world_color;
        world_barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        world_barrier.subresourceRange.levelCount = 1u;
        world_barrier.subresourceRange.layerCount = 1u;
        vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0u, 0u, nullptr, 0u, nullptr,
            1u, &world_barrier);
    }
    std::uint32_t swap_image = 0u;
    VkSemaphore acquired = VK_NULL_HANDLE;
    bool direct = false;
    if (presents) {
    pass.framebuffer = s.framebuffer;
    pass.renderArea = {{0, 0}, {s.display_width, s.display_height}};
    vkCmdBeginRenderPass(s.command, &pass, VK_SUBPASS_CONTENTS_INLINE);
    record_batches(display_batches, kWidth, kHeight, s.display_width, s.display_height);
    vkCmdEndRenderPass(s.command);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = s.color;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1u;
    barrier.subresourceRange.layerCount = 1u;
    vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
    direct = ensure_swapchain(s) && acquire_swapchain_image(s, swap_image, acquired);
    if (direct) {
        if (s.post_output.width != 0u && swap_image < s.swapchain_framebuffers.size())
            record_post_chain(s, s.command, swap_image);
        else
            record_swapchain_blit(s, s.command, s.color, s.display_width, s.display_height, swap_image);
    } else {
    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1u;
    copy.imageExtent = {s.display_width, s.display_height, 1u};
    // Into the readback the window is not reading from (see readbacks).
    s.in_flight_readback = s.readback_next;
    s.readback_next ^= 1u;
    const Buffer &readback = s.readbacks[s.in_flight_readback];
    vkCmdCopyImageToBuffer(s.command, s.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           readback.handle, 1u, &copy);
    VkBufferMemoryBarrier host_read{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    host_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host_read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host_read.buffer = readback.handle;
    host_read.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
        0u, 0u, nullptr, 1u, &host_read, 0u, nullptr);
    }
    }
    result = vkEndCommandBuffer(s.command);
    if (result != VK_SUCCESS) { log_error("vkEndCommandBuffer", result); return false; }
    result = vkResetFences(s.device, 1u, &s.fence);
    if (result != VK_SUCCESS) { log_error("vkResetFences", result); return false; }
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1u;
    submit.pCommandBuffers = &s.command;
    // The blit writes the image at transfer, the post chain at colour output.
    const VkPipelineStageFlags acquire_stage =
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (direct) {
        submit.waitSemaphoreCount = 1u;
        submit.pWaitSemaphores = &acquired;
        submit.pWaitDstStageMask = &acquire_stage;
        submit.signalSemaphoreCount = 1u;
        submit.pSignalSemaphores = &s.present_semaphores[swap_image];
    }
    result = vkQueueSubmit(s.queue, 1u, &submit, s.fence);
    if (result != VK_SUCCESS) { log_error("vkQueueSubmit", result); return false; }
    if (direct) present_swapchain_image(s, swap_image);
    s.frame_in_flight = true;
    s.in_flight_presents = presents;
    s.in_flight_direct = direct;
    s.fence_waited = false;
    s.in_flight_vblank = vblank;
    // VulkanPreview is an explicit visual-inspection mode. The software GE is
    // still updating PSP memory, so a failed or missing GPU frame can fall
    // back to that reference image without losing game state.
    return true;
}

bool ge_gpu_backend_copy_game_frame_rgba(std::span<std::byte> destination) noexcept {
    const auto &s = state();
    if (s.frame_view == nullptr || destination.size() < s.frame_bytes) return false;
    std::memcpy(destination.data(), s.frame_view, s.frame_bytes);
    return true;
}
bool ge_gpu_backend_presents_directly() noexcept {
    return g_swapchain_active.load(std::memory_order_acquire);
}

bool ge_gpu_backend_present_rgba(const std::byte *pixels, std::uint32_t width,
                                 std::uint32_t height) noexcept {
    VulkanPreview &s = state();
    wait_render_idle(s);  // the swapchain, queue and command pool are the render thread's
    if (pixels == nullptr || width == 0u || height == 0u || !ensure_swapchain(s)) return false;
    // The window belongs to the swapchain now: from here on a frame that cannot
    // be shown is dropped, never handed to ANativeWindow_lock.
    if (s.upload_pending) {
        vkWaitForFences(s.device, 1u, &s.upload_fence, VK_TRUE, UINT64_MAX);
        s.upload_pending = false;
    }
    if (!ensure_upload_resources(s, width, height)) return true;
    std::memcpy(s.upload.mapped, pixels, static_cast<std::size_t>(width) * height * 4u);
    std::uint32_t image = 0u;
    VkSemaphore acquired = VK_NULL_HANDLE;
    if (!acquire_swapchain_image(s, image, acquired)) return true;
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkResetCommandBuffer(s.upload_command, 0u);
    vkBeginCommandBuffer(s.upload_command, &begin);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0u;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = s.upload_image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    vkCmdPipelineBarrier(s.upload_command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    copy.imageExtent = {width, height, 1u};
    vkCmdCopyBufferToImage(s.upload_command, s.upload.handle, s.upload_image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(s.upload_command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
    record_swapchain_blit(s, s.upload_command, s.upload_image, width, height, image);
    vkEndCommandBuffer(s.upload_command);
    vkResetFences(s.device, 1u, &s.upload_fence);
    const VkPipelineStageFlags acquire_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1u;
    submit.pWaitSemaphores = &acquired;
    submit.pWaitDstStageMask = &acquire_stage;
    submit.commandBufferCount = 1u;
    submit.pCommandBuffers = &s.upload_command;
    submit.signalSemaphoreCount = 1u;
    submit.pSignalSemaphores = &s.present_semaphores[image];
    const VkResult result = vkQueueSubmit(s.queue, 1u, &submit, s.upload_fence);
    if (result != VK_SUCCESS) {
        log_error("vkQueueSubmit (window upload)", result);
        s.swapchain_dirty = true;
        return true;
    }
    s.upload_pending = true;
    present_swapchain_image(s, image);
    return true;
}
std::uint32_t ge_gpu_backend_owned_framebuffer() noexcept {
    const auto &s = state();
    return s.enabled && s.authoritative && !s.software_menu_active
        ? s.world_framebuffer_address : 0u;
}
std::uint32_t ge_gpu_backend_display_framebuffer() noexcept { return state().display_framebuffer; }
std::span<const std::byte> ge_gpu_backend_game_frame_rgba() noexcept {
    // Valid until the next collected frame: the GPU only ever writes the other
    // readback buffer while this one is shown.
    const auto &s = state();
    if (s.frame_view == nullptr) return {};
    return {s.frame_view, s.frame_bytes};
}
bool ge_gpu_backend_copy_offscreen_rgba(std::span<std::byte>) noexcept { return false; }
void ge_gpu_backend_mark_window_presented() noexcept {
    state().report.gpu_frame_presented_to_window = true;
}
GeGpuBackendReport ge_gpu_backend_report() { return state().report; }
const char *ge_gpu_backend_name(GeGpuBackendKind kind) noexcept {
    switch (kind) {
    case GeGpuBackendKind::Software: return "software";
    case GeGpuBackendKind::DirectX12: return "directx12";
    case GeGpuBackendKind::Vulkan: return "vulkan";
    }
    return "unknown";
}

} // namespace vcs
