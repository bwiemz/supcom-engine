#pragma once

#include "renderer/vk_types.hpp"
#include "core/types.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace osc::vfs {
class VirtualFileSystem;
}

namespace osc::renderer {

struct DDSTexture; // forward
class GpuUploads;

/// A GPU-resident texture with its descriptor set.
struct GPUTexture {
    AllocatedImage image{};
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    u32 width = 0, height = 0; ///< the top mip's, in texels
};

/// Lazy-loading texture cache keyed by VFS path.
/// Each texture gets its own VkDescriptorSet (combined image sampler).
class TextureCache {
public:
    /// Bounded async VFS reader pool size and per-frame GPU upload cap.
    static constexpr u32 kAsyncWorkerCount = 4;
    static constexpr u32 kFrameUploadBudget = 16;

    TextureCache() = default;
    ~TextureCache();
    TextureCache(const TextureCache&) = delete;
    TextureCache& operator=(const TextureCache&) = delete;

    void init(VkDevice device, VmaAllocator allocator, GpuUploads& uploads,
              VkDescriptorSetLayout ds_layout, VkSampler sampler, vfs::VirtualFileSystem* vfs,
              VkSampler external_sampler = VK_NULL_HANDLE);

    /// Get or lazily load a GPU texture for a VFS path.
    /// Returns nullptr if the texture is still loading or cannot be loaded.
    /// On first miss, starts an async VFS read; call flush_uploads() each
    /// frame to finalize completed loads.
    const GPUTexture* get(const std::string& vfs_path);
    /// CD3DDeviceResources::GetTexture's fallback: b_fails_to_load.dds for an unloadable file.
    const GPUTexture* drawable(const std::string& vfs_path);

    /// Synchronous load — blocks until the texture is ready.
    /// Use for one-time init (terrain textures in build_scene).
    const GPUTexture* get_blocking(const std::string& vfs_path);
    /// Whether the file system has `vfs_path` (an animated decal's next
    /// frame, M212g).
    bool exists(const std::string& vfs_path) const;

    /// Get or lazily load a GPU texture from raw DDS bytes (not VFS).
    /// Key is used for caching. Returns nullptr on failure.
    /// Always synchronous (data already in memory).
    const GPUTexture* get_raw(const std::string& key, const std::vector<char>& raw_dds);

    const GPUTexture* find(const std::string& key) const;

    /// Call once per frame from the render loop. When `max_uploads > 0`, caps the
    /// number of completed textures uploaded in one call to avoid frame hitches;
    /// 0 uploads all completed loads immediately.
    void flush_uploads(u32 max_uploads = 0);

    /// Number of active async reader worker threads (bounded by kAsyncWorkerCount).
    size_t worker_count() const { return workers_.size(); }

    /// Textures requested but not yet loaded.
    std::size_t loading() const { return pending_.size(); }
    bool pending(const std::string& vfs_path) const { return pending_.count(vfs_path) > 0; }
    /// Waits for the files of the textures loading, for flush_uploads().
    void wait_reads() const;

    /// Upload raw RGBA pixels as a cached texture.
    /// Key is used for caching. Pixels must be width*height*4 bytes.
    const GPUTexture* upload_rgba(const std::string& key,
                                   const u8* pixels, u32 width, u32 height);
    /// As upload_rgba, for texels of any format, each `texel_bytes` long (the
    /// cartographic view's half-float elevations and its ramps).
    const GPUTexture* upload_pixels(const std::string& key, VkFormat format, const void* pixels,
                                    u32 texel_bytes, u32 width, u32 height);

    /// A descriptor set drawing `view` (shader-readable) with the cache's
    /// external/UI sampler, for a texture made elsewhere (a movie or icon atlas).
    /// It stays in the cache's pool until the cache is destroyed.
    VkDescriptorSet make_descriptor(VkImageView view) {
        return allocate_and_write_descriptor(view, external_sampler_);
    }

    /// Replace the sampler used by all cached and future 3D texture descriptor sets.
    /// Caller must ensure the device is idle before updating live descriptors.
    void set_sampler(VkSampler sampler);

    /// Descriptor set for the 1x1 white fallback texture.
    VkDescriptorSet fallback_descriptor() const { return fallback_.descriptor_set; }

    /// Descriptor set for the 1x1 transparent-black fallback (specteam: alpha=0).
    VkDescriptorSet specteam_fallback_descriptor() const { return specteam_fallback_.descriptor_set; }

    /// Descriptor set for the 1x1 flat-normal fallback (GA=(128,128) = tangent-space (0,0,1)).
    VkDescriptorSet normal_fallback_descriptor() const { return normal_fallback_.descriptor_set; }

    /// A cubemap (a DDS with six faces), loaded now: its cube view, or null
    /// if it can't be read or isn't a cube.
    VkImageView get_cube_blocking(const std::string& vfs_path);
    /// A black 1x1 cube, for a scene with no cubemap.
    VkImageView cube_fallback_view() const { return cube_fallback_.view; }

    /// Image view accessors for building multi-binding descriptor sets.
    VkImageView fallback_view() const { return fallback_.image.view; }
    VkImageView zero_fallback_view() const { return specteam_fallback_.image.view; }
    VkImageView normal_fallback_view() const { return normal_fallback_.image.view; }

    void destroy(VkDevice device, VmaAllocator allocator);

    /// Monotonic counter incremented on evict() and destroy(). Renderers that
    /// cache VkDescriptorSet handles from this cache compare against epoch()
    /// to invalidate stale handles in O(1).
    u64 epoch() const { return epoch_; }

    /// Drop the texture cached as `key`, so the next upload under that
    /// name makes a new one: for textures made per map (terrain blends,
    /// the normal overlay, the minimap). The device must be idle and
    /// nothing may draw with it again; its descriptor set stays in its
    /// pool, unused, until the cache is destroyed.
    void evict(const std::string& key);

private:
    AllocatedImage upload_dds(const DDSTexture& dds);
    GPUTexture pixel_texture(const std::array<u8, 4>& rgba);
    void create_cube_fallback();
    void drop(AllocatedImage& image);
    VkDescriptorSet allocate_and_write_descriptor(VkImageView view,
                                                  VkSampler sampler = VK_NULL_HANDLE);

    const GPUTexture* finalize_load(const std::string& path,
                                    const std::vector<char>& file_data);
    void ensure_workers();
    void stop_workers();
    void worker_loop();

    std::unordered_map<std::string, std::unique_ptr<GPUTexture>> cache_;
    std::unordered_set<std::string> failed_;

    struct CompletedLoad {
        std::string path;
        std::optional<std::vector<char>> data;
    };
    mutable std::mutex async_mu_;
    mutable std::condition_variable queue_cv_;
    mutable std::condition_variable done_cv_;
    std::deque<std::string> read_queue_;
    std::deque<CompletedLoad> completed_loads_;
    size_t in_flight_reads_ = 0;
    bool stop_workers_ = false;
    std::vector<std::thread> workers_;
    std::unordered_set<std::string> pending_;

    std::unordered_map<std::string, AllocatedImage> cubes_;
    AllocatedImage cube_fallback_{};

    GPUTexture fallback_{};
    GPUTexture specteam_fallback_{};
    GPUTexture normal_fallback_{};

    VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE; // current (allocating)
    /// Exhausted pools, kept alive because their sets are still in use.
    std::vector<VkDescriptorPool> full_pools_;
    /// Sets allocated from descriptor_pool_; it is replaced before it would
    /// overflow (on Vulkan 1.0 allocating from a full pool is invalid usage).
    u32 sets_in_pool_ = 0;
    static constexpr u32 kSetsPerPool = 512;
    /// Create a fresh descriptor_pool_ (one texture = one set).
    bool create_descriptor_pool();
    VkDescriptorSetLayout ds_layout_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkSampler external_sampler_ = VK_NULL_HANDLE;

    VkDevice device_ = VK_NULL_HANDLE;
    VmaAllocator allocator_ = VK_NULL_HANDLE;
    GpuUploads* uploads_ = nullptr;
    vfs::VirtualFileSystem* vfs_ = nullptr;
    u64 epoch_ = 1;
};

} // namespace osc::renderer
