// port/sdk/d3d/vulkan_fastpath.cpp: Vulkan implementation of the backend-neutral gpu_fastpath.h seam.
// Keeps all Vulkan 1.3 types, command-buffer recording helpers, ABI 6 bindless plumbing, and the cropped depth
// gather compute pass inside the Vulkan backend so vulkan_device.cpp stays 100% backend-neutral.
#include "gpu_fastpath.h"
#include "vulkan_internal.h"
#include "gpu_crt.h"

static_assert(GPU_FP_MAX_FRAMES == VULKAN_MAX_FRAMES, "GPU_FP_MAX_FRAMES mismatch");
static_assert(sizeof(s_gpu_fp_bindless_token) == sizeof(s_vulkan_bindless_token) &&
              offsetof(s_gpu_fp_bindless_token, slot) == offsetof(s_vulkan_bindless_token, slot) &&
              offsetof(s_gpu_fp_bindless_token, epoch) == offsetof(s_vulkan_bindless_token, epoch),
              "s_gpu_fp_bindless_token layout mismatch");
static_assert(sizeof(s_vulkan_dynamic_state) <= sizeof(s_gpu_fp_dynamic_state::opaque) &&
              alignof(s_vulkan_dynamic_state) <= alignof(s_gpu_fp_dynamic_state),
              "s_gpu_fp_dynamic_state storage too small");

void vulkan_cmd_flush_memexports(s_vulkan_backend *backend);
struct s_memexport_sync_range {
    uint64_t base, end;
    bool write;
};
void vulkan_cmd_dispatch_memexport(s_vulkan_backend *backend, uint32_t groups,
                                   const s_memexport_sync_range *ranges, uint32_t count);

static_assert(sizeof(s_gpu_fp_memexport_range) == sizeof(s_memexport_sync_range) &&
              offsetof(s_gpu_fp_memexport_range, base) == offsetof(s_memexport_sync_range, base) &&
              offsetof(s_gpu_fp_memexport_range, end) == offsetof(s_memexport_sync_range, end) &&
              offsetof(s_gpu_fp_memexport_range, write) == offsetof(s_memexport_sync_range, write),
              "s_gpu_fp_memexport_range layout mismatch");

static inline s_vulkan_backend *vk_of(s_gpu_fastpath *fp)
{
    return reinterpret_cast<s_vulkan_backend *>(fp);
}

static inline const s_vulkan_backend *vk_of(const s_gpu_fastpath *fp)
{
    return reinterpret_cast<const s_vulkan_backend *>(fp);
}

s_gpu_fastpath *gpu_fp_from_device(s_gpu_backend *device)
{
    return reinterpret_cast<s_gpu_fastpath *>(vulkan_gpu_native_backend(device));
}

bool gpu_fp_supports_xenos_abi6(s_gpu_fastpath *fp)
{
    return fp != 0 && vulkan_backend_supports_xenos_abi6(vk_of(fp));
}

uint32_t gpu_fp_frame_count(const s_gpu_fastpath *fp)
{
    return vk_of(fp)->frame_count;
}

uint32_t gpu_fp_frame_index(const s_gpu_fastpath *fp)
{
    return vk_of(fp)->frame_index;
}

uint32_t gpu_fp_view_epoch(const s_gpu_fastpath *fp)
{
    return vk_of(fp)->view_epoch;
}

uint64_t gpu_fp_bindless_serial(const s_gpu_fastpath *fp)
{
    return vk_of(fp)->bindless_serial;
}

uint32_t gpu_fp_bindless_revision(const s_gpu_fastpath *fp)
{
    return vk_of(fp)->bindless_revision;
}

void gpu_fp_bindless_set_dummy_view(s_gpu_fastpath *fp, uint32_t binding, gpu_view view)
{
    vulkan_bindless_set_dummy(vk_of(fp), binding, vulkan_gpu_detail::handle_cast<uint64_t>(view));
}

void gpu_fp_bindless_set_dummy_sampler(s_gpu_fastpath *fp, gpu_sampler sampler)
{
    vulkan_bindless_set_dummy(vk_of(fp), 4, vulkan_gpu_detail::handle_cast<uint64_t>(sampler));
}

void gpu_fp_bindless_destroy(s_gpu_fastpath *fp)
{
    vulkan_bindless_destroy(vk_of(fp));
}

void gpu_fp_bindless_pin(s_gpu_fastpath *fp, uint32_t binding, uint32_t slot)
{
    s_vulkan_backend *vk = vk_of(fp);
    vk->bindless.bindings[binding].slots[slot].last_use = vk->bindless_serial;
}

s_gpu_fp_bindless_token *gpu_fp_view_token(s_gpu_image *owner, gpu_view view, uint32_t binding)
{
    if (!owner || view == GPU_NULL_HANDLE)
        return 0;
    auto *image = reinterpret_cast<s_vulkan_image *>(owner);
    const VkImageView native = vulkan_gpu_detail::handle_cast<VkImageView>(view);
    s_vulkan_bindless_token *tok = 0;
    if (native == image->view)
        tok = &image->bindless_slots[binding];
    else if (native == image->sampled_view)
        tok = &image->bindless_sampled[binding];
    else if (binding == 3 && native == image->array_view)
        tok = &image->bindless_array;
    else if (binding == 0 && native == image->swizzled_view)
        tok = &image->bindless_swizzled;
    return reinterpret_cast<s_gpu_fp_bindless_token *>(tok);
}

uint32_t gpu_fp_bindless_slot_view(s_gpu_fastpath *fp, uint32_t dim, gpu_view view, s_gpu_fp_bindless_token *token)
{
    const uint64_t identity = vulkan_gpu_detail::handle_cast<uint64_t>(view);
    if (token)
        return vulkan_bindless_slot_fast(vk_of(fp), dim, identity, *reinterpret_cast<s_vulkan_bindless_token *>(token));
    return identity ? vulkan_bindless_slot(vk_of(fp), dim, identity) : 0u;
}

uint32_t gpu_fp_bindless_slot_sampler(s_gpu_fastpath *fp, gpu_sampler sampler, s_gpu_fp_bindless_token *token)
{
    const uint64_t identity = vulkan_gpu_detail::handle_cast<uint64_t>(sampler);
    if (token)
        return vulkan_bindless_slot_fast(vk_of(fp), 4, identity, *reinterpret_cast<s_vulkan_bindless_token *>(token));
    return vulkan_bindless_slot(vk_of(fp), 4, identity);
}

bool gpu_fp_viewport_cache_valid(const s_gpu_fastpath *fp, const void *cached_cmd, uint32_t cached_epoch)
{
    const s_vulkan_backend *vk = vk_of(fp);
    return vulkan_recording::command_state_known(vk) && vk->viewport_valid && vk->scissor_valid &&
           cached_cmd == (const void *)vk->command_buffer && cached_epoch == vk->rendering_epoch;
}

void gpu_fp_viewport_cache_record(const s_gpu_fastpath *fp, const void **out_cmd, uint32_t *out_epoch)
{
    const s_vulkan_backend *vk = vk_of(fp);
    *out_cmd = (const void *)vk->command_buffer;
    *out_epoch = vk->rendering_epoch;
}

void gpu_fp_rendering_size(const s_gpu_fastpath *fp, uint32_t *out_width, uint32_t *out_height)
{
    const s_vulkan_backend *vk = vk_of(fp);
    *out_width = vk->rendering_width;
    *out_height = vk->rendering_height;
}

void gpu_fp_set_viewport(s_gpu_fastpath *fp, float x, float y, float w, float h, float min_depth, float max_depth)
{
    vulkan_cmd_set_viewport_inline(vk_of(fp), x, y, w, h, min_depth, max_depth);
}

void gpu_fp_set_scissor(s_gpu_fastpath *fp, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    vulkan_cmd_set_scissor_inline(vk_of(fp), x, y, w, h);
}

void gpu_fp_translate_dynamic_state(const s_gpu_graphics_state *state, s_gpu_fp_dynamic_state *out_dyn)
{
    vulkan_gpu_translate_dynamic_state(state, reinterpret_cast<s_vulkan_dynamic_state *>(out_dyn->opaque));
}

bool gpu_fp_pipeline_is_dynamic(const s_gpu_pipeline *pipeline)
{
    const auto *native = vulkan_gpu_native_pipeline(const_cast<s_gpu_pipeline *>(pipeline));
    return native != 0 && native->dynamic;
}

void gpu_fp_bind_pipeline(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline)
{
    vulkan_cmd_bind_pipeline_native(vk_of(fp), vulkan_gpu_native_pipeline(const_cast<s_gpu_pipeline *>(pipeline)));
}

void gpu_fp_bind_pipeline_dyn(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline, const s_gpu_fp_dynamic_state *dyn)
{
    vulkan_cmd_bind_pipeline_native(vk_of(fp), vulkan_gpu_native_pipeline(const_cast<s_gpu_pipeline *>(pipeline)),
                                    reinterpret_cast<const s_vulkan_dynamic_state *>(dyn->opaque));
}

void gpu_fp_bind_group(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline, uint32_t set_index, gpu_bind_group group,
                       uint32_t dyn_count, const uint32_t *dyn_offsets)
{
    vulkan_cmd_bind_group_native(vk_of(fp), vulkan_gpu_native_pipeline(const_cast<s_gpu_pipeline *>(pipeline)),
                                 set_index, vulkan_gpu_native_bind_group(group), dyn_count, dyn_offsets);
}

void gpu_fp_bind_group_pair(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline, gpu_bind_group set0,
                            uint32_t dyn_count, const uint32_t *dyn_offsets, gpu_bind_group set1)
{
    vulkan_cmd_bind_group_pair_native(vk_of(fp), vulkan_gpu_native_pipeline(const_cast<s_gpu_pipeline *>(pipeline)),
                                      vulkan_gpu_native_bind_group(set0), dyn_count, dyn_offsets,
                                      vulkan_gpu_native_bind_group(set1));
}

void gpu_fp_bind_vertex_buffer(s_gpu_fastpath *fp, uint32_t slot, s_gpu_buffer *buffer, uint64_t offset,
                               uint32_t stride)
{
    vulkan_cmd_bind_vertex_buffer_native(vk_of(fp), slot, vulkan_gpu_native_buffer(buffer), offset, stride);
}

void gpu_fp_draw_indexed_u32(s_gpu_fastpath *fp, s_gpu_buffer *index_buffer, uint64_t offset, uint32_t index_count,
                             uint32_t instance_count, uint32_t first, int32_t vertex_offset, uint32_t first_instance)
{
    s_vulkan_backend *vk = vk_of(fp);
    vulkan_cmd_bind_index_buffer_native(vk, vulkan_gpu_native_buffer(index_buffer), offset, VK_INDEX_TYPE_UINT32);
    vulkan_cmd_draw_indexed_inline(vk, index_count, instance_count, first, vertex_offset, first_instance);
}

void gpu_fp_draw(s_gpu_fastpath *fp, uint32_t count, uint32_t instances, uint32_t start, uint32_t first_instance)
{
    vulkan_cmd_draw_inline(vk_of(fp), count, instances, start, first_instance);
}

void gpu_fp_dispatch(s_gpu_fastpath *fp, uint32_t groups_x, uint32_t groups_y, uint32_t groups_z)
{
    vulkan_cmd_dispatch_inline(vk_of(fp), groups_x, groups_y, groups_z);
}

void gpu_fp_flush_memexports(s_gpu_fastpath *fp)
{
    vulkan_cmd_flush_memexports(vk_of(fp));
}

void gpu_fp_dispatch_memexport(s_gpu_fastpath *fp, uint32_t groups, const s_gpu_fp_memexport_range *ranges,
                               uint32_t count)
{
    vulkan_cmd_dispatch_memexport(vk_of(fp), groups, reinterpret_cast<const s_memexport_sync_range *>(ranges), count);
}

static void push_xenos_v6_native(s_vulkan_backend *vk, const s_vulkan_pipeline *native, const xe_push_v6 *push)
{
    constexpr uint32_t chunks_offset = offsetof(xe_push_v6, vs_chunk_table_off);
    constexpr uint32_t textures_offset = offsetof(xe_push_v6, vs_tex_table_off);
    constexpr uint32_t push_size = sizeof(*push);
    const auto *bytes = reinterpret_cast<const uint8_t *>(push);
    const auto *last = vk->pushed_bytes;
    if (vulkan_recording::command_state_known(vk) && vk->pushed_layout == native->layout &&
        vk->pushed_stages == k_vulkan_xenos_push_stages && !memcmp(last, bytes, chunks_offset)) {
        const bool same_chunks = !memcmp(last + chunks_offset, bytes + chunks_offset, textures_offset - chunks_offset);
        const bool same_textures = !memcmp(last + textures_offset, bytes + textures_offset, push_size - textures_offset);
        if (same_chunks && same_textures)
            return;
        const uint32_t first = same_chunks ? textures_offset : chunks_offset;
        const uint32_t end = same_textures ? textures_offset : push_size;
        const auto cmd = vulkan_recording::recording_command_buffer(vk, "vulkan_cmd_push_constants");
        if (cmd) {
            vk->vk.vkCmdPushConstants(cmd, native->layout, k_vulkan_xenos_push_stages, first, end - first, bytes + first);
            memcpy(vk->pushed_bytes + first, bytes + first, end - first);
        }
    } else {
        vulkan_cmd_push_constants_inline(vk, native->layout, k_vulkan_xenos_push_stages, 0, push_size, push);
    }
}

void gpu_fp_bind_xenos_v6(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline, const s_gpu_fp_dynamic_state *dynamic,
                          const xe_push_v6 *push, gpu_bind_group set0, const uint32_t offsets[4])
{
    auto *vk = vk_of(fp);
    const auto *native = vulkan_gpu_native_pipeline(const_cast<s_gpu_pipeline *>(pipeline));
    const auto *state = dynamic ? reinterpret_cast<const s_vulkan_dynamic_state *>(dynamic->opaque) : nullptr;
    vulkan_cmd_bind_pipeline_native(vk, native, state);
    push_xenos_v6_native(vk, native, push);
    vulkan_cmd_bind_group_pair_native(vk, native, vulkan_gpu_native_bind_group(set0), 4, offsets, vk->bindless.set);
}

s_gpu_fp_buffer *gpu_fp_create_upload_storage_buffer(s_gpu_fastpath *fp, uint64_t size, void **out_mapped,
                                                     uint64_t *out_address)
{
    s_vulkan_backend *vk = vk_of(fp);
    s_vulkan_buffer *buffer = vulkan_buffer_create(vk, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                   k_vulkan_memory_upload);
    uint32_t lo = 0, hi = 0;
    vulkan_buffer_device_address(vk, buffer, &lo, &hi);
    const uint64_t address = (uint64_t)lo | ((uint64_t)hi << 32);
    if (!buffer || !address || !buffer->mapped || !buffer->coherent) {
        vulkan_buffer_destroy(vk, buffer);
        return 0;
    }
    *out_mapped = buffer->mapped;
    *out_address = address;
    return reinterpret_cast<s_gpu_fp_buffer *>(buffer);
}

void gpu_fp_destroy_buffer(s_gpu_fastpath *fp, s_gpu_fp_buffer *buffer)
{
    vulkan_buffer_destroy(vk_of(fp), reinterpret_cast<s_vulkan_buffer *>(buffer));
}

void gpu_fp_color_snapshot_sampleable(s_gpu_fastpath *fp, s_gpu_image *image)
{
    s_vulkan_backend *vk = vk_of(fp);
    auto *vk_image = reinterpret_cast<s_vulkan_image *>(image);
    if (vk_image->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        return;
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (vk_image->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
        stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    } else if (vk_image->layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        barrier.srcAccessMask = 0;
    } else if (vk_image->layout == VK_IMAGE_LAYOUT_GENERAL) {
        stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    }
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = (VkImageLayout)vk_image->layout;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = vk_image->image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkCommandBuffer cmd = vulkan_recording::recording_command_buffer(vk, "color snapshot");
    if (!cmd)
        return;
    vk->vk.vkCmdPipelineBarrier(cmd, stages, (VkPipelineStageFlags)vk->shader_stages,
                                0, 0, nullptr, 0, nullptr, 1, &barrier);
    vk_image->layout = barrier.newLayout;
    vk_image->attachment_dirty = 0;
    ++vk->bind_counters.barriers;
}

bool gpu_fp_image_layout_is_general(const s_gpu_image *image)
{
    return reinterpret_cast<const s_vulkan_image *>(image)->layout == VK_IMAGE_LAYOUT_GENERAL;
}

bool gpu_fp_image_layout_is_undefined(const s_gpu_image *image)
{
    return reinterpret_cast<const s_vulkan_image *>(image)->layout == VK_IMAGE_LAYOUT_UNDEFINED;
}

#ifdef HALO3_64BIT
namespace {

s_vulkan_pipeline *g_cropped_depth_pipeline;

// Crop variant of depth_gather.hlsl, built with dxc -O3 -spirv -fspv-target-env=vulkan1.3.
// At scale 1, sample_zero(c) is c + (c & ~1u). Add the crop origin before mapping either axis.
// Each invocation writes up to four floats and one packed stencil word, using the cropped row pitch.
// The third and fourth uniform words are source_x/y, followed by gather_rows.
static const uint32_t k_cropped_depth_spirv[] = {
    0x07230203u, 0x00010600u, 0x000e0000u, 0x0000007cu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x000a000fu, 0x00000005u, 0x00000002u, 0x6e69616du, 0x00000000u, 0x00000003u, 0x00000004u, 0x00000005u,
    0x00000006u, 0x00000007u, 0x00060010u, 0x00000002u, 0x00000011u, 0x00000008u, 0x00000008u, 0x00000001u,
    0x00040047u, 0x00000003u, 0x0000000bu, 0x0000001cu, 0x00040047u, 0x00000004u, 0x00000022u, 0x00000000u,
    0x00040047u, 0x00000004u, 0x00000021u, 0x00000000u, 0x00040047u, 0x00000005u, 0x00000022u, 0x00000000u,
    0x00040047u, 0x00000005u, 0x00000021u, 0x00000001u, 0x00040047u, 0x00000006u, 0x00000022u, 0x00000000u,
    0x00040047u, 0x00000006u, 0x00000021u, 0x00000002u, 0x00040047u, 0x00000007u, 0x00000022u, 0x00000000u,
    0x00040047u, 0x00000007u, 0x00000021u, 0x00000003u, 0x00040047u, 0x00000008u, 0x00000006u, 0x00000004u,
    0x00050048u, 0x00000009u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00030047u, 0x00000009u, 0x00000002u,
    0x00050048u, 0x0000000au, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x0000000au, 0x00000001u,
    0x00000023u, 0x00000004u, 0x00050048u, 0x0000000au, 0x00000002u, 0x00000023u, 0x00000008u, 0x00050048u,
    0x0000000au, 0x00000003u, 0x00000023u, 0x0000000cu, 0x00050048u, 0x0000000au, 0x00000004u, 0x00000023u,
    0x00000010u, 0x00030047u, 0x0000000au, 0x00000002u, 0x00040015u, 0x0000000bu, 0x00000020u, 0x00000001u,
    0x0004002bu, 0x0000000bu, 0x0000000cu, 0x00000000u, 0x00040015u, 0x0000000du, 0x00000020u, 0x00000000u,
    0x0004002bu, 0x0000000du, 0x0000000eu, 0x00000004u, 0x00020014u, 0x0000000fu, 0x00030029u, 0x0000000fu,
    0x00000010u, 0x0004002bu, 0x0000000bu, 0x00000011u, 0x00000001u, 0x0004002bu, 0x0000000du, 0x00000012u,
    0x00000003u, 0x0004002bu, 0x0000000bu, 0x00000013u, 0x00000003u, 0x0004002bu, 0x0000000bu, 0x00000014u,
    0x00000004u, 0x0004002bu, 0x0000000du, 0x00000015u, 0x00000000u, 0x0004002bu, 0x0000000bu, 0x00000016u,
    0x00000002u, 0x0004002bu, 0x0000000du, 0x00000017u, 0x00000002u, 0x0004002bu, 0x0000000du, 0x00000018u,
    0x000000ffu, 0x0004002bu, 0x0000000du, 0x00000019u, 0x00000008u, 0x0004002bu, 0x0000000du, 0x0000001au,
    0x0000001fu, 0x0004002bu, 0x0000000du, 0x0000001bu, 0x00000001u, 0x00030016u, 0x0000001cu, 0x00000020u,
    0x00090019u, 0x0000001du, 0x0000001cu, 0x00000001u, 0x00000002u, 0x00000000u, 0x00000000u, 0x00000001u,
    0x00000000u, 0x00040020u, 0x0000001eu, 0x00000000u, 0x0000001du, 0x00090019u, 0x0000001fu, 0x0000000du,
    0x00000001u, 0x00000002u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x00040020u, 0x00000020u,
    0x00000000u, 0x0000001fu, 0x0003001du, 0x00000008u, 0x0000000du, 0x0003001eu, 0x00000009u, 0x00000008u,
    0x00040020u, 0x00000021u, 0x0000000cu, 0x00000009u, 0x0007001eu, 0x0000000au, 0x0000000du, 0x0000000du,
    0x0000000du, 0x0000000du, 0x0000000du, 0x00040020u, 0x00000022u, 0x00000002u, 0x0000000au, 0x00040017u,
    0x00000023u, 0x0000000du, 0x00000003u, 0x00040020u, 0x00000024u, 0x00000001u, 0x00000023u, 0x00020013u,
    0x00000025u, 0x00030021u, 0x00000026u, 0x00000025u, 0x00040017u, 0x00000027u, 0x0000000bu, 0x00000003u,
    0x00040020u, 0x00000028u, 0x00000002u, 0x0000000du, 0x00040017u, 0x00000029u, 0x0000000bu, 0x00000002u,
    0x00040017u, 0x0000002au, 0x0000001cu, 0x00000004u, 0x00040020u, 0x0000002bu, 0x0000000cu, 0x0000000du,
    0x00040017u, 0x0000002cu, 0x0000000du, 0x00000004u, 0x0004003bu, 0x0000001eu, 0x00000004u, 0x00000000u,
    0x0004003bu, 0x00000020u, 0x00000005u, 0x00000000u, 0x0004003bu, 0x00000021u, 0x00000006u, 0x0000000cu,
    0x0004003bu, 0x00000022u, 0x00000007u, 0x00000002u, 0x0004003bu, 0x00000024u, 0x00000003u, 0x00000001u,
    0x0004002bu, 0x0000000du, 0x0000002du, 0xfffffffcu, 0x0004002bu, 0x0000000du, 0x0000002eu, 0xfffffffeu,
    0x00050036u, 0x00000025u, 0x00000002u, 0x00000000u, 0x00000026u, 0x000200f8u, 0x0000002fu, 0x0004003du,
    0x00000023u, 0x00000030u, 0x00000003u, 0x000300f7u, 0x00000031u, 0x00000000u, 0x000300fbu, 0x00000015u,
    0x00000032u, 0x000200f8u, 0x00000032u, 0x00050051u, 0x0000000du, 0x00000033u, 0x00000030u, 0x00000000u,
    0x00050084u, 0x0000000du, 0x00000034u, 0x00000033u, 0x0000000eu, 0x00050041u, 0x00000028u, 0x00000035u,
    0x00000007u, 0x0000000cu, 0x0004003du, 0x0000000du, 0x00000036u, 0x00000035u, 0x000500b0u, 0x0000000fu,
    0x00000037u, 0x00000034u, 0x00000036u, 0x000300f7u, 0x00000038u, 0x00000000u, 0x000400fau, 0x00000037u,
    0x00000039u, 0x00000038u, 0x000200f8u, 0x00000039u, 0x00050051u, 0x0000000du, 0x0000003au, 0x00000030u,
    0x00000001u, 0x00050041u, 0x00000028u, 0x0000003bu, 0x00000007u, 0x00000011u, 0x0004003du, 0x0000000du,
    0x0000003cu, 0x0000003bu, 0x000500aeu, 0x0000000fu, 0x0000003du, 0x0000003au, 0x0000003cu, 0x000200f9u,
    0x00000038u, 0x000200f8u, 0x00000038u, 0x000700f5u, 0x0000000fu, 0x0000003eu, 0x00000010u, 0x00000032u,
    0x0000003du, 0x00000039u, 0x000300f7u, 0x0000003fu, 0x00000000u, 0x000400fau, 0x0000003eu, 0x00000040u,
    0x0000003fu, 0x000200f8u, 0x00000040u, 0x000200f9u, 0x00000031u, 0x000200f8u, 0x0000003fu, 0x00050080u,
    0x0000000du, 0x00000041u, 0x00000036u, 0x00000012u, 0x000500c7u, 0x0000000du, 0x00000042u, 0x00000041u,
    0x0000002du, 0x00050051u, 0x0000000du, 0x00000043u, 0x00000030u, 0x00000001u, 0x00050084u, 0x0000000du,
    0x00000044u, 0x00000043u, 0x00000042u, 0x00050080u, 0x0000000du, 0x00000045u, 0x00000044u, 0x00000034u,
    0x00050041u, 0x00000028u, 0x00000046u, 0x00000007u, 0x00000013u, 0x0004003du, 0x0000000du, 0x00000047u,
    0x00000046u, 0x00050080u, 0x0000000du, 0x00000048u, 0x00000047u, 0x00000043u, 0x00050041u, 0x00000028u,
    0x00000049u, 0x00000007u, 0x00000014u, 0x0004003du, 0x0000000du, 0x0000004au, 0x00000049u, 0x000500abu,
    0x0000000fu, 0x0000004bu, 0x0000004au, 0x00000015u, 0x000300f7u, 0x0000004cu, 0x00000000u, 0x000400fau,
    0x0000004bu, 0x0000004du, 0x0000004eu, 0x000200f8u, 0x0000004du, 0x000500c7u, 0x0000000du, 0x0000004fu,
    0x00000048u, 0x0000002eu, 0x00050080u, 0x0000000du, 0x00000050u, 0x00000048u, 0x0000004fu, 0x000200f9u,
    0x0000004cu, 0x000200f8u, 0x0000004eu, 0x000200f9u, 0x0000004cu, 0x000200f8u, 0x0000004cu, 0x000700f5u,
    0x0000000du, 0x00000051u, 0x00000050u, 0x0000004du, 0x00000048u, 0x0000004eu, 0x00050082u, 0x0000000du,
    0x00000052u, 0x00000036u, 0x00000034u, 0x0007000cu, 0x0000000du, 0x00000053u, 0x00000001u, 0x00000026u,
    0x00000052u, 0x0000000eu, 0x000200f9u, 0x00000054u, 0x000200f8u, 0x00000054u, 0x000700f5u, 0x0000000du,
    0x00000055u, 0x00000015u, 0x0000004cu, 0x00000056u, 0x00000057u, 0x000700f5u, 0x0000000du, 0x00000058u,
    0x00000015u, 0x0000004cu, 0x00000059u, 0x00000057u, 0x000500b0u, 0x0000000fu, 0x0000005au, 0x00000058u,
    0x00000053u, 0x000400f6u, 0x0000005bu, 0x00000057u, 0x00000002u, 0x000400fau, 0x0000005au, 0x00000057u,
    0x0000005bu, 0x000200f8u, 0x00000057u, 0x00050041u, 0x00000028u, 0x0000005cu, 0x00000007u, 0x00000016u,
    0x0004003du, 0x0000000du, 0x0000005du, 0x0000005cu, 0x00050080u, 0x0000000du, 0x0000005eu, 0x0000005du,
    0x00000034u, 0x00050080u, 0x0000000du, 0x0000005fu, 0x0000005eu, 0x00000058u, 0x000500c7u, 0x0000000du,
    0x00000060u, 0x0000005fu, 0x0000002eu, 0x00050080u, 0x0000000du, 0x00000061u, 0x0000005fu, 0x00000060u,
    0x0004007cu, 0x0000000bu, 0x00000062u, 0x00000061u, 0x0004007cu, 0x0000000bu, 0x00000063u, 0x00000051u,
    0x00060050u, 0x00000027u, 0x00000064u, 0x00000062u, 0x00000063u, 0x0000000cu, 0x00050080u, 0x0000000du,
    0x00000065u, 0x00000045u, 0x00000058u, 0x00050084u, 0x0000000du, 0x00000066u, 0x00000065u, 0x0000000eu,
    0x000500c2u, 0x0000000du, 0x00000067u, 0x00000066u, 0x00000017u, 0x0007004fu, 0x00000029u, 0x00000068u,
    0x00000064u, 0x00000064u, 0x00000000u, 0x00000001u, 0x0004003du, 0x0000001du, 0x00000069u, 0x00000004u,
    0x0007005fu, 0x0000002au, 0x0000006au, 0x00000069u, 0x00000068u, 0x00000002u, 0x0000000cu, 0x00050051u,
    0x0000001cu, 0x0000006bu, 0x0000006au, 0x00000000u, 0x0004007cu, 0x0000000du, 0x0000006cu, 0x0000006bu,
    0x00060041u, 0x0000002bu, 0x0000006du, 0x00000006u, 0x00000015u, 0x00000067u, 0x0003003eu, 0x0000006du,
    0x0000006cu, 0x0004003du, 0x0000001fu, 0x0000006eu, 0x00000005u, 0x0007005fu, 0x0000002cu, 0x0000006fu,
    0x0000006eu, 0x00000068u, 0x00000002u, 0x0000000cu, 0x00050051u, 0x0000000du, 0x00000070u, 0x0000006fu,
    0x00000000u, 0x000500c7u, 0x0000000du, 0x00000071u, 0x00000070u, 0x00000018u, 0x00050084u, 0x0000000du,
    0x00000072u, 0x00000058u, 0x00000019u, 0x000500c7u, 0x0000000du, 0x00000073u, 0x00000072u, 0x0000001au,
    0x000500c4u, 0x0000000du, 0x00000074u, 0x00000071u, 0x00000073u, 0x000500c5u, 0x0000000du, 0x00000056u,
    0x00000055u, 0x00000074u, 0x00050080u, 0x0000000du, 0x00000059u, 0x00000058u, 0x0000001bu, 0x000200f9u,
    0x00000054u, 0x000200f8u, 0x0000005bu, 0x00050041u, 0x00000028u, 0x00000075u, 0x00000007u, 0x00000011u,
    0x0004003du, 0x0000000du, 0x00000076u, 0x00000075u, 0x00050084u, 0x0000000du, 0x00000077u, 0x00000042u,
    0x00000076u, 0x00050084u, 0x0000000du, 0x00000078u, 0x00000077u, 0x0000000eu, 0x00050080u, 0x0000000du,
    0x00000079u, 0x00000078u, 0x00000045u, 0x000500c2u, 0x0000000du, 0x0000007au, 0x00000079u, 0x00000017u,
    0x00060041u, 0x0000002bu, 0x0000007bu, 0x00000006u, 0x00000015u, 0x0000007au, 0x0003003eu, 0x0000007bu,
    0x00000055u, 0x000200f9u, 0x00000031u, 0x000200f8u, 0x00000031u, 0x000100fdu, 0x00010038u,
};

VkImageView cropped_depth_stencil_view(s_vulkan_backend *backend, s_vulkan_image *image)
{
    if (!image->stencil_view) {
        VkImageViewCreateInfo view = {};
        view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = image->image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = (VkFormat)image->desc.format;
        view.subresourceRange = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 };
        if (backend->vk.vkCreateImageView(backend->device, &view, 0, &image->stencil_view) != VK_SUCCESS)
            return VK_NULL_HANDLE;
    }
    return image->stencil_view;
}

void cropped_depth_transition(s_vulkan_backend *backend, VkCommandBuffer command_buffer, s_vulkan_image *image,
                              VkImageLayout layout, VkPipelineStageFlags2 stages, VkAccessFlags2 access,
                              const VkMemoryBarrier2 *memory)
{
    VkDependencyInfo dependency = {};
    dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dependency.memoryBarrierCount = memory != 0 ? 1u : 0u;
    dependency.pMemoryBarriers = memory;
    VkImageMemoryBarrier2 barrier = {};
    if (image->layout != (uint32_t)layout || layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        barrier.dstStageMask = stages;
        barrier.dstAccessMask = access;
        barrier.oldLayout = (VkImageLayout)image->layout;
        barrier.newLayout = layout;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image->image;
        barrier.subresourceRange = { image->aspect, 0, image->desc.mip_levels, 0, image->desc.array_layers };
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        image->layout = layout;
        image->attachment_dirty = 0;
    }
    backend->bind_counters.barriers++;
    if (backend->synchronization2) {
        backend->vk.vkCmdPipelineBarrier2(command_buffer, &dependency);
        return;
    }
    // a Vulkan 1.2 device without VK_KHR_synchronization2: the 1.0 barrier (the bits used here share their values)
    VkMemoryBarrier legacy_memory = {};
    legacy_memory.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    VkImageMemoryBarrier legacy_image = {};
    VkPipelineStageFlags src = 0, dst = (VkPipelineStageFlags)stages;
    if (memory != 0) {
        legacy_memory.srcAccessMask = (VkAccessFlags)memory->srcAccessMask;
        legacy_memory.dstAccessMask = (VkAccessFlags)memory->dstAccessMask;
        src |= (VkPipelineStageFlags)memory->srcStageMask;
        dst |= (VkPipelineStageFlags)memory->dstStageMask;
    }
    if (dependency.imageMemoryBarrierCount != 0) {
        legacy_image.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        legacy_image.srcAccessMask = (VkAccessFlags)barrier.srcAccessMask;
        legacy_image.dstAccessMask = (VkAccessFlags)barrier.dstAccessMask;
        legacy_image.oldLayout = barrier.oldLayout;
        legacy_image.newLayout = barrier.newLayout;
        legacy_image.srcQueueFamilyIndex = legacy_image.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        legacy_image.image = barrier.image;
        legacy_image.subresourceRange = barrier.subresourceRange;
        src |= (VkPipelineStageFlags)barrier.srcStageMask;
    }
    backend->vk.vkCmdPipelineBarrier(command_buffer, src != 0 ? src : (VkPipelineStageFlags)VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                     dst != 0 ? dst : (VkPipelineStageFlags)VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                                     memory != 0 ? 1u : 0u, &legacy_memory, 0, 0,
                                     dependency.imageMemoryBarrierCount, &legacy_image);
}

} // namespace

bool gpu_fp_cropped_depth_pipeline_ready(void)
{
    return g_cropped_depth_pipeline != 0;
}

bool gpu_fp_cropped_depth_create_pipeline(s_gpu_fastpath *fp)
{
    if (g_cropped_depth_pipeline != 0)
        return true;
    s_vulkan_backend *backend = vk_of(fp);
    const s_vulkan_layout_binding bindings[] = {
        { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT },
        { 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT },
        { 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT },
    };
    const VkDescriptorSetLayout set = vulkan_descriptor_set_layout_get(backend, bindings, 4);
    const VkPipelineLayout layout = set ? vulkan_pipeline_layout_get(backend, &set, 1) : VK_NULL_HANDLE;
    if (!layout)
        return false;
    const VkShaderModule module = vulkan_shader_module_create(backend, k_cropped_depth_spirv,
                                                               sizeof(k_cropped_depth_spirv));
    if (module) {
        g_cropped_depth_pipeline = vulkan_compute_pipeline_create(backend, module, "main", layout);
        vulkan_shader_module_destroy(backend, module);
    }
    return g_cropped_depth_pipeline != 0;
}

void gpu_fp_cropped_depth_destroy_pipeline(s_gpu_fastpath *fp)
{
    if (g_cropped_depth_pipeline != 0) {
        vulkan_pipeline_destroy(vk_of(fp), g_cropped_depth_pipeline);
        g_cropped_depth_pipeline = 0;
    }
}

bool gpu_fp_cropped_depth_dispatch(s_gpu_fastpath *fp, s_gpu_image *src_image, s_gpu_image *dst_image,
                                   s_gpu_buffer *ring_buffer, uint32_t params_offset, uint32_t params_size,
                                   uint32_t width, uint32_t height, uint32_t dest_x, uint32_t dest_y)
{
    s_vulkan_backend *backend = vk_of(fp);
    if (backend == 0 || g_cropped_depth_pipeline == 0)
        return false;
    const VkCommandBuffer cmd = vulkan_recording::recording_command_buffer(backend, "cropped_depth_gather");
    if (!cmd)
        return false;
    s_vulkan_image *src = reinterpret_cast<s_vulkan_image *>(src_image);
    s_vulkan_image *dst = reinterpret_cast<s_vulkan_image *>(dst_image);
    const uint32_t pitch = (width + 3u) & ~3u;
    const uint64_t pixels = (uint64_t)pitch * height;
    if (!src->sampled_view || (dst->desc.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0 ||
        (uint64_t)dest_x + width > dst->desc.width || (uint64_t)dest_y + height > dst->desc.height ||
        pixels * 5u > backend->properties.limits.maxStorageBufferRange)
        return false;
    const VkImageView stencil = cropped_depth_stencil_view(backend, src);
    if (!stencil)
        return false;
    const s_vulkan_pipeline *pipeline = g_cropped_depth_pipeline;

    const uint32_t size = (uint32_t)(pixels * 5u);
    s_vulkan_buffer *&buffer = backend->depth_gather_buffer;
    if (!buffer || buffer->size < size) {
        s_vulkan_buffer *grown = vulkan_buffer_create(backend, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT, k_vulkan_memory_gpu);
        if (!grown)
            return false;
        vulkan_buffer_retire(backend, buffer);
        buffer = grown;
    }
    const VkDescriptorSet set = vulkan_descriptor_set_allocate(backend, vulkan_pipeline_set_layout(pipeline, 0), 1);
    if (!set)
        return false;

    const VkDescriptorImageInfo images[] = {
        { VK_NULL_HANDLE, src->sampled_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        { VK_NULL_HANDLE, stencil, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
    };
    const VkDescriptorBufferInfo buffers[] = {
        { buffer->buffer, 0, size },
        { vulkan_gpu_native_buffer(ring_buffer)->buffer, params_offset, params_size },
    };
    VkWriteDescriptorSet writes[4] = {};
    for (uint32_t i = 0; i < 4; i++) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[0].pImageInfo = &images[0];
    writes[1].pImageInfo = &images[1];
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[2].pBufferInfo = &buffers[0];
    writes[3].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[3].pBufferInfo = &buffers[1];
    backend->vk.vkUpdateDescriptorSets(backend->device, 4, writes, 0, 0);

    vulkan_cmd_flush_memexports(backend);
    const VkMemoryBarrier2 reuse = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, 0,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT };
    cropped_depth_transition(backend, cmd, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              backend->shader_stages, VK_ACCESS_2_SHADER_READ_BIT, &reuse);
    vulkan_cmd_bind_pipeline_native(backend, pipeline);
    vulkan_recording::record_descriptor_sets(backend, cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->layout, 0, 1,
                                             &set, 0, 0);
    vulkan_cmd_dispatch_inline(backend, (width + 31u) / 32u, (height + 7u) / 8u, 1);

    const VkMemoryBarrier2 transfer = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, 0,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT };
    cropped_depth_transition(backend, cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, &transfer);
    VkBufferImageCopy copies[2] = {};
    copies[0].bufferRowLength = pitch;
    copies[0].imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
    copies[0].imageOffset = { (int32_t)dest_x, (int32_t)dest_y, 0 };
    copies[0].imageExtent = { width, height, 1 };
    copies[1] = copies[0];
    copies[1].bufferOffset = pixels * sizeof(float);
    copies[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    backend->vk.vkCmdCopyBufferToImage(cmd, buffer->buffer, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, copies);
    cropped_depth_transition(backend, cmd, dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              backend->shader_stages, VK_ACCESS_2_SHADER_READ_BIT, 0);
    return true;
}
#else
bool gpu_fp_cropped_depth_pipeline_ready(void) { return false; }
bool gpu_fp_cropped_depth_create_pipeline(s_gpu_fastpath *) { return false; }
void gpu_fp_cropped_depth_destroy_pipeline(s_gpu_fastpath *) {}
bool gpu_fp_cropped_depth_dispatch(s_gpu_fastpath *, s_gpu_image *, s_gpu_image *, s_gpu_buffer *,
                                   uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
#endif

bool gpu_fp_decode_7e3(s_gpu_fastpath *fp, s_gpu_image *source, s_gpu_image *destination)
{
    if (fp == 0 || source == 0 || destination == 0)
        return false;
    return vulkan_cmd_decode_7e3(vk_of(fp), reinterpret_cast<s_vulkan_image *>(source),
                                 reinterpret_cast<s_vulkan_image *>(destination)) != 0;
}
