// port/sdk/d3d/gpu_fastpath.h: backend-neutral native fast-path seam for the Xenos frontend (vulkan_device.cpp).
// Declares only opaque handles and plain data; Vulkan implements it in vulkan_fastpath.cpp, while Direct3D 12 returns
// null from gpu_fp_from_device() and stays on the generic gpu_backend.h path.
#ifndef PORT_GPU_FASTPATH_H
#define PORT_GPU_FASTPATH_H

#include "gpu_backend.h"

#define GPU_FP_MAX_FRAMES 4u

struct s_gpu_fastpath;
struct s_gpu_fp_buffer;

struct s_gpu_fp_bindless_token {
    uint32_t slot;
    uint32_t epoch;
};

struct alignas(4) s_gpu_fp_dynamic_state {
    uint8_t opaque[128];
};

struct s_gpu_fp_memexport_range {
    uint64_t base;
    uint64_t end;
    bool write;
};

s_gpu_fastpath *gpu_fp_from_device(s_gpu_backend *device);
// Without the fast path (no device addresses): the next gpu_cmd_dispatch's memexport ranges, so the Vulkan backend
// batches dispatches that touch different records of one buffer (vulkan_gpu.cpp). Ignored by other backends.
extern "C" void vulkan_gpu_memexport_ranges(s_gpu_backend *gpu, const s_gpu_fp_memexport_range *ranges, uint32_t count);
bool gpu_fp_supports_xenos_abi6(s_gpu_fastpath *fp);
uint32_t gpu_fp_frame_count(const s_gpu_fastpath *fp);
uint32_t gpu_fp_frame_index(const s_gpu_fastpath *fp);
uint32_t gpu_fp_view_epoch(const s_gpu_fastpath *fp);
uint64_t gpu_fp_bindless_serial(const s_gpu_fastpath *fp);
uint32_t gpu_fp_bindless_revision(const s_gpu_fastpath *fp);

void gpu_fp_bindless_set_dummy_view(s_gpu_fastpath *fp, uint32_t binding, gpu_view view);
void gpu_fp_bindless_set_dummy_sampler(s_gpu_fastpath *fp, gpu_sampler sampler);
void gpu_fp_bindless_destroy(s_gpu_fastpath *fp);
void gpu_fp_bindless_pin(s_gpu_fastpath *fp, uint32_t binding, uint32_t slot);
s_gpu_fp_bindless_token *gpu_fp_view_token(s_gpu_image *owner, gpu_view view, uint32_t binding);
uint32_t gpu_fp_bindless_slot_view(s_gpu_fastpath *fp, uint32_t dim, gpu_view view, s_gpu_fp_bindless_token *token);
uint32_t gpu_fp_bindless_slot_sampler(s_gpu_fastpath *fp, gpu_sampler sampler, s_gpu_fp_bindless_token *token);

bool gpu_fp_viewport_cache_valid(const s_gpu_fastpath *fp, const void *cached_cmd, uint32_t cached_epoch);
void gpu_fp_viewport_cache_record(const s_gpu_fastpath *fp, const void **out_cmd, uint32_t *out_epoch);
void gpu_fp_rendering_size(const s_gpu_fastpath *fp, uint32_t *out_width, uint32_t *out_height);
void gpu_fp_set_viewport(s_gpu_fastpath *fp, float x, float y, float w, float h, float min_depth, float max_depth);
void gpu_fp_set_scissor(s_gpu_fastpath *fp, int32_t x, int32_t y, uint32_t w, uint32_t h);

void gpu_fp_translate_dynamic_state(const s_gpu_graphics_state *state, s_gpu_fp_dynamic_state *out_dyn);
bool gpu_fp_pipeline_is_dynamic(const s_gpu_pipeline *pipeline);
void gpu_fp_bind_pipeline(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline);
void gpu_fp_bind_pipeline_dyn(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline, const s_gpu_fp_dynamic_state *dyn);
void gpu_fp_bind_group(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline, uint32_t set_index, gpu_bind_group group,
                       uint32_t dyn_count, const uint32_t *dyn_offsets);
void gpu_fp_bind_group_pair(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline, gpu_bind_group set0,
                            uint32_t dyn_count, const uint32_t *dyn_offsets, gpu_bind_group set1);
void gpu_fp_bind_vertex_buffer(s_gpu_fastpath *fp, uint32_t slot, s_gpu_buffer *buffer, uint64_t offset,
                               uint32_t stride);
void gpu_fp_draw_indexed_u32(s_gpu_fastpath *fp, s_gpu_buffer *index_buffer, uint64_t offset, uint32_t index_count,
                             uint32_t instance_count, uint32_t first, int32_t vertex_offset, uint32_t first_instance);
void gpu_fp_draw(s_gpu_fastpath *fp, uint32_t count, uint32_t instances, uint32_t start, uint32_t first_instance);
void gpu_fp_dispatch(s_gpu_fastpath *fp, uint32_t groups_x, uint32_t groups_y, uint32_t groups_z);
void gpu_fp_flush_memexports(s_gpu_fastpath *fp);
void gpu_fp_dispatch_memexport(s_gpu_fastpath *fp, uint32_t groups, const s_gpu_fp_memexport_range *ranges,
                               uint32_t count);
struct xe_push_v6;
void gpu_fp_bind_xenos_v6(s_gpu_fastpath *fp, const s_gpu_pipeline *pipeline, const s_gpu_fp_dynamic_state *dynamic,
                          const xe_push_v6 *push, gpu_bind_group set0, const uint32_t offsets[4]);

s_gpu_fp_buffer *gpu_fp_create_upload_storage_buffer(s_gpu_fastpath *fp, uint64_t size, void **out_mapped,
                                                     uint64_t *out_address);
void gpu_fp_destroy_buffer(s_gpu_fastpath *fp, s_gpu_fp_buffer *buffer);

void gpu_fp_color_snapshot_sampleable(s_gpu_fastpath *fp, s_gpu_image *image);
bool gpu_fp_image_layout_is_general(const s_gpu_image *image);
bool gpu_fp_image_layout_is_undefined(const s_gpu_image *image);

bool gpu_fp_cropped_depth_pipeline_ready(void);
bool gpu_fp_cropped_depth_create_pipeline(s_gpu_fastpath *fp);
void gpu_fp_cropped_depth_destroy_pipeline(s_gpu_fastpath *fp);
bool gpu_fp_cropped_depth_dispatch(s_gpu_fastpath *fp, s_gpu_image *src_image, s_gpu_image *dst_image,
                                   s_gpu_buffer *ring_buffer, uint32_t params_offset, uint32_t params_size,
                                   uint32_t width, uint32_t height, uint32_t dest_x, uint32_t dest_y);
bool gpu_fp_decode_7e3(s_gpu_fastpath *fp, s_gpu_image *source, s_gpu_image *destination);

#endif
