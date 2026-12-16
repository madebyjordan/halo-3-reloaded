// port/sdk/d3d: the Direct3D 11 backend of the GPU seam (gpu_backend.h), Windows only, for GPUs whose Direct3D 11 driver
// is the best they have (feature level 11_0: Intel HD 4000 and later, GCN 1, Kepler, Fermi, HD 5000/6000). Host C++
// (halo3_gpu): no exceptions, RTTI or dynamic initializers; the C library through gpu_crt.h; Direct3D 11 and DXGI
// through d3d11_mini.h, with d3d11.dll and dxgi.dll opened at run time (no import of either).
//
// What it maps the seam onto:
//   - shaders: the DXBC pack (shaderpack --dxbc, dxbc.odin): each module's reflection (RDEF) names the universal
//     layout's textures and samplers it reads in its own compacted slots t0.. / s0.., which prepare() fills from the
//     bound texture group; views cannot swizzle, so each slot's swizzle goes to the shader in cbuffer b6;
//   - constant blocks: the frontend writes them into its upload ring (a CPU copy here: Direct3D 11 has no persistent
//     mapping); each block is copied into its own dynamic constant buffer b0-b5 when the range bound changed;
//   - upload buffers: the CPU copy plus a default-usage twin; the ranges a draw reads (vertex streams, indices, copy
//     sources) go up with UpdateSubresource right before it, in order with the commands (the immediate context);
//   - readback buffers: the CPU copy plus a staging twin; gpu_buffer_invalidate maps it (and any staging textures
//     copied for it) into the copy;
//   - pipelines: shader objects made once per module (on any thread), state objects per pipeline (the runtime shares
//     identical ones); no pipeline cache file;
//   - what Direct3D 11 cannot do with a copy (scaled or converting blits, partial depth / stencil copies, rectangle
//     clears, the letterboxed present) through d3d11_copy.hlsl, and the six compute helpers as shader model 5.0.
// Diagnostics: HALO3_D3D11_DEBUG=1 makes the device with the debug layer; HALO3_D3D11_DEVICE=<n> picks an adapter.
#ifdef _WIN32

#include "gpu_backend.h"
#include "gpu_crt.h"
#include "d3d11_mini.h"
#include "../../shaders/shader_pack.h"
#include "../../shaders/xenos_spirv_abi.h"
#include "../kernel/win32_host.h"
#include "../runtime/port_runtime.h"

#include "d3d11_shaders_dxbc.h"

PORT_HOST_IMPORT(void *, LoadLibraryA, 4, (const char *name));
PORT_HOST_IMPORT(void *, GetProcAddress, 8, (void *module, const char *name));
PORT_HOST_IMPORT(int, FreeLibrary, 4, (void *module));
PORT_HOST_IMPORT(void, Sleep, 4, (uint32_t milliseconds));

namespace {

using namespace d3d11;

// ---- sizes ----

const uint32_t k_group_images = XE_BINDING_SAMPLER;                  // 0-127 of bind group 1
const uint32_t k_group_samplers = 6u * XE_SAMPLER_VARIANT_STRIDE;     // 128-319
const uint32_t k_blocks = XE_BINDING_VERTEX_FETCH + 1u;               // the six constant blocks b0-b5
const uint32_t k_slot_swizzle = 6;                                    // b6: the shaders' texture swizzles
const uint32_t k_slot_pass = 7;                                       // b7: the backend's own passes' constants
const uint32_t k_max_textures = 32;                                   // a module's texture slots (dxbc.odin)
const uint32_t k_max_samplers = 16;
const uint32_t k_stream_slot = 32;                                    // t32-t47: the vertex streams
const uint32_t k_streams = XE_D3D12_VERTEX_STREAMS;
const uint32_t k_exports = XE_D3D12_MEMEXPORT_BUFFERS;
const uint32_t k_export_slot = 4;                                     // u4-u7: the memexport buffers
const uint32_t k_occlusion_records = 1024;                            // per frame: gpu_occlusion_begin's records
const uint32_t k_occlusion_record_queries = 8;                        // renderings one record counts
const uint32_t k_identity_swizzle = 0x06050403u;                      // r, g, b, a (e_gpu_swizzle codes)
const uint32_t k_keep_targets = 0xffffffffu;                          // D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL

// the size of each constant block (xenos_spirv_abi.h; the translated shaders' cbuffers)
const uint32_t k_block_size[k_blocks] = { (uint32_t)sizeof(xe_system), 4096u, 4096u, (uint32_t)sizeof(xe_bool_loop),
                                          (uint32_t)sizeof(xe_fetch), (uint32_t)sizeof(xe_vertex_fetch) };

// ---- small containers (plain data) ----

template <typename T> struct s_array {
    T *items;
    uint32_t count, capacity;
    T *push()
    {
        if (count == capacity) {
            const uint32_t grown = capacity != 0 ? capacity * 2u : 16u;
            T *more = (T *)realloc(items, grown * sizeof(T));
            if (more == 0)
                return 0;
            items = more;
            capacity = grown;
        }
        memset(&items[count], 0, sizeof(T));
        return &items[count++];
    }
    void release()
    {
        free(items);
        items = 0;
        count = capacity = 0;
    }
};

uint32_t align_up(uint32_t value, uint32_t alignment) { return (value + alignment - 1u) / alignment * alignment; }

template <typename T> void release(T *&object)
{
    if (object != 0) {
        object->lpVtbl->Release(object);
        object = 0;
    }
}

// ---- formats ----

enum e_aspect {
    k_aspect_color = 1,
    k_aspect_depth = 2,
    k_aspect_stencil = 4,
};

struct s_format {
    DXGI_FORMAT format;   // the view / target format (UNKNOWN: not an image format here)
    DXGI_FORMAT resource; // the resource's (typeless for sampled depth / stencil)
    DXGI_FORMAT depth;    // depth plane SRV
    DXGI_FORMAT stencil;  // stencil plane SRV
    uint8_t mapping[4];   // which DXGI component holds the format's R, G, B, A (the packed 16-bit formats)
    uint8_t aspect;
};

#define F_COLOR(f) { f, f, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, { 0, 1, 2, 3 }, k_aspect_color }
#define F_NONE { DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, { 0, 1, 2, 3 }, 0 }
const s_format k_formats[] = {
    F_NONE,
    F_COLOR(DXGI_FORMAT_R8G8B8A8_UNORM), F_COLOR(DXGI_FORMAT_R8G8B8A8_SNORM), F_NONE, F_NONE,
    F_COLOR(DXGI_FORMAT_R8G8B8A8_UINT), F_COLOR(DXGI_FORMAT_R8G8B8A8_SINT), F_COLOR(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB),
    F_COLOR(DXGI_FORMAT_B8G8R8A8_UNORM), F_NONE, F_NONE, F_NONE, F_NONE, F_NONE, F_COLOR(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB),
    F_COLOR(DXGI_FORMAT_R10G10B10A2_UNORM), F_NONE, F_NONE, F_NONE, F_COLOR(DXGI_FORMAT_R10G10B10A2_UINT), F_NONE,
    F_COLOR(DXGI_FORMAT_R16G16_UNORM), F_COLOR(DXGI_FORMAT_R16G16_SNORM), F_NONE, F_NONE,
    F_COLOR(DXGI_FORMAT_R16G16_UINT), F_COLOR(DXGI_FORMAT_R16G16_SINT), F_COLOR(DXGI_FORMAT_R16G16_FLOAT),
    F_COLOR(DXGI_FORMAT_R16G16B16A16_UNORM), F_COLOR(DXGI_FORMAT_R16G16B16A16_SNORM), F_NONE, F_NONE,
    F_COLOR(DXGI_FORMAT_R16G16B16A16_UINT), F_COLOR(DXGI_FORMAT_R16G16B16A16_SINT),
    F_COLOR(DXGI_FORMAT_R16G16B16A16_FLOAT),
    F_COLOR(DXGI_FORMAT_R32_UINT), F_COLOR(DXGI_FORMAT_R32_SINT), F_COLOR(DXGI_FORMAT_R32_FLOAT),
    F_COLOR(DXGI_FORMAT_R32G32_UINT), F_COLOR(DXGI_FORMAT_R32G32_SINT), F_COLOR(DXGI_FORMAT_R32G32_FLOAT),
    F_COLOR(DXGI_FORMAT_R32G32B32_UINT), F_COLOR(DXGI_FORMAT_R32G32B32_SINT), F_COLOR(DXGI_FORMAT_R32G32B32_FLOAT),
    F_COLOR(DXGI_FORMAT_R32G32B32A32_UINT), F_COLOR(DXGI_FORMAT_R32G32B32A32_SINT),
    F_COLOR(DXGI_FORMAT_R32G32B32A32_FLOAT),
    F_COLOR(DXGI_FORMAT_R8_UNORM), F_COLOR(DXGI_FORMAT_R8_SNORM),
    F_COLOR(DXGI_FORMAT_R8G8_UNORM), F_COLOR(DXGI_FORMAT_R8G8_SNORM),
    F_COLOR(DXGI_FORMAT_R16_UNORM), F_COLOR(DXGI_FORMAT_R16_SNORM), F_COLOR(DXGI_FORMAT_R16_FLOAT),
    // the packed 16-bit formats (d3d12_backend.cpp): where the device has no DXGI form of them (Direct3D 11.0 runtimes)
    // they are kept as R8G8B8A8_UNORM, widened on upload (s_image::widen)
    { DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, { 1, 0, 3, 2 },
      k_aspect_color },
    { DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, { 2, 1, 0, 3 },
      k_aspect_color },
    F_COLOR(DXGI_FORMAT_B5G5R5A1_UNORM),
    F_COLOR(DXGI_FORMAT_BC1_UNORM), F_COLOR(DXGI_FORMAT_BC1_UNORM_SRGB),
    F_COLOR(DXGI_FORMAT_BC2_UNORM), F_COLOR(DXGI_FORMAT_BC2_UNORM_SRGB),
    F_COLOR(DXGI_FORMAT_BC3_UNORM), F_COLOR(DXGI_FORMAT_BC3_UNORM_SRGB),
    F_COLOR(DXGI_FORMAT_BC4_UNORM), F_COLOR(DXGI_FORMAT_BC5_UNORM), F_COLOR(DXGI_FORMAT_BC5_SNORM),
    { DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
      DXGI_FORMAT_X24_TYPELESS_G8_UINT, { 0, 0, 0, 0 }, k_aspect_depth | k_aspect_stencil },
    { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS,
      DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, { 0, 0, 0, 0 }, k_aspect_depth | k_aspect_stencil },
};
#undef F_COLOR
#undef F_NONE
static_assert(sizeof(k_formats) / sizeof(k_formats[0]) == k_gpu_format_count, "a DXGI format per e_gpu_format");

const s_format &format_of(uint32_t format) { return k_formats[format < k_gpu_format_count ? format : 0u]; }

bool format_is_bc(uint32_t format) { return format >= k_gpu_format_bc1_rgba_unorm && format <= k_gpu_format_bc5_snorm; }

bool format_is_packed16(uint32_t format)
{
    return format == k_gpu_format_b4g4r4a4_unorm_pack16 || format == k_gpu_format_b5g6r5_unorm_pack16 ||
           format == k_gpu_format_a1r5g5b5_unorm_pack16;
}

// The format a block-compressed image is kept in when its top level is not whole blocks (Direct3D 11 needs them).
uint32_t bc_decoded_format(uint32_t format)
{
    switch (format) {
    case k_gpu_format_bc1_rgba_srgb:
    case k_gpu_format_bc2_srgb:
    case k_gpu_format_bc3_srgb: return k_gpu_format_r8g8b8a8_srgb;
    case k_gpu_format_bc4_unorm: return k_gpu_format_r8_unorm;
    case k_gpu_format_bc5_unorm: return k_gpu_format_r8g8_unorm;
    case k_gpu_format_bc5_snorm: return k_gpu_format_r8g8_snorm;
    default: return k_gpu_format_r8g8b8a8_unorm;
    }
}

bool format_is_integer(uint32_t format)
{
    switch (format) {
    case k_gpu_format_r8g8b8a8_uint: case k_gpu_format_r8g8b8a8_sint: case k_gpu_format_a2b10g10r10_uint:
    case k_gpu_format_r16g16_uint: case k_gpu_format_r16g16_sint: case k_gpu_format_r16g16b16a16_uint:
    case k_gpu_format_r16g16b16a16_sint: case k_gpu_format_r32_uint: case k_gpu_format_r32_sint:
    case k_gpu_format_r32g32_uint: case k_gpu_format_r32g32_sint: case k_gpu_format_r32g32b32_uint:
    case k_gpu_format_r32g32b32_sint: case k_gpu_format_r32g32b32a32_uint: case k_gpu_format_r32g32b32a32_sint:
        return true;
    default: return false;
    }
}

// The swizzle code a shader applies to a view's texels (dxbc.odin xe_swizzle: one e_gpu_swizzle byte per component,
// 1 zero, 2 one, 3-6 r-a; k_identity_swizzle passes them through): the view's swizzle (GPU_SWIZZLE) through the
// format's own component order.
uint32_t swizzle_code(const s_format &format, uint32_t swizzle)
{
    uint32_t code = 0;
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t s = (swizzle >> (8u * i)) & 0xffu;
        uint32_t c;
        if (s == k_gpu_swizzle_zero)
            c = 1u;
        else if (s == k_gpu_swizzle_one)
            c = 2u;
        else
            c = 3u + format.mapping[s >= k_gpu_swizzle_r && s <= k_gpu_swizzle_a ? s - k_gpu_swizzle_r : i];
        code |= c << (8u * i);
    }
    return code;
}

// ---- objects ----

struct s_d3d11;
struct s_image;

// A readback buffer's pending copy out of a texture: a staging texture whose rows go to `offset` when the buffer is
// invalidated.
struct s_pending_rows {
    ID3D11Resource *staging;
    uint32_t offset;
    uint32_t row_bytes;
    uint32_t rows;
    uint32_t pitch;       // bytes between rows in the buffer
    uint32_t staging_width, staging_height;
    DXGI_FORMAT staging_format;
};

// A staging texture kept for reuse (readbacks of one size and format each frame).
struct s_staging {
    ID3D11Resource *resource;
    uint32_t width, height;
    DXGI_FORMAT format;
};

struct s_buffer {
    ID3D11Buffer *buffer;     // device memory and upload buffers: the GPU buffer; readback: the staging buffer
    ID3D11ShaderResourceView *srv; // raw views (storage use)
    ID3D11UnorderedAccessView *uav;
    uint32_t size;            // as asked for
    uint32_t allocated;
    uint32_t usage;           // e_gpu_buffer_usage
    uint32_t memory;          // e_gpu_memory_usage
    uint8_t *mapped;          // upload / readback: the CPU copy the frontend sees
    // upload: the ranges sent up since sync_serial's frame began (a few, to skip repeats)
    uint32_t sync_serial;
    uint32_t sync_count;
    uint32_t sync_begin[8], sync_end[8];
    // readback: GPU writes since the last invalidate
    uint32_t written;
    s_array<s_pending_rows> pending;
    // device memory read as a vertex stream by a draw that also exports into it (a buffer cannot be a shader's
    // reading and writing view at once): the copy the stream reads, refreshed before each such draw
    s_buffer *alias;
};

// A view as the shaders see it: the SRV and the swizzle they apply to its texels.
struct s_view {
    s_image *image;
    ID3D11ShaderResourceView *srv;
    uint32_t swizzle;         // code (swizzle_code)
};

struct s_image {
    ID3D11Resource *resource;
    s_gpu_image_desc desc;    // as made (defaults filled in)
    uint32_t internal_format; // the e_gpu_format the resource holds
    uint32_t decode_bc;       // uploads decode its blocks into internal_format
    uint32_t widen;           // a packed 16-bit format kept as R8G8B8A8 (uploads widen it)
    uint32_t aspect;
    uint32_t bind;            // D3D11_BIND_*
    s_view view;              // desc.view_type, desc.swizzle
    s_view sampled_view;      // depth images: the depth plane, RRRR
    s_view stencil_view;      // depth images: the stencil plane (in .y)
    s_view raw_view;          // a 2D (3D) view without swizzle (copy and helper sources)
    s_view array_view;        // made on first use
    s_view swizzled[8];       // other swizzles of `view`'s SRV
    uint32_t swizzled_count;
    ID3D11RenderTargetView *rtv;
    ID3D11DepthStencilView *dsv;
    ID3D11UnorderedAccessView *uav;
};

struct s_sampler {
    ID3D11SamplerState *state;
};

enum e_shader_kind {
    k_kind_pixel = 0,
    k_kind_vertex = 1,
    k_kind_geometry = 2,
    k_kind_hull = 3,
    k_kind_domain = 4,
    k_kind_compute = 5,
    k_kind_count = 6,
};

// A pack module: its code, kind and what its reflection binds, and its shader object (made on first use, any thread).
struct s_shader {
    const void *code;
    size_t size;
    uint32_t kind;            // e_shader_kind
    IUnknown *object;
    uint32_t failed;
    uint8_t texture_count, sampler_count;
    uint16_t textures[k_max_textures]; // the group's image slot (0-127) per t slot
    uint16_t samplers[k_max_samplers]; // the group's sampler slot (128-319) per s slot
    uint32_t streams;         // reads the vertex streams (t32-t47)
    uint32_t exports;         // writes the memexport buffers (u4-u7)
};

enum e_layout_kind {
    k_layout_xenos = 0,
};

enum e_bind_layout_kind {
    k_bind_constants = 0,
    k_bind_textures = 1,
};

struct s_bind_layout {
    uint32_t kind;
};

struct s_pipeline_layout {
    uint32_t kind;
};

struct s_pipeline {
    uint32_t bind_point;      // e_gpu_bind_point
    s_shader *stages[k_kind_count];
    ID3D11BlendState *blend;
    ID3D11DepthStencilState *depth;
    ID3D11RasterizerState *raster;
    uint32_t topology;
    uint32_t stencil_reference;
    uint32_t uses_blend_factor;
    uint32_t alpha_splat;
    float blend_factor[4];
};

// A bind group: group 0 the six constant blocks (buffer + offset), group 1 the views and samplers.
struct s_group {
    uint32_t kind;
    uint32_t lifetime;
    uint32_t frame_serial;
    s_buffer *buffers[k_blocks];
    uint32_t offsets[k_blocks];
    // the views and samplers written, each with a reference of the group's own: the frontend may destroy an image or
    // sampler a cached or this frame's group still names (Direct3D 12's groups hold descriptor copies; here the group
    // must not reach into a freed s_image, nor hand the driver a released view)
    ID3D11ShaderResourceView *srvs[k_group_images];
    uint32_t swizzles[k_group_images];
    ID3D11SamplerState *samplers[k_group_samplers];
    uint32_t highest_view, highest_sampler; // one past the last slot written (what group_release walks)
    s_group *next_free;
};

enum e_retired_kind {
    k_retired_buffer = 0,
    k_retired_image,
    k_retired_group,
    k_retired_sampler,
};

struct s_retired {
    uint32_t kind;
    void *object;
};

struct s_occlusion_record {
    uint32_t queries[k_occlusion_record_queries];
    uint32_t query_count;
};

struct s_frame {
    ID3D11Query *done;        // an event query ended after the frame's commands
    uint32_t serial;
    uint32_t submitted;       // `done` was ended for `serial`
    s_array<s_retired> retired;
    s_array<s_group *> groups;
    s_array<ID3D11Query *> occlusion_queries; // grown as needed; `occlusion_used` of them this frame
    uint32_t occlusion_used;
    s_occlusion_record *records;
    uint32_t occlusion_records;
    uint32_t results_serial;
    uint32_t result_count;
    uint64_t *results;
    ID3D11Query *timestamp_disjoint, *timestamp_begin, *timestamp_end;
    uint32_t timestamps_written;
    uint32_t acquired;
};

// What one shader stage has bound (k_none / 0 where unknown).
struct s_stage_binding {
    IUnknown *shader;
    uint32_t valid;           // the arrays below are what the context has
    uint32_t srv_count, sampler_count;
    ID3D11ShaderResourceView *srvs[k_max_textures];
    ID3D11SamplerState *samplers[k_max_samplers];
    uint32_t streams_valid;
    ID3D11ShaderResourceView *streams[XE_D3D12_VERTEX_STREAMS];
};

// What the frontend bound for one bind point (graphics, compute).
struct s_bind_state {
    const s_pipeline *pipeline;
    s_buffer *cb_buffer[k_blocks];
    uint32_t cb_offset[k_blocks];
    const s_group *textures;
    s_buffer *streams[XE_D3D12_VERTEX_STREAMS];
    s_buffer *exports[XE_D3D12_MEMEXPORT_BUFFERS];
};

// A constant block's buffer and what it holds.
struct s_block {
    ID3D11Buffer *buffer;
    const s_buffer *source;
    uint32_t offset;
    uint32_t serial;          // the frame the copy was made in (the ring is rewritten every frame)
    uint32_t size;            // the bytes `shadow` holds (what the buffer has, zeros after)
    uint8_t *shadow;          // what the buffer holds: a range of equal bytes is not uploaded again (most draws)
};

enum e_pass {
    k_pass_copy_color = 0,
    k_pass_copy_present,
    k_pass_copy_depth,
    k_pass_copy_stencil,
    k_pass_clear,
    k_pass_copy_buffer,
    k_pass_pwl_decode,
    k_pass_pwl_encode,
    k_pass_count,
};

enum e_helper {
    k_helper_7e3 = 0,
    k_helper_pwl_decode,
    k_helper_pwl_encode,
    k_helper_depth_20e4,
    k_helper_depth_unorm24,
    k_helper_display_gamma,
    k_helper_resolve_scale,
    k_helper_downscale,
    k_helper_count,
};

// the constants of d3d11_copy.hlsl (cbuffer copy_constants, b7)
struct s_pass_constants {
    int32_t source_rect[4];
    int32_t destination_rect[4];
    uint32_t options[4];
    float clear_color[4];
    float clear_depth[4];
};

enum e_stage_slot {
    k_stage_vs = 0,
    k_stage_hs,
    k_stage_ds,
    k_stage_gs,
    k_stage_ps,
    k_stage_cs,
    k_stage_count,
};

struct s_d3d11 {
    s_gpu_backend base; // first: the seam's s_gpu_backend * is this object
    gpu_log_function log;
    void *log_context;
    void *d3d11_module, *dxgi_module, *user32_module;
    int(__stdcall *get_client_rect)(HWND window, struct RECT32 *rect);
    ID3D11Device *device;
    ID3D11DeviceContext *context;
    IDXGIFactory5 *factory;   // as IDXGIFactory1 (CreateSwapChain); factory2 / factory5 QueryInterface'd
    IDXGIFactory5 *factory2;
    IDXGIFactory5 *factory5;
    uint32_t feature_level;
    uint32_t debug;
    uint32_t tearing;
    uint32_t format_support[k_gpu_format_count];
    uint32_t packed16_native[3]; // B4G4R4A4 / B5G6R5 / B5G5R5A1 have their DXGI formats here
    uint32_t depth_format;
    // frames
    s_frame frames[GPU_FRAMES_MAX];
    uint32_t frame_count, frame_index, frame_serial;
    uint32_t recording;
    // bindings
    s_bind_state bind[2];
    s_stage_binding stages[k_stage_count];
    s_block blocks[k_blocks];
    ID3D11Buffer *swizzle_buffers[3]; // vertex stage (VS / DS), pixel, compute
    uint32_t swizzle_set[3][k_max_textures];
    uint32_t swizzle_valid[3];
    ID3D11Buffer *pass_buffer;        // b7
    ID3D11BlendState *blend_set;
    float blend_factor_set[4];
    ID3D11DepthStencilState *depth_set;
    uint32_t stencil_ref_set;
    ID3D11RasterizerState *raster_set;
    uint32_t topology_set;
    uint32_t state_valid;             // the five above are what the context has
    uint32_t stencil_wanted;
    float blend_wanted[4];
    D3D11_VIEWPORT viewport;
    D3D11_RECT scissor;
    uint32_t viewport_valid, scissor_valid;
    s_buffer *index_buffer;
    uint32_t index_offset, index_type, index_valid;
    ID3D11UnorderedAccessView *ps_uavs[XE_D3D12_MEMEXPORT_BUFFERS];
    uint32_t ps_uavs_bound;
    ID3D11UnorderedAccessView *cs_uavs[XE_D3D12_MEMEXPORT_BUFFERS];
    uint32_t cs_uavs_bound;
    // rendering
    uint32_t rendering, rendering_width, rendering_height;
    s_image *colors[GPU_MAX_COLOR_ATTACHMENTS];
    uint32_t color_count;
    s_image *depth;
    uint32_t targets_bound;           // the context has render targets bound (unbound between renderings)
    // occlusion
    uint32_t occlusion_active;        // record + 1
    uint32_t occlusion_running;       // query + 1 in the current rendering
    // objects
    s_array<s_group *> cached_groups;
    s_group *free_groups;
    s_array<s_shader *> modules;
    s_pipeline_layout xenos_layout;
    s_bind_layout bind_layouts[2];
    IUnknown *passes[k_pass_count];
    ID3D11VertexShader *pass_vs;
    ID3D11SamplerState *linear_clamp;
    ID3D11RasterizerState *pass_raster;
    ID3D11DepthStencilState *pass_depth_off;
    ID3D11BlendState *pass_blend;
    ID3D11BlendState *clear_blends[1u << GPU_MAX_COLOR_ATTACHMENTS];
    ID3D11DepthStencilState *clear_depths[4];
    ID3D11DepthStencilState *copy_depth_state;
    ID3D11DepthStencilState *copy_stencil_states[8];
    s_array<s_staging> staging_pool;  // staging textures of applied readbacks, for the next
    ID3D11ComputeShader *helpers[k_helper_count];
    uint32_t helper_failed[k_helper_count];
    uint32_t pipelines_created;
    uint32_t memory_failures;
    uint32_t view_epoch;
    s_gpu_stats stats;
    uint64_t reported;
    // presentation
    HWND window;
    IDXGISwapChain1 *swapchain;
    ID3D11RenderTargetView *back_buffer;
    uint32_t swapchain_width, swapchain_height;
    uint32_t swapchain_flags;
    uint32_t flip_model;
    uint32_t vsync;
    uint32_t present_pending;
    gpu_checkpoint_describe_function describe;
    void *describe_context;
};

struct RECT32 {
    int32_t left, top, right, bottom;
};

s_d3d11 *self_of(s_gpu_backend *gpu) { return (s_d3d11 *)gpu; }
const s_d3d11 *self_of(const s_gpu_backend *gpu) { return (const s_d3d11 *)gpu; }

struct s_gpu_handle_value {
    uintptr_t raw;
    operator uint64_t() const { return (uint64_t)raw; }
    template <typename H> operator H *() const { return (H *)raw; }
};
template <typename T> s_gpu_handle_value handle_of(T *pointer) { return {(uintptr_t)pointer}; }
template <typename T, typename H> T *pointer_of(H handle) { return (T *)(uintptr_t)handle; }

// ---- logging ----

void log_text(s_d3d11 *d, const char *format, ...)
{
    char text[1024];
    __builtin_va_list arguments;
    __builtin_va_start(arguments, format);
    int length = _vsnprintf(text, sizeof(text) - 2, format, arguments);
    __builtin_va_end(arguments);
    if (length < 0 || (size_t)length > sizeof(text) - 2)
        length = (int)(sizeof(text) - 2);
    text[length] = '\n';
    text[length + 1] = '\0';
    d->log(d->log_context, text);
}

void default_log(void *, const char *text) { port_write_error(text); }

enum e_report {
    k_report_fan = 0,
    k_report_point_fill,
    k_report_constant_alpha,
    k_report_v2,
    k_report_library,
    k_report_copy_format,
    k_report_depth_copy,
    k_report_storage_view,
    k_report_vertex_buffer,
    k_report_layout,
    k_report_block_source,
    k_report_buffer_image,
    k_report_image_buffer,
    k_report_widen_copy,
    k_report_stream_export_alias,
    k_report_shader,
    k_report_restart,
};

bool report_once(s_d3d11 *d, uint32_t bit)
{
    if ((d->reported & (1ull << bit)) != 0)
        return false;
    d->reported |= 1ull << bit;
    return true;
}

void note_memory_failure(s_d3d11 *d, HRESULT result)
{
    if (result == E_OUTOFMEMORY)
        __atomic_fetch_add(&d->memory_failures, 1u, __ATOMIC_RELAXED);
}

const char *hresult_text(HRESULT result)
{
    switch ((uint32_t)result) {
    case 0x80070057u: return "E_INVALIDARG";
    case 0x8007000Eu: return "E_OUTOFMEMORY";
    case 0x80004005u: return "E_FAIL";
    case 0x80004002u: return "E_NOINTERFACE";
    case 0x887A0001u: return "DXGI_ERROR_INVALID_CALL";
    case 0x887A0005u: return "DXGI_ERROR_DEVICE_REMOVED";
    case 0x887A0006u: return "DXGI_ERROR_DEVICE_HUNG";
    case 0x887A0007u: return "DXGI_ERROR_DEVICE_RESET";
    case 0x887A0020u: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case 0x887A0004u: return "DXGI_ERROR_UNSUPPORTED";
    case 0x887A0002u: return "DXGI_ERROR_NOT_FOUND";
    default: return "HRESULT";
    }
}

gpu_result result_of(HRESULT result)
{
    if (SUCCEEDED(result))
        return k_gpu_ok;
    switch ((uint32_t)result) {
    case 0x8007000Eu: return k_gpu_out_of_memory;
    case 0x887A0005u:
    case 0x887A0006u:
    case 0x887A0007u:
    case 0x887A0020u: return k_gpu_device_lost;
    case 0x887A0004u: return k_gpu_unsupported;
    default: return k_gpu_error;
    }
}

void report_device_removed(s_d3d11 *d, const char *where)
{
    const HRESULT reason = d->device != 0 ? d->device->lpVtbl->GetDeviceRemovedReason(d->device) : (HRESULT)0x80004005u;
    log_text(d, "d3d11: the device was removed (%s; reason %s %08x)", where, hresult_text(reason), (uint32_t)reason);
}

// ---- deferred destruction ----
//
// Direct3D 11 keeps an object the GPU still uses alive by itself; what is deferred here is the backend's own memory,
// which bind groups and bindings of the frame being recorded may still point at: freed when the frame slot that
// retired it is begun again.

void buffer_release(s_d3d11 *d, s_buffer *buffer);
void image_release(s_d3d11 *d, s_image *image);
void group_release(s_d3d11 *d, s_group *group);

void forget_object(s_d3d11 *d, const void *object)
{
    for (s_bind_state &b : d->bind) {
        if (b.textures == object)
            b.textures = 0;
        for (uint32_t i = 0; i < k_blocks; i++)
            if (b.cb_buffer[i] == object)
                b.cb_buffer[i] = 0;
        for (uint32_t s = 0; s < k_streams; s++)
            if (b.streams[s] == object)
                b.streams[s] = 0;
        for (uint32_t e = 0; e < k_exports; e++)
            if (b.exports[e] == object)
                b.exports[e] = 0;
    }
    for (s_block &block : d->blocks)
        if (block.source == object)
            block.source = 0;
    if (d->index_buffer == object) {
        d->index_buffer = 0;
        d->index_valid = 0;
    }
}

void destroy_one(s_d3d11 *d, const s_retired &r)
{
    switch (r.kind) {
    case k_retired_buffer: buffer_release(d, (s_buffer *)r.object); break;
    case k_retired_image: image_release(d, (s_image *)r.object); break;
    case k_retired_group: group_release(d, (s_group *)r.object); break;
    default: {
        s_sampler *sampler = (s_sampler *)r.object;
        release(sampler->state);
        free(sampler);
        break;
    }
    }
}

void destroy_retired(s_d3d11 *d, s_frame &frame)
{
    for (uint32_t i = 0; i < frame.retired.count; i++)
        destroy_one(d, frame.retired.items[i]);
    frame.retired.count = 0;
}

void retire(s_d3d11 *d, uint32_t kind, void *object)
{
    forget_object(d, object);
    s_retired r = { kind, object };
    s_retired *slot = d->frames[d->frame_index].retired.push();
    if (slot == 0) {
        destroy_one(d, r);
        return;
    }
    *slot = r;
}

// ---- buffers ----

void staging_put(s_d3d11 *d, ID3D11Resource *resource, uint32_t width, uint32_t height, DXGI_FORMAT format);

void pending_clear(s_d3d11 *d, s_buffer *buffer)
{
    for (uint32_t i = 0; i < buffer->pending.count; i++) {
        s_pending_rows &p = buffer->pending.items[i];
        staging_put(d, p.staging, p.staging_width, p.staging_height, p.staging_format);
        p.staging = 0;
    }
    buffer->pending.count = 0;
}

void buffer_release(s_d3d11 *d, s_buffer *buffer)
{
    if (buffer == 0)
        return;
    forget_object(d, buffer);
    pending_clear(d, buffer);
    buffer->pending.release();
    if (buffer->alias != 0)
        buffer_release(d, buffer->alias);
    release(buffer->srv);
    release(buffer->uav);
    release(buffer->buffer);
    free(buffer->mapped);
    free(buffer);
}

// usage: e_gpu_buffer_usage; memory: e_gpu_memory_usage. Device and upload buffers are default-usage buffers (an upload
// buffer's bytes live in its CPU copy until a command reads them: sync_range); storage use adds raw views. Readback
// buffers are staging buffers behind their CPU copy.
s_buffer *buffer_make(s_d3d11 *d, uint32_t size, uint32_t usage, uint32_t memory)
{
    const uint32_t allocated = align_up(size != 0 ? size : 4u, 16u);
    s_buffer *buffer = (s_buffer *)calloc(1, sizeof(s_buffer));
    if (buffer == 0)
        return 0;
    buffer->size = size;
    buffer->allocated = allocated;
    buffer->usage = usage;
    buffer->memory = memory;
    const bool storage = (usage & k_gpu_buffer_storage) != 0;
    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = allocated;
    if (memory == k_gpu_memory_readback) {
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    } else {
        desc.Usage = D3D11_USAGE_DEFAULT;
        if ((usage & k_gpu_buffer_vertex) != 0)
            desc.BindFlags |= D3D11_BIND_VERTEX_BUFFER;
        if ((usage & k_gpu_buffer_index) != 0)
            desc.BindFlags |= D3D11_BIND_INDEX_BUFFER;
        if (storage) {
            desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
            if (memory == k_gpu_memory_gpu)
                desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
            desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        }
    }
    if (memory != k_gpu_memory_gpu) {
        buffer->mapped = (uint8_t *)calloc(1, allocated);
        if (buffer->mapped == 0) {
            free(buffer);
            return 0;
        }
    }
    HRESULT result = d->device->lpVtbl->CreateBuffer(d->device, &desc, 0, &buffer->buffer);
    if (SUCCEEDED(result) && storage && memory != k_gpu_memory_readback) {
        D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
        view.Format = DXGI_FORMAT_R32_TYPELESS;
        view.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        view.BufferEx.NumElements = allocated / 4u;
        view.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        result = d->device->lpVtbl->CreateShaderResourceView(d->device, buffer->buffer, &view, &buffer->srv);
        if (SUCCEEDED(result) && memory == k_gpu_memory_gpu) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uav = {};
            uav.Format = DXGI_FORMAT_R32_TYPELESS;
            uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            uav.Buffer.NumElements = allocated / 4u;
            uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
            result = d->device->lpVtbl->CreateUnorderedAccessView(d->device, buffer->buffer, &uav, &buffer->uav);
        }
    }
    if (FAILED(result)) {
        note_memory_failure(d, result);
        log_text(d, "d3d11: a %u-byte buffer could not be made: %s %08x", size, hresult_text(result), (uint32_t)result);
        buffer_release(d, buffer);
        return 0;
    }
    d->stats.memory_allocations++;
    return buffer;
}

// The bytes [begin, end) of an upload buffer onto its GPU twin, unless this frame sent them already (the frontend's
// upload memory is written once a frame, before the commands that read it).
void sync_range(s_d3d11 *d, s_buffer *buffer, uint32_t begin, uint32_t end)
{
    if (buffer == 0 || buffer->memory != k_gpu_memory_upload)
        return;
    if (end > buffer->allocated)
        end = buffer->allocated;
    begin &= ~3u;
    end = align_up(end, 4u);
    if (begin >= end)
        return;
    if (buffer->sync_serial != d->frame_serial) {
        buffer->sync_serial = d->frame_serial;
        buffer->sync_count = 0;
    }
    // only the very range again is skipped: a stream's range starts at its vertex 0, before the bytes the draw reads,
    // and may cover ring space written after it was sent (a range inside an earlier one is not known to be current)
    for (uint32_t i = 0; i < buffer->sync_count; i++)
        if (buffer->sync_begin[i] == begin && end == buffer->sync_end[i])
            return;
    const D3D11_BOX box = { begin, 0, 0, end, 1, 1 };
    d->context->lpVtbl->UpdateSubresource(d->context, buffer->buffer, 0, &box, buffer->mapped + begin, 0, 0);
    const uint32_t slot = buffer->sync_count < 8u ? buffer->sync_count++ : (begin >> 4) & 7u;
    buffer->sync_begin[slot] = begin;
    buffer->sync_end[slot] = end;
    d->stats.deferred_uploads++;
}

// A readback buffer's CPU copy brought up to date with what the GPU wrote into it (its staging buffer, then the rows
// of the textures copied for it).
void readback_apply(s_d3d11 *d, s_buffer *buffer)
{
    if (buffer == 0 || buffer->memory != k_gpu_memory_readback)
        return;
    if (buffer->written) {
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        const HRESULT result = d->context->lpVtbl->Map(d->context, buffer->buffer, 0, D3D11_MAP_READ, 0, &mapped);
        if (SUCCEEDED(result)) {
            memcpy(buffer->mapped, mapped.pData, buffer->allocated);
            d->context->lpVtbl->Unmap(d->context, buffer->buffer, 0);
        } else {
            log_text(d, "d3d11: a readback buffer could not be mapped: %s %08x", hresult_text(result), (uint32_t)result);
        }
        buffer->written = 0;
    }
    for (uint32_t i = 0; i < buffer->pending.count; i++) {
        s_pending_rows &p = buffer->pending.items[i];
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (SUCCEEDED(d->context->lpVtbl->Map(d->context, p.staging, 0, D3D11_MAP_READ, 0, &mapped))) {
            for (uint32_t y = 0; y < p.rows; y++) {
                const uint64_t at = (uint64_t)p.offset + (uint64_t)p.pitch * y;
                if (at + p.row_bytes > buffer->allocated)
                    break;
                memcpy(buffer->mapped + at, (const uint8_t *)mapped.pData + (size_t)mapped.RowPitch * y, p.row_bytes);
            }
            d->context->lpVtbl->Unmap(d->context, p.staging, 0);
        }
    }
    pending_clear(d, buffer);
}

// ---- images ----

// Expands a 5:6:5 color.
void bc_color565(uint32_t value, uint8_t out[4])
{
    const uint32_t r = (value >> 11) & 31u, g = (value >> 5) & 63u, b = value & 31u;
    out[0] = (uint8_t)(r << 3 | r >> 2);
    out[1] = (uint8_t)(g << 2 | g >> 4);
    out[2] = (uint8_t)(b << 3 | b >> 2);
    out[3] = 255;
}

// The 16 texels of a BC1 color block (8 bytes) as RGBA; `four` forces the four-color mode (BC2, BC3).
void bc_decode_color(const uint8_t *block, bool four, uint8_t texels[16][4])
{
    const uint32_t c0 = (uint32_t)block[0] | (uint32_t)block[1] << 8, c1 = (uint32_t)block[2] | (uint32_t)block[3] << 8;
    uint8_t palette[4][4];
    bc_color565(c0, palette[0]);
    bc_color565(c1, palette[1]);
    for (uint32_t c = 0; c < 3; c++) {
        if (four || c0 > c1) {
            palette[2][c] = (uint8_t)((2u * palette[0][c] + palette[1][c] + 1u) / 3u);
            palette[3][c] = (uint8_t)((palette[0][c] + 2u * palette[1][c] + 1u) / 3u);
        } else {
            palette[2][c] = (uint8_t)((palette[0][c] + palette[1][c] + 1u) / 2u);
            palette[3][c] = 0;
        }
    }
    palette[2][3] = 255;
    palette[3][3] = four || c0 > c1 ? 255 : 0; // BC1's three-color mode: index 3 is transparent black
    const uint32_t indices = (uint32_t)block[4] | (uint32_t)block[5] << 8 | (uint32_t)block[6] << 16 |
                             (uint32_t)block[7] << 24;
    for (uint32_t i = 0; i < 16; i++)
        memcpy(texels[i], palette[(indices >> (2u * i)) & 3u], 4);
}

// The 16 values of a BC4 block (8 bytes: two endpoints, 3-bit indices); signed: SNORM endpoints, values -127..127.
void bc_decode_channel(const uint8_t *block, bool is_signed, int32_t values[16])
{
    int32_t a0 = block[0], a1 = block[1];
    if (is_signed) {
        a0 = (int8_t)block[0] < -127 ? -127 : (int8_t)block[0];
        a1 = (int8_t)block[1] < -127 ? -127 : (int8_t)block[1];
    }
    int32_t palette[8];
    palette[0] = a0;
    palette[1] = a1;
    if (a0 > a1) {
        for (int32_t i = 1; i < 7; i++)
            palette[i + 1] = (a0 * (7 - i) + a1 * i + (a0 * (7 - i) + a1 * i >= 0 ? 3 : -3)) / 7;
    } else {
        for (int32_t i = 1; i < 5; i++)
            palette[i + 1] = (a0 * (5 - i) + a1 * i + (a0 * (5 - i) + a1 * i >= 0 ? 2 : -2)) / 5;
        palette[6] = is_signed ? -127 : 0;
        palette[7] = is_signed ? 127 : 255;
    }
    uint64_t indices = 0;
    for (uint32_t i = 0; i < 6; i++)
        indices |= (uint64_t)block[2 + i] << (8u * i);
    for (uint32_t i = 0; i < 16; i++)
        values[i] = palette[(indices >> (3u * i)) & 7u];
}

// Decodes a level's blocks (`rows` rows of blocks, `row_pitch` apart) into texels of bc_decoded_format's size per texel,
// `out_pitch` bytes a row, width x height texels.
void decode_bc_blocks(uint32_t format, const uint8_t *data, uint32_t row_pitch, uint32_t width, uint32_t height,
                      uint8_t *out, uint32_t out_pitch)
{
    const uint32_t texel_bytes = format == k_gpu_format_bc4_unorm ? 1u
                                 : format == k_gpu_format_bc5_unorm || format == k_gpu_format_bc5_snorm ? 2u
                                                                                                         : 4u;
    const uint32_t block_bytes = format <= k_gpu_format_bc1_rgba_srgb || format == k_gpu_format_bc4_unorm ? 8u : 16u;
    for (uint32_t by = 0; by * 4u < height; by++) {
        for (uint32_t bx = 0; bx * 4u < width; bx++) {
            const uint8_t *block = data + (size_t)by * row_pitch + (size_t)bx * block_bytes;
            uint8_t texels[16][4];
            int32_t channel[2][16];
            switch (format) {
            case k_gpu_format_bc1_rgba_unorm:
            case k_gpu_format_bc1_rgba_srgb: bc_decode_color(block, false, texels); break;
            case k_gpu_format_bc2_unorm:
            case k_gpu_format_bc2_srgb:
                bc_decode_color(block + 8, true, texels);
                for (uint32_t i = 0; i < 16; i++) {
                    const uint32_t alpha = (block[i / 2u] >> (4u * (i & 1u))) & 15u;
                    texels[i][3] = (uint8_t)(alpha * 17u);
                }
                break;
            case k_gpu_format_bc3_unorm:
            case k_gpu_format_bc3_srgb:
                bc_decode_color(block + 8, true, texels);
                bc_decode_channel(block, false, channel[0]);
                for (uint32_t i = 0; i < 16; i++)
                    texels[i][3] = (uint8_t)channel[0][i];
                break;
            case k_gpu_format_bc4_unorm:
                bc_decode_channel(block, false, channel[0]);
                for (uint32_t i = 0; i < 16; i++)
                    texels[i][0] = (uint8_t)channel[0][i];
                break;
            default: // BC5
                bc_decode_channel(block, format == k_gpu_format_bc5_snorm, channel[0]);
                bc_decode_channel(block + 8, format == k_gpu_format_bc5_snorm, channel[1]);
                for (uint32_t i = 0; i < 16; i++) {
                    texels[i][0] = (uint8_t)channel[0][i];
                    texels[i][1] = (uint8_t)channel[1][i];
                }
                break;
            }
            for (uint32_t y = 0; y < 4u && by * 4u + y < height; y++)
                for (uint32_t x = 0; x < 4u && bx * 4u + x < width; x++)
                    memcpy(out + (size_t)(by * 4u + y) * out_pitch + (size_t)(bx * 4u + x) * texel_bytes,
                           texels[y * 4u + x], texel_bytes);
        }
    }
}

// One row of a packed 16-bit format widened into R8G8B8A8 (the format's components in order).
void widen_row(uint32_t format, const uint8_t *in, uint32_t width, uint8_t *out)
{
    for (uint32_t x = 0; x < width; x++) {
        const uint32_t v = (uint32_t)in[2 * x] | (uint32_t)in[2 * x + 1] << 8;
        uint8_t *o = out + 4 * x;
        if (format == k_gpu_format_b4g4r4a4_unorm_pack16) {
            o[0] = (uint8_t)(((v >> 4) & 15u) * 17u);
            o[1] = (uint8_t)(((v >> 8) & 15u) * 17u);
            o[2] = (uint8_t)(((v >> 12) & 15u) * 17u);
            o[3] = (uint8_t)((v & 15u) * 17u);
        } else if (format == k_gpu_format_b5g6r5_unorm_pack16) {
            const uint32_t r = v & 31u, g = (v >> 5) & 63u, b = (v >> 11) & 31u;
            o[0] = (uint8_t)(r << 3 | r >> 2);
            o[1] = (uint8_t)(g << 2 | g >> 4);
            o[2] = (uint8_t)(b << 3 | b >> 2);
            o[3] = 255;
        } else { // a1r5g5b5
            const uint32_t b = v & 31u, g = (v >> 5) & 31u, r = (v >> 10) & 31u;
            o[0] = (uint8_t)(r << 3 | r >> 2);
            o[1] = (uint8_t)(g << 3 | g >> 2);
            o[2] = (uint8_t)(b << 3 | b >> 2);
            o[3] = (v & 0x8000u) != 0 ? 255 : 0;
        }
    }
}

void view_release(s_view *view)
{
    release(view->srv);
    view->image = 0;
}

void image_release(s_d3d11 *d, s_image *image)
{
    if (image == 0)
        return;
    for (uint32_t i = 0; i < GPU_MAX_COLOR_ATTACHMENTS; i++)
        if (d->colors[i] == image)
            d->colors[i] = 0;
    if (d->depth == image)
        d->depth = 0;
    view_release(&image->view);
    view_release(&image->sampled_view);
    view_release(&image->stencil_view);
    view_release(&image->raw_view);
    view_release(&image->array_view);
    for (uint32_t i = 0; i < image->swizzled_count; i++)
        view_release(&image->swizzled[i]);
    release(image->rtv);
    release(image->dsv);
    release(image->uav);
    release(image->resource);
    free(image);
}

bool format_has_support(const s_d3d11 *d, uint32_t format, uint32_t support)
{
    return format < k_gpu_format_count && format_of(format).format != DXGI_FORMAT_UNKNOWN &&
           (d->format_support[format] & support) == support;
}

// Whether a draw can write a format by value (a converting copy's target).
bool format_renderable(const s_d3d11 *d, uint32_t format)
{
    const s_format &f = format_of(format);
    return f.aspect == k_aspect_color && !format_is_bc(format) && f.mapping[0] == 0 && f.mapping[1] == 1 &&
           f.mapping[2] == 2 && f.mapping[3] == 3 && format_has_support(d, format, D3D11_FORMAT_SUPPORT_RENDER_TARGET);
}

// An SRV of an image: view_type (e_gpu_view_type), its format, the swizzle code its texels get.
bool make_view(s_d3d11 *d, s_image *image, s_view *out, uint32_t view_type, DXGI_FORMAT format, uint32_t code)
{
    out->image = image;
    out->swizzle = code;
    D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
    view.Format = format;
    const uint32_t levels = image->desc.mip_levels;
    switch (view_type) {
    case k_gpu_view_3d:
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
        view.Texture3D.MipLevels = levels;
        break;
    case k_gpu_view_cube:
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
        view.TextureCube.MipLevels = levels;
        break;
    case k_gpu_view_2d_array:
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray.MipLevels = levels;
        view.Texture2DArray.ArraySize = image->desc.array_layers;
        break;
    default:
        // a 2D view (of a layered image: its first layer, as a Vulkan 2D view's single layer). The shaders declare
        // Texture2D, and an array view in a Texture2D slot is undefined (a driver may crash on it): an array view only
        // when the runtime refuses the 2D one
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = levels;
        break;
    }
    HRESULT result = d->device->lpVtbl->CreateShaderResourceView(d->device, image->resource, &view, &out->srv);
    if (FAILED(result) && view.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && image->desc.array_layers > 1) {
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray.MipLevels = levels;
        view.Texture2DArray.FirstArraySlice = 0;
        view.Texture2DArray.ArraySize = 1;
        result = d->device->lpVtbl->CreateShaderResourceView(d->device, image->resource, &view, &out->srv);
    }
    if (FAILED(result)) {
        note_memory_failure(d, result);
        log_text(d, "d3d11: a view of a %s image could not be made: %s %08x", gpu_format_name(image->desc.format),
                 hresult_text(result), (uint32_t)result);
        out->srv = 0;
        return false;
    }
    return true;
}

// The level 0 / layer 0 targets of an image: render target, depth / stencil, storage.
bool make_target_views(s_d3d11 *d, s_image *image)
{
    const s_format &format = format_of(image->internal_format);
    HRESULT result = S_OK;
    if ((image->bind & D3D11_BIND_RENDER_TARGET) != 0) {
        D3D11_RENDER_TARGET_VIEW_DESC view = {};
        view.Format = format.format;
        if (image->desc.view_type == k_gpu_view_3d) {
            view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
            view.Texture3D.WSize = 1;
        } else if (image->desc.array_layers > 1) {
            view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            view.Texture2DArray.ArraySize = 1;
        } else {
            view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        }
        result = d->device->lpVtbl->CreateRenderTargetView(d->device, image->resource, &view, &image->rtv);
    }
    if (SUCCEEDED(result) && (image->bind & D3D11_BIND_DEPTH_STENCIL) != 0) {
        D3D11_DEPTH_STENCIL_VIEW_DESC view = {};
        view.Format = format.format;
        if (image->desc.array_layers > 1) {
            view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            view.Texture2DArray.ArraySize = 1;
        } else {
            view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        }
        result = d->device->lpVtbl->CreateDepthStencilView(d->device, image->resource, &view, &image->dsv);
    }
    if (SUCCEEDED(result) && (image->bind & D3D11_BIND_UNORDERED_ACCESS) != 0) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC view = {};
        view.Format = format.format;
        if (image->desc.view_type == k_gpu_view_3d) {
            view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
            view.Texture3D.WSize = image->desc.depth;
        } else if (image->desc.array_layers > 1) {
            view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
            view.Texture2DArray.ArraySize = 1;
        } else {
            view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        }
        result = d->device->lpVtbl->CreateUnorderedAccessView(d->device, image->resource, &view, &image->uav);
    }
    if (FAILED(result)) {
        note_memory_failure(d, result);
        log_text(d, "d3d11: the target views of a %s image could not be made: %s %08x",
                 gpu_format_name(image->desc.format), hresult_text(result), (uint32_t)result);
        return false;
    }
    return true;
}

s_image *image_make(s_d3d11 *d, const s_gpu_image_desc *in)
{
    const s_format &format = format_of(in->format);
    if (format.format == DXGI_FORMAT_UNKNOWN || in->width == 0 || in->height == 0) {
        log_text(d, "d3d11: an image of format %s (%ux%u) cannot be made here", gpu_format_name(in->format), in->width,
                 in->height);
        return 0;
    }
    s_image *image = (s_image *)calloc(1, sizeof(s_image));
    if (image == 0)
        return 0;
    image->desc = *in;
    s_gpu_image_desc &desc = image->desc;
    if (desc.usage == 0)
        desc.usage = k_gpu_image_sampled | k_gpu_image_transfer_dst;
    if (desc.view_type == k_gpu_view_none)
        desc.view_type = k_gpu_view_2d;
    if (desc.depth == 0 || desc.view_type != k_gpu_view_3d)
        desc.depth = 1;
    if (desc.mip_levels == 0)
        desc.mip_levels = 1;
    if (desc.array_layers == 0 || desc.view_type == k_gpu_view_3d)
        desc.array_layers = desc.view_type == k_gpu_view_cube ? 6u : 1u;
    image->internal_format = desc.format;
    image->aspect = format.aspect;
    // Direct3D 11 makes block-compressed images of whole blocks only: other sizes are decoded on upload
    if (format_is_bc(desc.format) && ((desc.width & 3u) != 0 || (desc.height & 3u) != 0)) {
        image->internal_format = bc_decoded_format(desc.format);
        image->decode_bc = 1;
    }
    if (format_is_packed16(desc.format) &&
        !d->packed16_native[desc.format - k_gpu_format_b4g4r4a4_unorm_pack16]) {
        image->internal_format = k_gpu_format_r8g8b8a8_unorm;
        image->widen = 1;
    }
    const s_format &internal = format_of(image->internal_format);
    uint32_t bind = D3D11_BIND_SHADER_RESOURCE;
    if ((format.aspect & k_aspect_depth) != 0) {
        bind |= D3D11_BIND_DEPTH_STENCIL; // every depth image: copies into it draw (SV_Depth)
    } else {
        if ((desc.usage & k_gpu_image_color_attachment) != 0) {
            if (!format_has_support(d, image->internal_format, D3D11_FORMAT_SUPPORT_RENDER_TARGET)) {
                log_text(d, "d3d11: format %s cannot be a render target here", gpu_format_name(desc.format));
                free(image);
                return 0;
            }
            bind |= D3D11_BIND_RENDER_TARGET;
        } else if ((desc.usage & k_gpu_image_transfer_dst) != 0 && format_renderable(d, image->internal_format)) {
            bind |= D3D11_BIND_RENDER_TARGET; // a scaling or converting copy into it draws
        }
        if ((desc.usage & k_gpu_image_storage) != 0) {
            if (!format_has_support(d, image->internal_format, D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW)) {
                log_text(d, "d3d11: format %s cannot be a storage image here", gpu_format_name(desc.format));
                free(image);
                return 0;
            }
            bind |= D3D11_BIND_UNORDERED_ACCESS;
        }
    }
    image->bind = bind;
    HRESULT result;
    if (desc.view_type == k_gpu_view_3d) {
        D3D11_TEXTURE3D_DESC t = {};
        t.Width = desc.width;
        t.Height = desc.height;
        t.Depth = desc.depth;
        t.MipLevels = desc.mip_levels;
        t.Format = internal.resource;
        t.Usage = D3D11_USAGE_DEFAULT;
        t.BindFlags = bind;
        result = d->device->lpVtbl->CreateTexture3D(d->device, &t, 0, (ID3D11Texture3D **)&image->resource);
    } else {
        D3D11_TEXTURE2D_DESC t = {};
        t.Width = desc.width;
        t.Height = desc.height;
        t.MipLevels = desc.mip_levels;
        t.ArraySize = desc.array_layers;
        t.Format = internal.resource;
        t.SampleDesc.Count = 1;
        t.Usage = D3D11_USAGE_DEFAULT;
        t.BindFlags = bind;
        t.MiscFlags = desc.view_type == k_gpu_view_cube && desc.array_layers == 6u ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0u;
        result = d->device->lpVtbl->CreateTexture2D(d->device, &t, 0, (ID3D11Texture2D **)&image->resource);
    }
    if (FAILED(result)) {
        note_memory_failure(d, result);
        log_text(d, "d3d11: a %ux%ux%u %s image (%u levels, %u layers) could not be made: %s %08x", desc.width,
                 desc.height, desc.depth, gpu_format_name(desc.format), desc.mip_levels, desc.array_layers,
                 hresult_text(result), (uint32_t)result);
        if (result == DXGI_ERROR_DEVICE_REMOVED)
            report_device_removed(d, "making an image");
        free(image);
        return 0;
    }
    d->stats.memory_allocations++;
    bool ok;
    if ((format.aspect & k_aspect_depth) != 0) {
        const uint32_t depth = 0x03030303u; // depth in every component (Vulkan's RRRR)
        ok = make_view(d, image, &image->view, desc.view_type, format.depth, depth) &&
             make_view(d, image, &image->sampled_view, desc.view_type, format.depth, depth) &&
             make_view(d, image, &image->stencil_view, k_gpu_view_2d, format.stencil, 0x04040404u) &&
             make_view(d, image, &image->raw_view, k_gpu_view_2d, format.depth, depth);
    } else {
        ok = make_view(d, image, &image->view, desc.view_type, internal.format, swizzle_code(internal, desc.swizzle)) &&
             make_view(d, image, &image->raw_view, desc.view_type == k_gpu_view_3d ? k_gpu_view_3d : k_gpu_view_2d,
                       internal.format, swizzle_code(internal, 0));
    }
    if (!ok || !make_target_views(d, image)) {
        image_release(d, image);
        return 0;
    }
    return image;
}

// Rows of texels for an image's internal format from rows of the format given (decoded or widened when they differ):
// `out_pitch` bytes a row. False when the image takes the data as is.
bool convert_rows(const s_image *image, const uint8_t *in, uint32_t in_pitch, uint32_t width, uint32_t height,
                  uint8_t *out, uint32_t out_pitch)
{
    if (image->decode_bc) {
        decode_bc_blocks(image->desc.format, in, in_pitch, width, height, out, out_pitch);
        return true;
    }
    if (image->widen) {
        for (uint32_t y = 0; y < height; y++)
            widen_row(image->desc.format, in + (size_t)in_pitch * y, width, out + (size_t)out_pitch * y);
        return true;
    }
    return false;
}

uint32_t converted_texel_bytes(const s_image *image)
{
    uint32_t bw, bh, bytes;
    gpu_format_block_info(image->internal_format, &bw, &bh, &bytes);
    return bytes;
}

// Data of `width` x `height` x `depth` texels at `data` (rows `row_pitch`, slices `slice_pitch` apart, in the image's
// own format) into a box of one subresource.
void write_texels(s_d3d11 *d, s_image *image, uint32_t subresource, uint32_t x, uint32_t y, uint32_t width,
                  uint32_t height, uint32_t depth, const uint8_t *data, uint32_t row_pitch, uint32_t slice_pitch,
                  uint32_t level_width, uint32_t level_height)
{
    uint32_t block_width = 1, block_height = 1, block_bytes = 4;
    gpu_format_block_info(image->desc.format, &block_width, &block_height, &block_bytes);
    if (image->decode_bc || image->widen) {
        const uint32_t texel = converted_texel_bytes(image);
        const uint32_t pitch = width * texel;
        uint8_t *converted = (uint8_t *)malloc((size_t)pitch * height * depth);
        if (converted == 0)
            return;
        for (uint32_t z = 0; z < depth; z++)
            convert_rows(image, data + (size_t)slice_pitch * z, row_pitch, width, height,
                         converted + (size_t)pitch * height * z, pitch);
        // the box inside the level (the release runtime does not check it: past the edge is a driver crash)
        const uint32_t right = x + width < level_width ? x + width : level_width;
        const uint32_t bottom = y + height < level_height ? y + height : level_height;
        if (x < right && y < bottom) {
            const D3D11_BOX box = { x, y, 0, right, bottom, depth };
            d->context->lpVtbl->UpdateSubresource(d->context, image->resource, subresource, &box, converted, pitch,
                                                  pitch * height);
        }
        free(converted);
        return;
    }
    // block-compressed: the box in whole blocks (a level smaller than a block is one block)
    uint32_t right = x + width, bottom = y + height;
    if (block_width > 1u) {
        right = x + align_up(width, block_width);
        bottom = y + align_up(height, block_height);
        if (right > align_up(level_width, block_width))
            right = align_up(level_width, block_width);
        if (bottom > align_up(level_height, block_height))
            bottom = align_up(level_height, block_height);
    } else {
        if (right > level_width)
            right = level_width;
        if (bottom > level_height)
            bottom = level_height;
    }
    if (x >= right || y >= bottom)
        return;
    const D3D11_BOX box = { x, y, 0, right, bottom, depth };
    d->context->lpVtbl->UpdateSubresource(d->context, image->resource, subresource, &box, data, row_pitch, slice_pitch);
}

gpu_result image_upload(s_d3d11 *d, s_image *image, const s_gpu_image_region *regions, uint32_t region_count,
                        const void *data, uint32_t size)
{
    uint32_t block_width, block_height, block_bytes;
    if (!gpu_format_block_info(image->desc.format, &block_width, &block_height, &block_bytes)) {
        log_text(d, "d3d11: image upload: format %s has no block size", gpu_format_name(image->desc.format));
        return k_gpu_unsupported;
    }
    if (image->aspect != k_aspect_color) {
        log_text(d, "d3d11: image upload into a depth / stencil image (%s)", gpu_format_name(image->desc.format));
        return k_gpu_unsupported;
    }
    for (uint32_t i = 0; i < region_count; i++) {
        const s_gpu_image_region &region = regions[i];
        const uint32_t row_bytes = (region.width + block_width - 1u) / block_width * block_bytes;
        const uint32_t row_pitch = region.row_pitch != 0 ? region.row_pitch : row_bytes;
        const uint32_t rows = (region.height + block_height - 1u) / block_height;
        const uint32_t slice_pitch = region.slice_pitch != 0 ? region.slice_pitch : row_pitch * rows;
        const uint32_t layers = region.layer_count != 0 ? region.layer_count : 1u;
        const uint32_t depth = region.depth != 0 ? region.depth : 1u;
        const uint64_t end = (uint64_t)region.offset + (uint64_t)slice_pitch * (depth * layers - 1u) +
                             (uint64_t)row_pitch * (rows - 1u) + row_bytes;
        const uint32_t level_width = image->desc.width >> region.mip_level != 0 ? image->desc.width >> region.mip_level : 1u;
        const uint32_t level_height =
            image->desc.height >> region.mip_level != 0 ? image->desc.height >> region.mip_level : 1u;
        const uint32_t level_depth = image->desc.depth >> region.mip_level != 0 ? image->desc.depth >> region.mip_level : 1u;
        if (region.width == 0 || region.height == 0 || end > size || row_pitch < row_bytes ||
            region.mip_level >= image->desc.mip_levels || region.width > level_width || region.height > level_height ||
            depth > level_depth || region.base_layer + layers > image->desc.array_layers) {
            log_text(d, "d3d11: image upload region %u (level %u, %ux%ux%u, layers %u+%u at offset %u) is outside the "
                        "%ux%ux%u image of %u levels and %u layers or the %u bytes of data", i, region.mip_level,
                     region.width, region.height, depth, region.base_layer, layers, region.offset, image->desc.width,
                     image->desc.height, image->desc.depth, image->desc.mip_levels, image->desc.array_layers, size);
            return k_gpu_error;
        }
        for (uint32_t layer = 0; layer < layers; layer++) {
            const uint32_t subresource = region.mip_level + (region.base_layer + layer) * image->desc.mip_levels;
            const uint8_t *source = (const uint8_t *)data + region.offset + (size_t)slice_pitch * depth * layer;
            write_texels(d, image, subresource, 0, 0, region.width, region.height, depth, source, row_pitch,
                         slice_pitch, level_width, level_height);
        }
    }
    return k_gpu_ok;
}

// ---- samplers ----

uint32_t basic_filter(uint32_t min, uint32_t mag, uint32_t mip, uint32_t comparison)
{
    return (comparison << 7) | (min << 4) | (mag << 2) | mip;
}

ID3D11SamplerState *sampler_make(s_d3d11 *d, const s_gpu_sampler_desc *in)
{
    D3D11_SAMPLER_DESC desc = {};
    const uint32_t comparison = in->compare_enable ? 1u : 0u;
    if (in->max_anisotropy > 1.0f) {
        desc.Filter = comparison != 0 ? D3D11_FILTER_COMPARISON_ANISOTROPIC : D3D11_FILTER_ANISOTROPIC;
        desc.MaxAnisotropy = in->max_anisotropy >= 16.0f ? 16u : (UINT)(in->max_anisotropy + 0.5f);
    } else {
        desc.Filter = basic_filter(in->min_filter == k_gpu_filter_linear ? 1u : 0u,
                                   in->mag_filter == k_gpu_filter_linear ? 1u : 0u,
                                   in->mipmap_mode == k_gpu_filter_linear ? 1u : 0u, comparison);
        desc.MaxAnisotropy = 1;
    }
    const uint32_t modes[3] = { in->address_u, in->address_v, in->address_w };
    UINT address[3];
    for (uint32_t i = 0; i < 3; i++)
        address[i] = modes[i] <= k_gpu_address_mirror_clamp_to_edge ? modes[i] + 1u : (UINT)D3D11_TEXTURE_ADDRESS_WRAP;
    desc.AddressU = address[0];
    desc.AddressV = address[1];
    desc.AddressW = address[2];
    desc.MipLODBias = in->mip_lod_bias < -16.0f ? -16.0f : in->mip_lod_bias > 15.99f ? 15.99f : in->mip_lod_bias;
    desc.ComparisonFunc = in->compare_enable && in->compare_op <= k_gpu_compare_always ? in->compare_op + 1u
                                                                                       : (UINT)D3D11_COMPARISON_NEVER;
    const float alpha = in->border_color == k_gpu_border_transparent_black ? 0.0f : 1.0f;
    const float color = in->border_color == k_gpu_border_opaque_white ? 1.0f : 0.0f;
    desc.BorderColor[0] = desc.BorderColor[1] = desc.BorderColor[2] = color;
    desc.BorderColor[3] = alpha;
    desc.MinLOD = in->min_lod;
    desc.MaxLOD = in->max_lod;
    ID3D11SamplerState *state = 0;
    const HRESULT result = d->device->lpVtbl->CreateSamplerState(d->device, &desc, &state);
    if (FAILED(result)) {
        note_memory_failure(d, result);
        log_text(d, "d3d11: a sampler could not be made: %s %08x", hresult_text(result), (uint32_t)result);
        return 0;
    }
    return state;
}

// ---- shaders ----

uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

// A part of a DXBC container: its data and size, or NULL.
const uint8_t *dxbc_part(const void *code, size_t size, const char fourcc[4], uint32_t *out_size)
{
    const uint8_t *c = (const uint8_t *)code;
    if (size < 32 || memcmp(c, "DXBC", 4) != 0)
        return 0;
    const uint32_t count = le32(c + 28);
    if (32u + 4u * (size_t)count > size)
        return 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t offset = le32(c + 32 + 4 * i);
        if ((size_t)offset + 8u > size || memcmp(c + offset, fourcc, 4) != 0)
            continue;
        const uint32_t part = le32(c + offset + 4);
        if ((size_t)offset + 8u + part > size)
            return 0;
        *out_size = part;
        return c + offset + 8;
    }
    return 0;
}

// Parses a decimal number at `text`; the characters after it in *out_end.
uint32_t parse_number(const char *text, const char **out_end)
{
    uint32_t value = 0;
    while (*text >= '0' && *text <= '9')
        value = value * 10u + (uint32_t)(*text++ - '0');
    *out_end = text;
    return value;
}

// Whether `text` begins with `prefix` (the host CRT here has no strncmp).
bool starts_with(const char *text, const char *prefix)
{
    for (; *prefix != 0; text++, prefix++)
        if (*text != *prefix)
            return false;
    return true;
}

// What a module binds, from its reflection (dxbc.odin: the names say the universal slots).
bool shader_reflect(s_d3d11 *d, s_shader *shader)
{
    uint32_t size = 0;
    const uint8_t *code = dxbc_part(shader->code, shader->size, "SHEX", &size);
    if (code == 0)
        code = dxbc_part(shader->code, shader->size, "SHDR", &size);
    if (code == 0 || size < 4) {
        log_text(d, "d3d11: a shader module without shader model 4 / 5 code");
        return false;
    }
    shader->kind = (le32(code) >> 16) & 0xffffu;
    if (shader->kind >= k_kind_count) {
        log_text(d, "d3d11: a shader module of program type %u", shader->kind);
        return false;
    }
    const uint8_t *rdef = dxbc_part(shader->code, shader->size, "RDEF", &size);
    if (rdef == 0 || size < 28)
        return true; // binds nothing it names
    const uint32_t bind_count = le32(rdef + 8), bind_offset = le32(rdef + 12);
    if ((uint64_t)bind_offset + 32ull * bind_count > size)
        return false;
    uint16_t textures[k_max_textures], samplers[k_max_samplers];
    memset(textures, 0xff, sizeof(textures));
    memset(samplers, 0xff, sizeof(samplers));
    for (uint32_t i = 0; i < bind_count; i++) {
        const uint8_t *b = rdef + bind_offset + 32u * i;
        const uint32_t name_offset = le32(b), type = le32(b + 4), point = le32(b + 20);
        if (name_offset >= size)
            continue;
        const char *name = (const char *)rdef + name_offset;
        bool terminated = false;
        for (uint32_t c = name_offset; c < size && !terminated; c++)
            terminated = rdef[c] == 0;
        if (!terminated)
            continue;
        if (type == 7 /* D3D_SIT_BYTEADDRESS */ && starts_with(name, "xe_vertex_stream")) {
            shader->streams = 1;
            continue;
        }
        if (type == 8 /* D3D_SIT_UAV_RWBYTEADDRESS */) {
            shader->exports = 1;
            continue;
        }
        if (!starts_with(name, "xe_tf"))
            continue;
        const char *rest;
        const uint32_t fetch = parse_number(name + 5, &rest);
        if (*rest != '_' || fetch >= 32u)
            continue;
        rest++;
        if (type == 3 /* D3D_SIT_SAMPLER */ && starts_with(rest, "sampler")) {
            const char *end;
            const uint32_t variant = parse_number(rest + 7, &end);
            if (point < k_max_samplers && variant < 6u)
                samplers[point] = (uint16_t)(XE_SAMPLER_VARIANT_STRIDE * variant + fetch);
        } else if (type == 2 /* D3D_SIT_TEXTURE */ && point < k_max_textures) {
            const uint32_t base = strcmp(rest, "3d") == 0        ? XE_BINDING_TEX_3D
                                  : strcmp(rest, "cube") == 0    ? XE_BINDING_TEX_CUBE
                                  : strcmp(rest, "stacked") == 0 ? XE_BINDING_TEX_STACKED
                                                                 : XE_BINDING_TEX_2D;
            textures[point] = (uint16_t)(base + fetch);
        }
    }
    for (uint32_t i = 0; i < k_max_textures; i++)
        if (textures[i] != 0xffffu)
            shader->texture_count = (uint8_t)(i + 1u);
    for (uint32_t i = 0; i < k_max_samplers; i++)
        if (samplers[i] != 0xffffu)
            shader->sampler_count = (uint8_t)(i + 1u);
    memcpy(shader->textures, textures, sizeof(textures));
    memcpy(shader->samplers, samplers, sizeof(samplers));
    return true;
}

s_shader *shader_wrap(s_d3d11 *d, const void *code, size_t size)
{
    s_shader *shader = (s_shader *)calloc(1, sizeof(s_shader));
    if (shader == 0)
        return 0;
    shader->code = code;
    shader->size = size;
    if (!shader_reflect(d, shader)) {
        free(shader);
        return 0;
    }
    return shader;
}

// The module's shader object, made on first use (any thread: the device is free-threaded); NULL when it cannot be.
IUnknown *shader_object(s_d3d11 *d, s_shader *shader)
{
    IUnknown *object = __atomic_load_n(&shader->object, __ATOMIC_ACQUIRE);
    if (object != 0 || shader == 0)
        return object;
    if (__atomic_load_n(&shader->failed, __ATOMIC_RELAXED))
        return 0;
    IUnknown *made = 0;
    HRESULT result;
    ID3D11Device *device = d->device;
    switch (shader->kind) {
    case k_kind_vertex:
        result = device->lpVtbl->CreateVertexShader(device, shader->code, shader->size, 0, (ID3D11VertexShader **)&made);
        break;
    case k_kind_pixel:
        result = device->lpVtbl->CreatePixelShader(device, shader->code, shader->size, 0, (ID3D11PixelShader **)&made);
        break;
    case k_kind_geometry:
        result = device->lpVtbl->CreateGeometryShader(device, shader->code, shader->size, 0,
                                                       (ID3D11GeometryShader **)&made);
        break;
    case k_kind_hull:
        result = device->lpVtbl->CreateHullShader(device, shader->code, shader->size, 0, (ID3D11HullShader **)&made);
        break;
    case k_kind_domain:
        result = device->lpVtbl->CreateDomainShader(device, shader->code, shader->size, 0, (ID3D11DomainShader **)&made);
        break;
    default:
        result = device->lpVtbl->CreateComputeShader(device, shader->code, shader->size, 0,
                                                      (ID3D11ComputeShader **)&made);
        break;
    }
    if (FAILED(result) || made == 0) {
        note_memory_failure(d, result);
        if (result != E_OUTOFMEMORY)
            __atomic_store_n(&shader->failed, 1u, __ATOMIC_RELAXED); // out of memory: tried again later
        log_text(d, "d3d11: a shader (program type %u, %u bytes) could not be made: %s %08x", shader->kind,
                 (uint32_t)shader->size, hresult_text(result), (uint32_t)result);
        return 0;
    }
    IUnknown *expected = 0;
    if (!__atomic_compare_exchange_n(&shader->object, &expected, made, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        made->lpVtbl->Release(made); // another thread made it first
        return expected;
    }
    return made;
}

// ---- pipelines ----

UINT blend_factor(uint32_t factor, bool alpha, bool *uses_constant, bool *uses_alpha_constant)
{
    switch (factor) {
    case k_gpu_blend_zero: return D3D11_BLEND_ZERO;
    case k_gpu_blend_one: return D3D11_BLEND_ONE;
    case k_gpu_blend_src_color: return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case k_gpu_blend_one_minus_src_color: return alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case k_gpu_blend_dst_color: return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
    case k_gpu_blend_one_minus_dst_color: return alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
    case k_gpu_blend_src_alpha: return D3D11_BLEND_SRC_ALPHA;
    case k_gpu_blend_one_minus_src_alpha: return D3D11_BLEND_INV_SRC_ALPHA;
    case k_gpu_blend_dst_alpha: return D3D11_BLEND_DEST_ALPHA;
    case k_gpu_blend_one_minus_dst_alpha: return D3D11_BLEND_INV_DEST_ALPHA;
    case k_gpu_blend_constant_color:
        *uses_constant = true;
        return D3D11_BLEND_BLEND_FACTOR;
    case k_gpu_blend_one_minus_constant_color:
        *uses_constant = true;
        return D3D11_BLEND_INV_BLEND_FACTOR;
    case k_gpu_blend_constant_alpha:
    case k_gpu_blend_one_minus_constant_alpha: {
        const bool inverse = factor == k_gpu_blend_one_minus_constant_alpha;
        // an alpha slot reads the blend factor's alpha already; a color slot gets the factor with its alpha in every
        // component (alpha_splat: Direct3D 11 has no alpha factor)
        if (alpha)
            *uses_constant = true;
        else
            *uses_alpha_constant = true;
        return inverse ? D3D11_BLEND_INV_BLEND_FACTOR : D3D11_BLEND_BLEND_FACTOR;
    }
    case k_gpu_blend_src_alpha_saturate: return D3D11_BLEND_SRC_ALPHA_SAT;
    default: return D3D11_BLEND_ONE;
    }
}

UINT stencil_op(uint32_t op) { return op <= k_gpu_stencil_decrement_wrap ? op + 1u : (UINT)D3D11_STENCIL_OP_KEEP; }
UINT compare_func(uint32_t op) { return op <= k_gpu_compare_always ? op + 1u : (UINT)D3D11_COMPARISON_ALWAYS; }

uint32_t topology_of(uint32_t topology, uint32_t patch_control_points)
{
    switch (topology) {
    case k_gpu_topology_point_list: return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
    case k_gpu_topology_line_list: return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
    case k_gpu_topology_line_strip: return D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case k_gpu_topology_triangle_strip: return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    case k_gpu_topology_patch_list:
        return D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST +
               (patch_control_points >= 1u && patch_control_points <= 32u ? patch_control_points - 1u : 0u);
    default: return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST; // lists (and fans: the frontend makes them lists)
    }
}

void pipeline_free(s_pipeline *pipeline)
{
    if (pipeline == 0)
        return;
    release(pipeline->blend);
    release(pipeline->depth);
    release(pipeline->raster);
    free(pipeline);
}

// The fixed-function state objects of a graphics pipeline, from the neutral state.
bool graphics_states(s_d3d11 *d, const s_gpu_graphics_state &state, s_pipeline *pipeline)
{
    bool uses_constant = false, uses_alpha_constant = false;
    D3D11_BLEND_DESC blend = {};
    blend.AlphaToCoverageEnable = state.alpha_to_coverage != 0;
    blend.IndependentBlendEnable = 1;
    const uint32_t colors = state.color_attachment_count <= GPU_MAX_COLOR_ATTACHMENTS ? state.color_attachment_count
                                                                                       : GPU_MAX_COLOR_ATTACHMENTS;
    for (uint32_t i = 0; i < 8; i++) {
        D3D11_RENDER_TARGET_BLEND_DESC &target = blend.RenderTarget[i];
        target.SrcBlend = target.SrcBlendAlpha = D3D11_BLEND_ONE;
        target.DestBlend = target.DestBlendAlpha = D3D11_BLEND_ZERO;
        target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (i >= colors)
            continue;
        const s_gpu_blend_attachment &b = state.blend[i];
        target.RenderTargetWriteMask = (UINT8)(b.write_mask & 15u);
        if (!b.enable)
            continue;
        target.BlendEnable = 1;
        target.SrcBlend = blend_factor(b.src_color, false, &uses_constant, &uses_alpha_constant);
        target.DestBlend = blend_factor(b.dst_color, false, &uses_constant, &uses_alpha_constant);
        target.BlendOp = b.color_op <= k_gpu_blend_op_max ? b.color_op + 1u : (UINT)D3D11_BLEND_OP_ADD;
        target.SrcBlendAlpha = blend_factor(b.src_alpha, true, &uses_constant, &uses_alpha_constant);
        target.DestBlendAlpha = blend_factor(b.dst_alpha, true, &uses_constant, &uses_alpha_constant);
        target.BlendOpAlpha = b.alpha_op <= k_gpu_blend_op_max ? b.alpha_op + 1u : (UINT)D3D11_BLEND_OP_ADD;
    }
    if (uses_constant && uses_alpha_constant && report_once(d, k_report_constant_alpha))
        log_text(d, "d3d11: a pipeline blends with the constant color and its alpha alone, which Direct3D 11 cannot "
                    "tell apart: the alpha is used for both");
    D3D11_RASTERIZER_DESC raster = {};
    raster.FillMode = state.polygon_mode == k_gpu_polygon_line ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
    if (state.polygon_mode == k_gpu_polygon_point && report_once(d, k_report_point_fill))
        log_text(d, "d3d11: point fill mode is drawn solid (Direct3D 11 has no point fill)");
    raster.CullMode = state.cull_mode == k_gpu_cull_front  ? D3D11_CULL_FRONT
                      : state.cull_mode == k_gpu_cull_back ? D3D11_CULL_BACK
                                                           : D3D11_CULL_NONE;
    raster.FrontCounterClockwise = state.front_face == k_gpu_front_face_counter_clockwise;
    if (state.depth_bias_enable) {
        const float bias = state.depth_bias_constant;
        raster.DepthBias = (INT)(bias >= 0.0f ? bias + 0.5f : bias - 0.5f);
        raster.SlopeScaledDepthBias = state.depth_bias_slope;
    }
    raster.DepthClipEnable = 1;
    raster.ScissorEnable = 1;
    raster.MultisampleEnable = state.sample_count > 1u;
    D3D11_DEPTH_STENCIL_DESC depth = {};
    const bool has_depth = state.depth_format != k_gpu_format_undefined || state.stencil_format != k_gpu_format_undefined;
    depth.DepthEnable = has_depth && state.depth_test != 0;
    depth.DepthWriteMask = state.depth_write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = compare_func(state.depth_compare);
    depth.StencilEnable = has_depth && state.stencil_test != 0;
    depth.StencilReadMask = (UINT8)state.stencil_front.compare_mask;
    depth.StencilWriteMask = (UINT8)state.stencil_front.write_mask;
    const s_gpu_stencil_face *faces[2] = { &state.stencil_front, &state.stencil_back };
    D3D11_DEPTH_STENCILOP_DESC *ops[2] = { &depth.FrontFace, &depth.BackFace };
    for (uint32_t f = 0; f < 2; f++) {
        ops[f]->StencilFailOp = stencil_op(faces[f]->fail_op);
        ops[f]->StencilDepthFailOp = stencil_op(faces[f]->depth_fail_op);
        ops[f]->StencilPassOp = stencil_op(faces[f]->pass_op);
        ops[f]->StencilFunc = compare_func(faces[f]->compare_op);
    }
    HRESULT result = d->device->lpVtbl->CreateBlendState(d->device, &blend, &pipeline->blend);
    if (SUCCEEDED(result))
        result = d->device->lpVtbl->CreateRasterizerState(d->device, &raster, &pipeline->raster);
    if (SUCCEEDED(result))
        result = d->device->lpVtbl->CreateDepthStencilState(d->device, &depth, &pipeline->depth);
    if (FAILED(result)) {
        note_memory_failure(d, result);
        log_text(d, "d3d11: a pipeline's state objects could not be made: %s %08x", hresult_text(result),
                 (uint32_t)result);
        return false;
    }
    pipeline->stencil_reference = state.stencil_front.reference & 0xffu;
    pipeline->uses_blend_factor = uses_constant || uses_alpha_constant;
    pipeline->alpha_splat = uses_alpha_constant;
    memcpy(pipeline->blend_factor, state.blend_constants, sizeof(pipeline->blend_factor));
    return true;
}

s_pipeline *graphics_pipeline(s_d3d11 *d, const s_gpu_shader_stage *stages, uint32_t stage_count,
                              const s_gpu_graphics_state &state, uint32_t patch_control_points)
{
    s_pipeline *pipeline = (s_pipeline *)calloc(1, sizeof(s_pipeline));
    if (pipeline == 0)
        return 0;
    pipeline->bind_point = k_gpu_bind_graphics;
    for (uint32_t i = 0; i < stage_count; i++) {
        s_shader *shader = pointer_of<s_shader>(stages[i].module);
        if (shader == 0)
            continue;
        const uint32_t kind = stages[i].stage == k_gpu_stage_vertex         ? (uint32_t)k_kind_vertex
                              : stages[i].stage == k_gpu_stage_fragment     ? (uint32_t)k_kind_pixel
                              : stages[i].stage == k_gpu_stage_tess_eval    ? (uint32_t)k_kind_domain
                              : stages[i].stage == k_gpu_stage_tess_control ? (uint32_t)k_kind_hull
                              : stages[i].stage == k_gpu_stage_geometry     ? (uint32_t)k_kind_geometry
                                                                            : (uint32_t)k_kind_count;
        if (kind == k_kind_count || shader->kind != kind) {
            log_text(d, "d3d11: a pipeline stage %u given a module of program type %u", stages[i].stage, shader->kind);
            pipeline_free(pipeline);
            return 0;
        }
        if (shader_object(d, shader) == 0) {
            pipeline_free(pipeline);
            return 0;
        }
        pipeline->stages[kind] = shader;
    }
    if (pipeline->stages[k_kind_vertex] == 0) {
        log_text(d, "d3d11: a graphics pipeline without a vertex shader");
        pipeline_free(pipeline);
        return 0;
    }
    if (!graphics_states(d, state, pipeline)) {
        pipeline_free(pipeline);
        return 0;
    }
    const bool tessellated = pipeline->stages[k_kind_hull] != 0;
    pipeline->topology = topology_of(tessellated ? (uint32_t)k_gpu_topology_patch_list : state.topology,
                                     tessellated ? patch_control_points : 0u);
    if (state.topology == k_gpu_topology_triangle_fan && report_once(d, k_report_fan))
        log_text(d, "d3d11: a triangle fan pipeline (drawn as a list: the frontend expands fans, caps.triangle_fans)");
    if (state.primitive_restart == 0 &&
        (state.topology == k_gpu_topology_triangle_strip || state.topology == k_gpu_topology_line_strip) &&
        report_once(d, k_report_restart))
        log_text(d, "d3d11: a strip without primitive restart (Direct3D 11 always restarts at the all-ones index)");
    __atomic_fetch_add(&d->pipelines_created, 1u, __ATOMIC_RELAXED);
    return pipeline;
}

// ---- bind groups ----

s_group *group_make(s_d3d11 *d, const s_bind_layout *layout, uint32_t lifetime)
{
    s_group *group = d->free_groups;
    if (group != 0)
        d->free_groups = group->next_free;
    else
        group = (s_group *)malloc(sizeof(s_group));
    if (group == 0)
        return 0;
    memset(group, 0, sizeof(s_group));
    group->kind = layout->kind;
    group->lifetime = lifetime;
    group->frame_serial = d->frame_serial;
    const bool frame = lifetime == k_gpu_bind_frame || lifetime == k_gpu_bind_frame_textures;
    if (frame) {
        if (!d->recording) {
            log_text(d, "d3d11: a frame bind group outside a frame");
            group_release(d, group);
            return 0;
        }
        s_group **slot = d->frames[d->frame_index].groups.push();
        if (slot == 0) {
            group_release(d, group);
            return 0;
        }
        *slot = group;
    } else if (lifetime == k_gpu_bind_cached_textures) {
        s_group **slot = d->cached_groups.push();
        if (slot == 0) {
            group_release(d, group);
            return 0;
        }
        *slot = group;
    }
    return group;
}

void group_release(s_d3d11 *d, s_group *group)
{
    if (group->kind == k_bind_textures) {
        for (uint32_t i = 0; i < group->highest_view; i++)
            release(group->srvs[i]);
        for (uint32_t i = 0; i < group->highest_sampler; i++)
            release(group->samplers[i]);
        group->highest_view = group->highest_sampler = 0;
    }
    for (s_bind_state &b : d->bind)
        if (b.textures == group)
            b.textures = 0;
    group->next_free = d->free_groups;
    d->free_groups = group;
}

// ---- frames ----

// Waits for a query's end (an event: the commands before it are done). False when the device is lost.
bool wait_query(s_d3d11 *d, ID3D11Query *query)
{
    for (uint32_t spin = 0;; spin++) {
        uint32_t done = 0;
        const HRESULT result = d->context->lpVtbl->GetData(d->context, query, &done, sizeof(done), 0);
        if (result == S_OK)
            return true;
        if (FAILED(result)) {
            report_device_removed(d, "waiting for the GPU");
            return false;
        }
        host_Sleep(spin < 64u ? 0u : 1u);
    }
}

bool recording(s_d3d11 *d, const char *caller)
{
    if (!d->recording) {
        log_text(d, "d3d11: %s outside gpu_frame_begin / gpu_frame_end", caller);
        return false;
    }
    return true;
}

// What the context has bound is unknown from here on (a pass of the backend's own bound something else).
void forget_bindings(s_d3d11 *d)
{
    for (s_stage_binding &s : d->stages) {
        s.shader = (IUnknown *)~(uintptr_t)0;
        s.valid = 0;
        s.streams_valid = 0;
    }
    memset(d->swizzle_valid, 0, sizeof(d->swizzle_valid));
    d->state_valid = 0;
    d->viewport_valid = d->scissor_valid = 0;
    d->index_valid = 0;
}

void forget_textures(s_d3d11 *d)
{
    for (s_stage_binding &s : d->stages) {
        s.valid = 0;
        s.streams_valid = 0;
    }
}

void occlusion_suspend(s_d3d11 *d);
void end_rendering(s_d3d11 *d);

gpu_result frame_begin(s_d3d11 *d)
{
    if (d->recording) {
        log_text(d, "d3d11: gpu_frame_begin inside a frame");
        return k_gpu_error;
    }
    d->frame_index = (d->frame_index + 1u) % d->frame_count;
    s_frame &frame = d->frames[d->frame_index];
    if (frame.submitted && !wait_query(d, frame.done))
        return k_gpu_device_lost;
    // the slot's frame is done: its occlusion results and GPU time before its queries are used again
    for (uint32_t r = 0; r < frame.occlusion_records; r++) {
        uint64_t total = 0;
        const s_occlusion_record &record = frame.records[r];
        for (uint32_t q = 0; q < record.query_count; q++) {
            uint64_t samples = 0;
            ID3D11Query *query = frame.occlusion_queries.items[record.queries[q]];
            if (d->context->lpVtbl->GetData(d->context, query, &samples, sizeof(samples), 0) == S_OK)
                total += samples;
        }
        frame.results[r] = total;
    }
    frame.result_count = frame.occlusion_records;
    frame.results_serial = frame.serial;
    if (frame.timestamps_written) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint = {};
        uint64_t begin = 0, end = 0;
        if (d->context->lpVtbl->GetData(d->context, frame.timestamp_disjoint, &disjoint, sizeof(disjoint), 0) == S_OK &&
            d->context->lpVtbl->GetData(d->context, frame.timestamp_begin, &begin, sizeof(begin), 0) == S_OK &&
            d->context->lpVtbl->GetData(d->context, frame.timestamp_end, &end, sizeof(end), 0) == S_OK &&
            !disjoint.Disjoint && disjoint.Frequency != 0 && end >= begin)
            d->stats.gpu_frame_ms = (float)((double)(end - begin) * 1000.0 / (double)disjoint.Frequency);
        frame.timestamps_written = 0;
    }
    destroy_retired(d, frame);
    for (uint32_t i = 0; i < frame.groups.count; i++)
        group_release(d, frame.groups.items[i]);
    frame.groups.count = 0;
    frame.serial = ++d->frame_serial;
    frame.submitted = 0;
    frame.occlusion_records = 0;
    frame.occlusion_used = 0;
    frame.acquired = 0;
    d->recording = 1;
    memset(d->bind, 0, sizeof(d->bind));
    d->occlusion_active = 0;
    d->occlusion_running = 0;
    d->rendering = 0;
    if (frame.timestamp_disjoint != 0) {
        d->context->lpVtbl->Begin(d->context, frame.timestamp_disjoint);
        d->context->lpVtbl->End(d->context, frame.timestamp_begin);
    }
    return k_gpu_ok;
}

gpu_result frame_end(s_d3d11 *d, uint32_t wait)
{
    if (!d->recording) {
        log_text(d, "d3d11: gpu_frame_end outside a frame");
        return k_gpu_error;
    }
    s_frame &frame = d->frames[d->frame_index];
    if (d->rendering)
        end_rendering(d);
    occlusion_suspend(d);
    d->occlusion_active = 0;
    if (frame.timestamp_disjoint != 0) {
        d->context->lpVtbl->End(d->context, frame.timestamp_end);
        d->context->lpVtbl->End(d->context, frame.timestamp_disjoint);
        frame.timestamps_written = 1;
    }
    d->context->lpVtbl->End(d->context, frame.done);
    frame.submitted = 1;
    d->recording = 0;
    d->present_pending = frame.acquired;
    if (wait) {
        d->context->lpVtbl->Flush(d->context);
        if (!wait_query(d, frame.done))
            return k_gpu_device_lost;
    }
    return k_gpu_ok;
}

gpu_result frame_wait(s_d3d11 *d, uint32_t slot)
{
    if (slot >= d->frame_count)
        return k_gpu_error;
    if (d->recording && slot == d->frame_index)
        return k_gpu_not_ready;
    if (!d->frames[slot].submitted)
        return k_gpu_ok;
    return wait_query(d, d->frames[slot].done) ? k_gpu_ok : k_gpu_device_lost;
}

// ---- offscreen render targets ----

struct s_render_target {
    uint32_t width, height;
    uint32_t row_pitch;
    s_image *color;
    s_image *depth;
    s_buffer *readback;
};

void render_target_destroy(s_d3d11 *d, s_render_target *target)
{
    if (target == 0)
        return;
    image_release(d, target->color);
    image_release(d, target->depth);
    buffer_release(d, target->readback);
    free(target);
}

s_render_target *render_target_make(s_d3d11 *d, uint32_t width, uint32_t height, uint32_t color_format, uint32_t flags)
{
    uint32_t block_width, block_height, block_bytes;
    if (!gpu_format_block_info(color_format, &block_width, &block_height, &block_bytes) || block_width != 1 ||
        format_of(color_format).aspect != k_aspect_color) {
        log_text(d, "d3d11: render target: format %s is not a color format", gpu_format_name(color_format));
        return 0;
    }
    s_render_target *target = (s_render_target *)calloc(1, sizeof(s_render_target));
    if (target == 0)
        return 0;
    target->width = width;
    target->height = height;
    target->row_pitch = width * block_bytes;
    s_gpu_image_desc desc = {};
    desc.view_type = k_gpu_view_2d;
    desc.format = color_format;
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    desc.mip_levels = 1;
    desc.array_layers = 1;
    desc.usage = k_gpu_image_color_attachment | k_gpu_image_transfer_src | k_gpu_image_transfer_dst | k_gpu_image_sampled;
    if ((flags & k_gpu_render_target_storage) != 0)
        desc.usage |= k_gpu_image_storage;
    target->color = image_make(d, &desc);
    if (target->color != 0 && (flags & k_gpu_render_target_depth) != 0) {
        desc.format = d->depth_format;
        desc.usage = k_gpu_image_depth_stencil_attachment;
        target->depth = image_make(d, &desc);
    }
    target->readback = buffer_make(d, target->row_pitch * height, k_gpu_buffer_transfer_dst, k_gpu_memory_readback);
    if (target->color == 0 || ((flags & k_gpu_render_target_depth) != 0 && target->depth == 0) || target->readback == 0) {
        render_target_destroy(d, target);
        return 0;
    }
    return target;
}

// ---- per-stage binding ----

void stage_set_shader(s_d3d11 *d, uint32_t stage, IUnknown *shader)
{
    s_stage_binding &s = d->stages[stage];
    if (s.shader == shader)
        return;
    s.shader = shader;
    ID3D11DeviceContext *c = d->context;
    switch (stage) {
    case k_stage_vs: c->lpVtbl->VSSetShader(c, shader, 0, 0); break;
    case k_stage_hs: c->lpVtbl->HSSetShader(c, shader, 0, 0); break;
    case k_stage_ds: c->lpVtbl->DSSetShader(c, shader, 0, 0); break;
    case k_stage_gs: c->lpVtbl->GSSetShader(c, shader, 0, 0); break;
    case k_stage_ps: c->lpVtbl->PSSetShader(c, shader, 0, 0); break;
    default: c->lpVtbl->CSSetShader(c, shader, 0, 0); break;
    }
}

void stage_set_srvs(s_d3d11 *d, uint32_t stage, uint32_t start, uint32_t count, ID3D11ShaderResourceView *const *srvs)
{
    ID3D11DeviceContext *c = d->context;
    switch (stage) {
    case k_stage_vs: c->lpVtbl->VSSetShaderResources(c, start, count, srvs); break;
    case k_stage_ds: c->lpVtbl->DSSetShaderResources(c, start, count, srvs); break;
    case k_stage_ps: c->lpVtbl->PSSetShaderResources(c, start, count, srvs); break;
    case k_stage_cs: c->lpVtbl->CSSetShaderResources(c, start, count, srvs); break;
    default: break;
    }
}

void stage_set_samplers(s_d3d11 *d, uint32_t stage, uint32_t count, ID3D11SamplerState *const *samplers)
{
    ID3D11DeviceContext *c = d->context;
    switch (stage) {
    case k_stage_vs: c->lpVtbl->VSSetSamplers(c, 0, count, samplers); break;
    case k_stage_ds: c->lpVtbl->DSSetSamplers(c, 0, count, samplers); break;
    case k_stage_ps: c->lpVtbl->PSSetSamplers(c, 0, count, samplers); break;
    case k_stage_cs: c->lpVtbl->CSSetSamplers(c, 0, count, samplers); break;
    default: break;
    }
}

// Every stage's constant buffers b0-b7 (the blocks, its swizzles, the passes'): bound once, their contents change.
void bind_constant_buffers(s_d3d11 *d)
{
    ID3D11DeviceContext *c = d->context;
    ID3D11Buffer *buffers[8];
    for (uint32_t i = 0; i < k_blocks; i++)
        buffers[i] = d->blocks[i].buffer;
    buffers[k_slot_pass] = d->pass_buffer;
    buffers[k_slot_swizzle] = d->swizzle_buffers[0];
    c->lpVtbl->VSSetConstantBuffers(c, 0, 8, buffers);
    c->lpVtbl->HSSetConstantBuffers(c, 0, 8, buffers);
    c->lpVtbl->DSSetConstantBuffers(c, 0, 8, buffers);
    c->lpVtbl->GSSetConstantBuffers(c, 0, 8, buffers);
    buffers[k_slot_swizzle] = d->swizzle_buffers[1];
    c->lpVtbl->PSSetConstantBuffers(c, 0, 8, buffers);
    buffers[k_slot_swizzle] = d->swizzle_buffers[2];
    c->lpVtbl->CSSetConstantBuffers(c, 0, 8, buffers);
}

// A dynamic buffer's whole contents replaced (WRITE_DISCARD).
bool write_dynamic(s_d3d11 *d, ID3D11Buffer *buffer, const void *data, uint32_t size, uint32_t capacity)
{
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    const HRESULT result = d->context->lpVtbl->Map(d->context, buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(result))
        return false;
    memcpy(mapped.pData, data, size);
    if (capacity > size)
        memset((uint8_t *)mapped.pData + size, 0, capacity - size);
    d->context->lpVtbl->Unmap(d->context, buffer, 0);
    return true;
}

// The constant blocks a draw reads into b0-b5: copied from the frontend's ring when the range bound changed.
void upload_blocks(s_d3d11 *d, const s_bind_state &b)
{
    for (uint32_t i = 0; i < k_blocks; i++) {
        const s_buffer *source = b.cb_buffer[i];
        const uint32_t offset = b.cb_offset[i];
        s_block &block = d->blocks[i];
        if (source == 0 || (block.source == source && block.offset == offset && block.serial == d->frame_serial))
            continue;
        if (source->mapped == 0) {
            if (report_once(d, k_report_block_source))
                log_text(d, "d3d11: a constant block in device memory (read as zeros: blocks come from upload memory)");
            continue;
        }
        const uint32_t size = offset < source->allocated
                                  ? (source->allocated - offset < k_block_size[i] ? source->allocated - offset
                                                                                  : k_block_size[i])
                                  : 0u;
        block.source = source;
        block.offset = offset;
        block.serial = d->frame_serial;
        // the same bytes as the buffer has (the ring repeats a block's contents at a new offset for most draws)
        if (block.shadow != 0 && block.size == size && memcmp(block.shadow, source->mapped + offset, size) == 0) {
            continue;
        }
        static const uint8_t k_zeros[16] = {};
        if (!write_dynamic(d, block.buffer, size != 0 ? source->mapped + offset : k_zeros, size, k_block_size[i]))
            continue;
        d->stats.dynamic_states++; // (ftrace "dyn": constant blocks uploaded)
        if (block.shadow != 0) {
            memcpy(block.shadow, source->mapped + offset, size);
            block.size = size;
        }
    }
}

const xe_vertex_fetch *vertex_fetch_block(const s_bind_state &b)
{
    const s_buffer *source = b.cb_buffer[XE_BINDING_VERTEX_FETCH];
    const uint32_t offset = b.cb_offset[XE_BINDING_VERTEX_FETCH];
    if (source == 0 || source->mapped == 0 || offset > source->allocated ||
        source->allocated - offset < sizeof(xe_vertex_fetch))
        return 0;
    return (const xe_vertex_fetch *)(source->mapped + offset);
}

// A shader's textures and samplers from the bound texture group into its stage's compacted slots, its views'
// swizzles into its swizzle buffer (0 vertex stage, 1 pixel, 2 compute).
void bind_textures(s_d3d11 *d, uint32_t stage, const s_shader *shader, const s_group *group, uint32_t swizzles)
{
    if (shader == 0)
        return;
    s_stage_binding &s = d->stages[stage];
    const uint32_t n = shader->texture_count, m = shader->sampler_count;
    ID3D11ShaderResourceView *srvs[k_max_textures];
    ID3D11SamplerState *samplers[k_max_samplers];
    uint32_t codes[k_max_textures];
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t binding = shader->textures[k];
        const bool have = group != 0 && binding < k_group_images && group->srvs[binding] != 0;
        srvs[k] = have ? group->srvs[binding] : 0;
        codes[k] = have ? group->swizzles[binding] : k_identity_swizzle;
    }
    for (uint32_t k = 0; k < m; k++) {
        const uint32_t binding = shader->samplers[k];
        samplers[k] = group != 0 && binding < k_group_samplers ? group->samplers[binding] : 0;
    }
    if (n != 0 && (!s.valid || s.srv_count < n || memcmp(s.srvs, srvs, n * sizeof(srvs[0])) != 0)) {
        stage_set_srvs(d, stage, 0, n, srvs);
        memcpy(s.srvs, srvs, n * sizeof(srvs[0]));
        if (!s.valid || s.srv_count < n)
            s.srv_count = n;
    }
    if (m != 0 && (!s.valid || s.sampler_count < m || memcmp(s.samplers, samplers, m * sizeof(samplers[0])) != 0)) {
        stage_set_samplers(d, stage, m, samplers);
        memcpy(s.samplers, samplers, m * sizeof(samplers[0]));
        if (!s.valid || s.sampler_count < m)
            s.sampler_count = m;
    }
    if (!s.valid) {
        if (n == 0)
            s.srv_count = 0;
        if (m == 0)
            s.sampler_count = 0;
        s.valid = 1;
    }
    if (n != 0 && (!d->swizzle_valid[swizzles] || memcmp(d->swizzle_set[swizzles], codes, n * sizeof(codes[0])) != 0)) {
        uint32_t all[k_max_textures];
        for (uint32_t k = 0; k < k_max_textures; k++)
            all[k] = k < n ? codes[k] : k_identity_swizzle;
        write_dynamic(d, d->swizzle_buffers[swizzles], all, sizeof(all), sizeof(all));
        memcpy(d->swizzle_set[swizzles], all, sizeof(all));
        d->swizzle_valid[swizzles] = 1;
    }
}

// The vertex streams t32-t47 of a stage, their upload-memory bytes (the ranges the fetch constants give) sent first.
void bind_streams(s_d3d11 *d, uint32_t stage, const s_bind_state &b)
{
    s_stage_binding &s = d->stages[stage];
    const xe_vertex_fetch *vf = vertex_fetch_block(b);
    ID3D11ShaderResourceView *srvs[XE_D3D12_VERTEX_STREAMS];
    for (uint32_t i = 0; i < k_streams; i++) {
        s_buffer *buffer = b.streams[i];
        srvs[i] = buffer != 0 ? buffer->srv : 0;
        bool exported = false;
        for (uint32_t e = 0; e < k_exports && buffer != 0 && !exported; e++)
            exported = b.exports[e] == buffer;
        if (exported && buffer->srv != 0) {
            // read from a copy made now: the draw's export (its UAV) would unbind the buffer's own reading view
            if (buffer->alias == 0)
                buffer->alias = buffer_make(d, buffer->allocated, k_gpu_buffer_storage, k_gpu_memory_gpu);
            s_buffer *alias = buffer->alias;
            if (alias != 0 && alias->srv != 0) {
                uint32_t begin = 0, end = buffer->allocated;
                if (vf != 0 && vf->stream[i].size_bytes != 0 && vf->stream[i].address_lo < buffer->allocated) {
                    begin = vf->stream[i].address_lo & ~3u;
                    const uint64_t last = (uint64_t)vf->stream[i].address_lo + vf->stream[i].size_bytes;
                    end = last < buffer->allocated ? align_up((uint32_t)last, 4u) : buffer->allocated;
                    if (end > buffer->allocated)
                        end = buffer->allocated;
                }
                const D3D11_BOX box = { begin, 0, 0, end, 1, 1 };
                d->context->lpVtbl->CopySubresourceRegion(d->context, alias->buffer, 0, begin, 0, 0, buffer->buffer, 0,
                                                          &box);
                srvs[i] = alias->srv;
            }
        }
        if (buffer != 0 && buffer->srv == 0 && report_once(d, k_report_storage_view))
            log_text(d, "d3d11: a vertex stream in a buffer without storage use (read as zeros)");
        if (buffer != 0 && buffer->memory == k_gpu_memory_upload) {
            if (vf != 0) {
                const uint32_t begin = vf->stream[i].address_lo;
                const uint32_t size = vf->stream[i].size_bytes;
                if (size != 0)
                    sync_range(d, buffer, begin, begin + size > begin ? begin + size : buffer->allocated);
            } else {
                sync_range(d, buffer, 0, buffer->size);
            }
        }
    }
    if (!s.streams_valid || memcmp(s.streams, srvs, sizeof(srvs)) != 0) {
        stage_set_srvs(d, stage, k_stream_slot, k_streams, srvs);
        memcpy(s.streams, srvs, sizeof(srvs));
        s.streams_valid = 1;
    }
}

// The memexport buffers u4-u7 of the pixel or compute stage (NULL: none). Binding a buffer for writing unbinds its
// reading views everywhere: the stages' views are bound again before the next draw.
void bind_exports(s_d3d11 *d, bool compute, s_buffer *const *exports)
{
    ID3D11UnorderedAccessView *uavs[XE_D3D12_MEMEXPORT_BUFFERS] = {};
    if (exports != 0) {
        for (uint32_t e = 0; e < k_exports; e++) {
            uavs[e] = exports[e] != 0 ? exports[e]->uav : 0;
            if (exports[e] != 0 && exports[e]->uav == 0 && report_once(d, k_report_storage_view))
                log_text(d, "d3d11: a memexport into a buffer without storage use in device memory (dropped)");
        }
    }
    ID3D11UnorderedAccessView **set = compute ? d->cs_uavs : d->ps_uavs;
    uint32_t &bound = compute ? d->cs_uavs_bound : d->ps_uavs_bound;
    const bool any = uavs[0] != 0 || uavs[1] != 0 || uavs[2] != 0 || uavs[3] != 0;
    if (bound == 1u && memcmp(set, uavs, sizeof(uavs)) == 0)
        return;
    if (bound == 0u && !any)
        return;
    if (compute)
        d->context->lpVtbl->CSSetUnorderedAccessViews(d->context, k_export_slot, k_exports, uavs, 0);
    else
        d->context->lpVtbl->OMSetRenderTargetsAndUnorderedAccessViews(d->context, k_keep_targets, 0, 0, k_export_slot,
                                                                      k_exports, uavs, 0);
    memcpy(set, uavs, sizeof(uavs));
    bound = any ? 1u : 0u;
    if (any)
        forget_textures(d);
}

// The draw's or dispatch's bindings onto the context: shaders, constants, textures, streams, exports, state. False when
// it cannot be drawn.
bool prepare(s_d3d11 *d, uint32_t bind_point, const char *caller)
{
    if (!recording(d, caller))
        return false;
    s_bind_state &b = d->bind[bind_point];
    const s_pipeline *pipeline = b.pipeline;
    if (pipeline == 0) {
        log_text(d, "d3d11: %s without a pipeline bound", caller);
        return false;
    }
    const s_group *textures = b.textures;
    if (textures != 0 && (textures->lifetime == k_gpu_bind_frame || textures->lifetime == k_gpu_bind_frame_textures) &&
        textures->frame_serial != d->frame_serial)
        textures = 0; // a frame group of an earlier frame is gone
    upload_blocks(d, b);
    if (bind_point == k_gpu_bind_compute) {
        s_shader *cs = pipeline->stages[k_kind_compute];
        IUnknown *object = shader_object(d, cs);
        if (object == 0)
            return false;
        stage_set_shader(d, k_stage_cs, object);
        bind_exports(d, true, cs->exports ? b.exports : 0);
        bind_textures(d, k_stage_cs, cs, textures, 2);
        if (cs->streams)
            bind_streams(d, k_stage_cs, b);
        return true;
    }
    // a buffer a dispatch wrote stays bound for writing until unbound: a draw may read it (streams)
    if (d->cs_uavs_bound)
        bind_exports(d, true, 0);
    s_shader *const *stages = pipeline->stages;
    stage_set_shader(d, k_stage_vs, shader_object(d, stages[k_kind_vertex]));
    stage_set_shader(d, k_stage_hs, stages[k_kind_hull] != 0 ? shader_object(d, stages[k_kind_hull]) : 0);
    stage_set_shader(d, k_stage_ds, stages[k_kind_domain] != 0 ? shader_object(d, stages[k_kind_domain]) : 0);
    stage_set_shader(d, k_stage_gs, stages[k_kind_geometry] != 0 ? shader_object(d, stages[k_kind_geometry]) : 0);
    stage_set_shader(d, k_stage_ps, stages[k_kind_pixel] != 0 ? shader_object(d, stages[k_kind_pixel]) : 0);
    const s_shader *ps = stages[k_kind_pixel];
    bind_exports(d, false, ps != 0 && ps->exports ? b.exports : 0);
    // the translated vertex shader is the domain shader of a tessellated draw
    const bool domain = stages[k_kind_domain] != 0;
    const s_shader *vertex = domain ? stages[k_kind_domain] : stages[k_kind_vertex];
    bind_textures(d, domain ? k_stage_ds : k_stage_vs, vertex, textures, 0);
    bind_textures(d, k_stage_ps, ps, textures, 1);
    if (vertex->streams)
        bind_streams(d, domain ? k_stage_ds : k_stage_vs, b);
    ID3D11DeviceContext *c = d->context;
    if (!d->state_valid || d->topology_set != pipeline->topology) {
        c->lpVtbl->IASetPrimitiveTopology(c, pipeline->topology);
        d->topology_set = pipeline->topology;
    }
    if (!d->state_valid || d->raster_set != pipeline->raster) {
        c->lpVtbl->RSSetState(c, pipeline->raster);
        d->raster_set = pipeline->raster;
    }
    if (!d->state_valid || d->depth_set != pipeline->depth || d->stencil_ref_set != d->stencil_wanted) {
        c->lpVtbl->OMSetDepthStencilState(c, pipeline->depth, d->stencil_wanted);
        d->depth_set = pipeline->depth;
        d->stencil_ref_set = d->stencil_wanted;
    }
    float factor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    if (pipeline->uses_blend_factor) {
        memcpy(factor, d->blend_wanted, sizeof(factor));
        if (pipeline->alpha_splat)
            factor[0] = factor[1] = factor[2] = factor[3];
    }
    if (!d->state_valid || d->blend_set != pipeline->blend ||
        (pipeline->uses_blend_factor && memcmp(d->blend_factor_set, factor, sizeof(factor)) != 0)) {
        c->lpVtbl->OMSetBlendState(c, pipeline->blend, factor, 0xffffffffu);
        d->blend_set = pipeline->blend;
        memcpy(d->blend_factor_set, factor, sizeof(factor));
    }
    d->state_valid = 1;
    if (!d->viewport_valid) {
        c->lpVtbl->RSSetViewports(c, 1, &d->viewport);
        d->viewport_valid = 1;
    }
    if (!d->scissor_valid) {
        c->lpVtbl->RSSetScissorRects(c, 1, &d->scissor);
        d->scissor_valid = 1;
    }
    return true;
}

// ---- the backend's own passes (d3d11_copy.hlsl) ----

bool pass_ready(s_d3d11 *d, uint32_t pass)
{
    if (d->passes[pass] != 0)
        return true;
    struct s_code {
        const uint8_t *code;
        size_t size;
    };
    static const s_code k_pixel[k_pass_count] = {
        { k_d3d11_copy_color_dxbc, sizeof(k_d3d11_copy_color_dxbc) },
        { k_d3d11_copy_present_dxbc, sizeof(k_d3d11_copy_present_dxbc) },
        { k_d3d11_copy_depth_dxbc, sizeof(k_d3d11_copy_depth_dxbc) },
        { k_d3d11_copy_stencil_dxbc, sizeof(k_d3d11_copy_stencil_dxbc) },
        { k_d3d11_clear_dxbc, sizeof(k_d3d11_clear_dxbc) },
        { k_d3d11_copy_buffer_dxbc, sizeof(k_d3d11_copy_buffer_dxbc) },
        { k_d3d11_copy_pwl_decode_dxbc, sizeof(k_d3d11_copy_pwl_decode_dxbc) },
        { k_d3d11_copy_pwl_encode_dxbc, sizeof(k_d3d11_copy_pwl_encode_dxbc) },
    };
    HRESULT result = S_OK;
    if (d->pass_vs == 0)
        result = d->device->lpVtbl->CreateVertexShader(d->device, k_d3d11_copy_vs_dxbc, sizeof(k_d3d11_copy_vs_dxbc), 0,
                                                       &d->pass_vs);
    if (SUCCEEDED(result))
        result = d->device->lpVtbl->CreatePixelShader(d->device, k_pixel[pass].code, k_pixel[pass].size, 0,
                                                      (ID3D11PixelShader **)&d->passes[pass]);
    if (FAILED(result)) {
        log_text(d, "d3d11: the backend's pass %u could not be made: %s %08x", pass, hresult_text(result),
                 (uint32_t)result);
        return false;
    }
    return true;
}

void pass_constants(s_d3d11 *d, const s_pass_constants &constants)
{
    write_dynamic(d, d->pass_buffer, &constants, sizeof(constants), sizeof(constants));
}

// One draw of a pass into the targets bound: `rect` its viewport and scissor, `t0` / `t1` its sources.
void pass_draw(s_d3d11 *d, uint32_t pass, ID3D11BlendState *blend, ID3D11DepthStencilState *depth, uint32_t stencil_ref,
               ID3D11ShaderResourceView *t0, ID3D11ShaderResourceView *t1, const s_pass_constants &constants,
               const D3D11_RECT &rect)
{
    if (!pass_ready(d, pass))
        return;
    ID3D11DeviceContext *c = d->context;
    stage_set_shader(d, k_stage_vs, d->pass_vs);
    stage_set_shader(d, k_stage_hs, 0);
    stage_set_shader(d, k_stage_ds, 0);
    stage_set_shader(d, k_stage_gs, 0);
    stage_set_shader(d, k_stage_ps, d->passes[pass]);
    pass_constants(d, constants);
    ID3D11ShaderResourceView *srvs[2] = { t0, t1 };
    c->lpVtbl->PSSetShaderResources(c, 0, 2, srvs);
    c->lpVtbl->PSSetSamplers(c, 0, 1, &d->linear_clamp);
    d->stages[k_stage_ps].valid = 0;
    c->lpVtbl->IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->lpVtbl->RSSetState(c, d->pass_raster);
    static const float k_zero[4] = {};
    c->lpVtbl->OMSetBlendState(c, blend != 0 ? blend : d->pass_blend, k_zero, 0xffffffffu);
    c->lpVtbl->OMSetDepthStencilState(c, depth != 0 ? depth : d->pass_depth_off, stencil_ref);
    d->state_valid = 0;
    const D3D11_VIEWPORT viewport = { (float)rect.left, (float)rect.top, (float)(rect.right - rect.left),
                                      (float)(rect.bottom - rect.top), 0.0f, 1.0f };
    c->lpVtbl->RSSetViewports(c, 1, &viewport);
    c->lpVtbl->RSSetScissorRects(c, 1, &rect);
    d->viewport_valid = d->scissor_valid = 0; // the frontend's go back before its next draw
    c->lpVtbl->Draw(c, 3, 0);
    // the sources unbound (they may be targets next)
    ID3D11ShaderResourceView *none[2] = {};
    c->lpVtbl->PSSetShaderResources(c, 0, 2, none);
}

// A blend state writing the color targets of `mask` only (the clear pass); a depth / stencil state clearing depth
// (bit 0) and stencil (bit 1).
ID3D11BlendState *clear_blend(s_d3d11 *d, uint32_t mask);
ID3D11DepthStencilState *clear_depth_state(s_d3d11 *d, uint32_t what);

// ---- rendering ----

void occlusion_resume(s_d3d11 *d);

void set_viewport(s_d3d11 *d, float x, float y, float width, float height, float min_depth, float max_depth)
{
    d->viewport.TopLeftX = x;
    d->viewport.TopLeftY = y;
    d->viewport.Width = width;
    d->viewport.Height = height;
    d->viewport.MinDepth = min_depth;
    d->viewport.MaxDepth = max_depth;
    d->viewport_valid = 0;
}

void set_scissor(s_d3d11 *d, int32_t x, int32_t y, uint32_t width, uint32_t height)
{
    d->scissor.left = x;
    d->scissor.top = y;
    d->scissor.right = x + (int32_t)width;
    d->scissor.bottom = y + (int32_t)height;
    d->scissor_valid = 0;
}

// The render targets unbound (an image rendered to is sampled, copied or written by a helper next).
void unbind_targets(s_d3d11 *d)
{
    if (!d->targets_bound)
        return;
    d->context->lpVtbl->OMSetRenderTargets(d->context, 0, 0, 0);
    d->targets_bound = 0;
    d->ps_uavs_bound = 0;
    memset(d->ps_uavs, 0, sizeof(d->ps_uavs));
}

void end_rendering(s_d3d11 *d)
{
    // the open occlusion query ends here and the next rendering begins another (Vulkan's rule): the backend's own
    // copies and present, drawn between renderings, are never counted
    occlusion_suspend(d);
    d->rendering = 0;
    unbind_targets(d);
}

// Clears rectangles of the targets bound (those of `mask` among the colors, depth, stencil) by drawing (Direct3D 11.0
// clears whole views only).
void clear_by_drawing(s_d3d11 *d, uint32_t flags, uint32_t mask, const float color[4], float depth, uint32_t stencil,
                      const D3D11_RECT *rects, uint32_t count)
{
    const bool depth_clear = (flags & k_gpu_clear_depth) != 0 && d->depth != 0;
    const bool stencil_clear = (flags & k_gpu_clear_stencil) != 0 && d->depth != 0 &&
                               (d->depth->aspect & k_aspect_stencil) != 0;
    uint32_t colors = 0;
    if ((flags & k_gpu_clear_color) != 0)
        for (uint32_t i = 0; i < d->color_count; i++)
            if (d->colors[i] != 0 && (mask & (1u << i)) != 0)
                colors |= 1u << i;
    if (colors == 0 && !depth_clear && !stencil_clear)
        return;
    s_pass_constants constants = {};
    memcpy(constants.clear_color, color, sizeof(constants.clear_color));
    constants.clear_depth[0] = depth;
    ID3D11BlendState *blend = clear_blend(d, colors);
    ID3D11DepthStencilState *depth_state = clear_depth_state(d, (depth_clear ? 1u : 0u) | (stencil_clear ? 2u : 0u));
    for (uint32_t i = 0; i < count; i++)
        pass_draw(d, k_pass_clear, blend, depth_state, stencil & 0xffu, 0, 0, constants, rects[i]);
}

void begin_rendering(s_d3d11 *d, s_gpu_image *const *colors_in, uint32_t color_count, s_gpu_image *depth_in,
                     const s_gpu_clear *clear)
{
    if (!recording(d, "gpu_cmd_begin_rendering"))
        return;
    if (d->rendering)
        end_rendering(d);
    if (color_count > GPU_MAX_COLOR_ATTACHMENTS)
        color_count = GPU_MAX_COLOR_ATTACHMENTS;
    while (color_count != 0 && colors_in[color_count - 1u] == 0)
        color_count--;
    const uint32_t flags = clear != 0 ? clear->flags : 0u;
    uint32_t width = 0, height = 0;
    bool sized = false;
    ID3D11RenderTargetView *targets[GPU_MAX_COLOR_ATTACHMENTS] = {};
    for (uint32_t i = 0; i < GPU_MAX_COLOR_ATTACHMENTS; i++)
        d->colors[i] = 0;
    for (uint32_t i = 0; i < color_count; i++) {
        s_image *image = (s_image *)colors_in[i];
        if (image == 0)
            continue;
        if (image->rtv == 0) {
            log_text(d, "d3d11: gpu_cmd_begin_rendering: color attachment %u is not a render target", i);
            continue;
        }
        d->colors[i] = image;
        if (!sized || image->desc.width < width)
            width = image->desc.width;
        if (!sized || image->desc.height < height)
            height = image->desc.height;
        sized = true;
        targets[i] = image->rtv;
    }
    s_image *depth = (s_image *)depth_in;
    if (depth != 0 && depth->dsv == 0) {
        log_text(d, "d3d11: gpu_cmd_begin_rendering: the depth attachment is not a depth / stencil image");
        depth = 0;
    }
    if (depth != 0) {
        if (!sized || depth->desc.width < width)
            width = depth->desc.width;
        if (!sized || depth->desc.height < height)
            height = depth->desc.height;
        sized = true;
    }
    if (!sized) {
        log_text(d, "d3d11: begin rendering without attachments");
        return;
    }
    d->context->lpVtbl->OMSetRenderTargets(d->context, color_count, color_count != 0 ? targets : 0,
                                           depth != 0 ? depth->dsv : 0);
    d->targets_bound = 1;
    d->ps_uavs_bound = 2; // unknown: set again by the next draw that exports
    forget_textures(d);   // views of the targets were unbound
    d->color_count = color_count;
    d->depth = depth;
    d->rendering = 1;
    d->rendering_width = width;
    d->rendering_height = height;
    set_viewport(d, 0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f);
    set_scissor(d, 0, 0, width, height);
    // clears: a whole view at once; a view larger than the render area by drawing
    uint32_t drawn = 0;
    if ((flags & k_gpu_clear_color) != 0) {
        for (uint32_t i = 0; i < color_count; i++) {
            s_image *image = d->colors[i];
            if (image == 0 || (clear->color_mask & (1u << i)) == 0)
                continue;
            if (image->desc.width == width && image->desc.height == height)
                d->context->lpVtbl->ClearRenderTargetView(d->context, image->rtv, clear->color);
            else
                drawn |= 1u << i;
        }
    }
    if (depth != 0) {
        uint32_t clears = (flags & k_gpu_clear_depth) != 0 ? (uint32_t)D3D11_CLEAR_DEPTH : 0u;
        if ((flags & k_gpu_clear_stencil) != 0 && (depth->aspect & k_aspect_stencil) != 0)
            clears |= D3D11_CLEAR_STENCIL;
        if (clears != 0) {
            if (depth->desc.width == width && depth->desc.height == height)
                d->context->lpVtbl->ClearDepthStencilView(d->context, depth->dsv, clears, clear->depth,
                                                          (UINT8)clear->stencil);
            else
                drawn |= clears << 8;
        }
    }
    if (drawn != 0) {
        const D3D11_RECT area = { 0, 0, (int32_t)width, (int32_t)height };
        const uint32_t pass_flags = ((drawn & 0xffu) != 0 ? (uint32_t)k_gpu_clear_color : 0u) |
                                    ((drawn & (D3D11_CLEAR_DEPTH << 8)) != 0 ? (uint32_t)k_gpu_clear_depth : 0u) |
                                    ((drawn & (D3D11_CLEAR_STENCIL << 8)) != 0 ? (uint32_t)k_gpu_clear_stencil : 0u);
        clear_by_drawing(d, pass_flags, drawn & 0xffu, clear->color, clear->depth, clear->stencil, &area, 1);
    }
    occlusion_resume(d);
}

void clear_attachments(s_d3d11 *d, const s_gpu_clear *clear, const int32_t *rects, uint32_t rect_count)
{
    if (!recording(d, "gpu_cmd_clear_attachments") || clear == 0)
        return;
    if (!d->rendering) {
        log_text(d, "d3d11: gpu_cmd_clear_attachments outside rendering");
        return;
    }
    D3D11_RECT local[16];
    D3D11_RECT *areas = rect_count <= 16u ? local : (D3D11_RECT *)malloc(rect_count * sizeof(D3D11_RECT));
    if (areas == 0)
        return;
    uint32_t count = 0;
    bool whole = false;
    if (rects == 0 || rect_count == 0) {
        areas[count++] = D3D11_RECT{ 0, 0, (int32_t)d->rendering_width, (int32_t)d->rendering_height };
    } else {
        for (uint32_t i = 0; i < rect_count; i++) {
            const int32_t x0 = rects[4 * i] < 0 ? 0 : rects[4 * i];
            const int32_t y0 = rects[4 * i + 1] < 0 ? 0 : rects[4 * i + 1];
            const int32_t x1 = rects[4 * i + 2] > (int32_t)d->rendering_width ? (int32_t)d->rendering_width : rects[4 * i + 2];
            const int32_t y1 =
                rects[4 * i + 3] > (int32_t)d->rendering_height ? (int32_t)d->rendering_height : rects[4 * i + 3];
            if (x1 > x0 && y1 > y0)
                areas[count++] = D3D11_RECT{ x0, y0, x1, y1 };
        }
    }
    if (count == 1 && areas[0].left == 0 && areas[0].top == 0 && areas[0].right == (int32_t)d->rendering_width &&
        areas[0].bottom == (int32_t)d->rendering_height)
        whole = true;
    // a whole-view clear where the render area is the view; otherwise drawn
    uint32_t draw_colors = 0, draw_flags = 0;
    if ((clear->flags & k_gpu_clear_color) != 0) {
        for (uint32_t i = 0; i < d->color_count; i++) {
            s_image *image = d->colors[i];
            if (image == 0 || (clear->color_mask & (1u << i)) == 0)
                continue;
            if (whole && image->desc.width == d->rendering_width && image->desc.height == d->rendering_height)
                d->context->lpVtbl->ClearRenderTargetView(d->context, image->rtv, clear->color);
            else
                draw_colors |= 1u << i;
        }
        if (draw_colors != 0)
            draw_flags |= k_gpu_clear_color;
    }
    if (d->depth != 0) {
        uint32_t clears = (clear->flags & k_gpu_clear_depth) != 0 ? (uint32_t)D3D11_CLEAR_DEPTH : 0u;
        if ((clear->flags & k_gpu_clear_stencil) != 0 && (d->depth->aspect & k_aspect_stencil) != 0)
            clears |= D3D11_CLEAR_STENCIL;
        if (clears != 0) {
            if (whole && d->depth->desc.width == d->rendering_width && d->depth->desc.height == d->rendering_height)
                d->context->lpVtbl->ClearDepthStencilView(d->context, d->depth->dsv, clears, clear->depth,
                                                          (UINT8)clear->stencil);
            else
                draw_flags |= ((clears & D3D11_CLEAR_DEPTH) != 0 ? (uint32_t)k_gpu_clear_depth : 0u) |
                              ((clears & D3D11_CLEAR_STENCIL) != 0 ? (uint32_t)k_gpu_clear_stencil : 0u);
        }
    }
    if (draw_flags != 0 && count != 0) {
        // occlusion: the clear's samples are not the draws' (Vulkan's vkCmdClearAttachments is not counted)
        const uint32_t running = d->occlusion_running;
        occlusion_suspend(d);
        clear_by_drawing(d, draw_flags, draw_colors, clear->color, clear->depth, clear->stencil, areas, count);
        if (running != 0)
            occlusion_resume(d);
    }
    if (areas != local)
        free(areas);
}

// ---- drawing ----

void bind_pipeline(s_d3d11 *d, const s_pipeline *pipeline, const s_gpu_graphics_state *state)
{
    if (!recording(d, "gpu_cmd_bind_pipeline") || pipeline == 0)
        return;
    s_bind_state &b = d->bind[pipeline->bind_point == k_gpu_bind_compute ? 1 : 0];
    if (b.pipeline == pipeline)
        d->stats.pipelines_skipped++;
    else
        d->stats.pipelines++;
    b.pipeline = pipeline;
    if (pipeline->bind_point == k_gpu_bind_graphics) {
        d->stencil_wanted = state != 0 ? state->stencil_front.reference & 0xffu : pipeline->stencil_reference;
        memcpy(d->blend_wanted, state != 0 ? state->blend_constants : pipeline->blend_factor, sizeof(d->blend_wanted));
    }
}

void bind_group(s_d3d11 *d, const s_pipeline *pipeline, gpu_bind_group handle, uint32_t offset_count,
                const uint32_t *offsets)
{
    if (!recording(d, "gpu_cmd_bind_group") || pipeline == 0)
        return;
    s_group *group = pointer_of<s_group>(handle);
    if (group == 0)
        return;
    s_bind_state &b = d->bind[pipeline->bind_point == k_gpu_bind_compute ? 1 : 0];
    d->stats.sets++;
    if (group->kind == k_bind_constants) {
        // the dynamic offsets in binding order (every constant block of the layout is a dynamic uniform buffer)
        uint32_t next = 0;
        for (uint32_t i = 0; i < k_blocks; i++) {
            if (group->buffers[i] == 0) {
                b.cb_buffer[i] = 0;
                continue;
            }
            const uint32_t dynamic = next < offset_count ? offsets[next] : 0u;
            next++;
            b.cb_buffer[i] = group->buffers[i];
            b.cb_offset[i] = group->offsets[i] + dynamic;
        }
    } else {
        b.textures = group;
    }
}

void bind_index_buffer(s_d3d11 *d, s_buffer *buffer, uint32_t offset, uint32_t index_type)
{
    if (!recording(d, "gpu_cmd_bind_index_buffer") || buffer == 0)
        return;
    if (d->index_valid && d->index_buffer == buffer && d->index_offset == offset && d->index_type == index_type) {
        d->stats.index_buffers_skipped++;
        return;
    }
    d->index_buffer = buffer;
    d->index_offset = offset;
    d->index_type = index_type;
    d->index_valid = 0;
    d->stats.index_buffers++;
}

void draw_indexed(s_d3d11 *d, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                  int32_t vertex_offset, uint32_t first_instance)
{
    if (!d->rendering) {
        log_text(d, "d3d11: gpu_cmd_draw_indexed outside rendering");
        return;
    }
    if (d->index_buffer == 0) {
        log_text(d, "d3d11: gpu_cmd_draw_indexed without an index buffer");
        return;
    }
    if (!prepare(d, k_gpu_bind_graphics, "gpu_cmd_draw_indexed"))
        return;
    const uint32_t index_bytes = d->index_type == k_gpu_index_uint16 ? 2u : 4u;
    const uint64_t begin = (uint64_t)d->index_offset + (uint64_t)first_index * index_bytes;
    const uint64_t end = begin + (uint64_t)index_count * index_bytes;
    if (begin < d->index_buffer->allocated)
        sync_range(d, d->index_buffer, (uint32_t)begin,
                   end < d->index_buffer->allocated ? (uint32_t)end : d->index_buffer->allocated);
    if (!d->index_valid) {
        d->context->lpVtbl->IASetIndexBuffer(d->context, d->index_buffer->buffer,
                                             index_bytes == 2u ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT,
                                             d->index_offset);
        d->index_valid = 1;
    }
    if (instance_count == 1u && first_instance == 0u)
        d->context->lpVtbl->DrawIndexed(d->context, index_count, first_index, vertex_offset);
    else
        d->context->lpVtbl->DrawIndexedInstanced(d->context, index_count, instance_count, first_index, vertex_offset,
                                                 first_instance);
}

void draw(s_d3d11 *d, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance)
{
    if (!d->rendering) {
        log_text(d, "d3d11: gpu_cmd_draw outside rendering");
        return;
    }
    if (!prepare(d, k_gpu_bind_graphics, "gpu_cmd_draw"))
        return;
    if (instance_count == 1u && first_instance == 0u)
        d->context->lpVtbl->Draw(d->context, vertex_count, first_vertex);
    else
        d->context->lpVtbl->DrawInstanced(d->context, vertex_count, instance_count, first_vertex, first_instance);
}

void dispatch(s_d3d11 *d, uint32_t x, uint32_t y, uint32_t z)
{
    if (d->rendering)
        end_rendering(d); // (a pass's images may be read or written here)
    else
        unbind_targets(d);
    if (prepare(d, k_gpu_bind_compute, "gpu_cmd_dispatch"))
        d->context->lpVtbl->Dispatch(d->context, x, y, z);
}

void xenos_bind_memory(s_d3d11 *d, const s_pipeline *pipeline, s_buffer *const *streams, s_buffer *const *exports)
{
    if (!recording(d, "gpu_cmd_xenos_bind_memory") || pipeline == 0)
        return;
    s_bind_state &b = d->bind[pipeline->bind_point == k_gpu_bind_compute ? 1 : 0];
    for (uint32_t s = 0; s < k_streams; s++)
        b.streams[s] = streams != 0 ? streams[s] : 0;
    for (uint32_t e = 0; e < k_exports; e++) {
        b.exports[e] = exports != 0 ? exports[e] : 0;
        for (uint32_t s = 0; s < k_streams && b.exports[e] != 0; s++)
            if (b.streams[s] == b.exports[e] && report_once(d, k_report_stream_export_alias))
                log_text(d, "d3d11: a draw reads a vertex stream from the buffer it exports to (read from a copy)");
    }
}

const HRESULT E_FAIL_HRESULT = (HRESULT)0x80004005u;

// ---- pass states ----

ID3D11BlendState *clear_blend(s_d3d11 *d, uint32_t mask)
{
    mask &= (1u << GPU_MAX_COLOR_ATTACHMENTS) - 1u;
    if (d->clear_blends[mask] != 0)
        return d->clear_blends[mask];
    D3D11_BLEND_DESC desc = {};
    desc.IndependentBlendEnable = 1;
    for (uint32_t i = 0; i < 8; i++) {
        D3D11_RENDER_TARGET_BLEND_DESC &target = desc.RenderTarget[i];
        target.SrcBlend = target.SrcBlendAlpha = D3D11_BLEND_ONE;
        target.DestBlend = target.DestBlendAlpha = D3D11_BLEND_ZERO;
        target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = (mask & (1u << i)) != 0 ? (UINT8)D3D11_COLOR_WRITE_ENABLE_ALL : (UINT8)0;
    }
    if (FAILED(d->device->lpVtbl->CreateBlendState(d->device, &desc, &d->clear_blends[mask])))
        d->clear_blends[mask] = 0;
    return d->clear_blends[mask];
}

// A depth / stencil state that writes always: depth (`depth`), the stencil bits of `stencil_mask` (replaced by the
// reference).
ID3D11DepthStencilState *write_depth_state(s_d3d11 *d, bool depth, uint32_t stencil_mask)
{
    D3D11_DEPTH_STENCIL_DESC desc = {};
    desc.DepthEnable = depth;
    desc.DepthWriteMask = depth ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    desc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    desc.StencilEnable = stencil_mask != 0;
    desc.StencilReadMask = 0xff;
    desc.StencilWriteMask = (UINT8)stencil_mask;
    D3D11_DEPTH_STENCILOP_DESC *faces[2] = { &desc.FrontFace, &desc.BackFace };
    for (uint32_t f = 0; f < 2; f++) {
        faces[f]->StencilFailOp = D3D11_STENCIL_OP_KEEP;
        faces[f]->StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
        faces[f]->StencilPassOp = D3D11_STENCIL_OP_REPLACE;
        faces[f]->StencilFunc = D3D11_COMPARISON_ALWAYS;
    }
    ID3D11DepthStencilState *state = 0;
    if (FAILED(d->device->lpVtbl->CreateDepthStencilState(d->device, &desc, &state)))
        return 0;
    return state;
}

ID3D11DepthStencilState *clear_depth_state(s_d3d11 *d, uint32_t what)
{
    what &= 3u;
    if (what == 0)
        return d->pass_depth_off;
    if (d->clear_depths[what] == 0)
        d->clear_depths[what] = write_depth_state(d, (what & 1u) != 0, (what & 2u) != 0 ? 0xffu : 0u);
    return d->clear_depths[what];
}

// ---- copies ----

UINT subresource(const s_image *image, uint32_t level, uint32_t layer)
{
    return image->desc.view_type == k_gpu_view_3d ? level : level + layer * image->desc.mip_levels;
}

uint32_t level_of(const s_image *image, UINT index)
{
    const uint32_t levels = image->desc.mip_levels != 0 ? image->desc.mip_levels : 1u;
    return image->desc.view_type == k_gpu_view_3d ? index : index % levels;
}

// A level's extent in texels of the resource (block-compressed: whole blocks, which copies may address).
void level_extent(const s_image *image, uint32_t level, uint32_t *width, uint32_t *height)
{
    uint32_t w = level < 32u ? image->desc.width >> level : 0u, h = level < 32u ? image->desc.height >> level : 0u;
    uint32_t block_width = 1, block_height = 1, block_bytes = 4;
    gpu_format_block_info(image->internal_format, &block_width, &block_height, &block_bytes);
    *width = align_up(w != 0 ? w : 1u, block_width);
    *height = align_up(h != 0 ? h : 1u, block_height);
}

// One axis of a copy clipped to both images (the release runtime does not check copy boxes: one past the edge is a
// driver crash, as on AMD). False when nothing is left.
bool clip_axis(int32_t &source, uint32_t source_extent, int32_t &destination, uint32_t destination_extent,
               uint32_t &size)
{
    if (source < 0) {
        if ((uint32_t)-source >= size)
            return false;
        size -= (uint32_t)-source;
        destination -= source;
        source = 0;
    }
    if (destination < 0) {
        if ((uint32_t)-destination >= size)
            return false;
        size -= (uint32_t)-destination;
        source -= destination;
        destination = 0;
    }
    if ((uint32_t)source >= source_extent || (uint32_t)destination >= destination_extent)
        return false;
    if (size > source_extent - (uint32_t)source)
        size = source_extent - (uint32_t)source;
    if (size > destination_extent - (uint32_t)destination)
        size = destination_extent - (uint32_t)destination;
    return size != 0;
}

// A rectangle copy from a source level into a destination level clipped to both (`destination` 0: the source only).
bool clip_copy(const s_image *source, uint32_t source_level, int32_t &source_x, int32_t &source_y,
               const s_image *destination, uint32_t destination_level, int32_t &destination_x,
               int32_t &destination_y, uint32_t &width, uint32_t &height)
{
    uint32_t source_width, source_height, destination_width = 0xffffffu, destination_height = 0xffffffu;
    level_extent(source, source_level, &source_width, &source_height);
    if (destination != 0)
        level_extent(destination, destination_level, &destination_width, &destination_height);
    return clip_axis(source_x, source_width, destination_x, destination_width, width) &&
           clip_axis(source_y, source_height, destination_y, destination_height, height);
}

// A staging texture of the size and format from the pool (or made).
ID3D11Resource *staging_get(s_d3d11 *d, uint32_t width, uint32_t height, DXGI_FORMAT format)
{
    for (uint32_t i = 0; i < d->staging_pool.count; i++) {
        s_staging &s = d->staging_pool.items[i];
        if (s.width == width && s.height == height && s.format == format) {
            ID3D11Resource *resource = s.resource;
            s = d->staging_pool.items[--d->staging_pool.count];
            return resource;
        }
    }
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *texture = 0;
    const HRESULT result = d->device->lpVtbl->CreateTexture2D(d->device, &desc, 0, &texture);
    if (FAILED(result)) {
        note_memory_failure(d, result);
        log_text(d, "d3d11: a %ux%u staging texture could not be made: %s %08x", width, height, hresult_text(result),
                 (uint32_t)result);
        return 0;
    }
    return texture;
}

void staging_put(s_d3d11 *d, ID3D11Resource *resource, uint32_t width, uint32_t height, DXGI_FORMAT format)
{
    if (resource == 0)
        return;
    if (d->staging_pool.count < 16u) {
        if (s_staging *slot = d->staging_pool.push()) {
            slot->resource = resource;
            slot->width = width;
            slot->height = height;
            slot->format = format;
            return;
        }
    }
    resource->lpVtbl->Release(resource);
}

// The rectangle of a color subresource into a readback buffer at `offset`, `pitch` bytes a row (through a staging
// texture whose rows go into the buffer's copy when it is invalidated).
bool rows_to_readback(s_d3d11 *d, s_image *image, UINT index, int32_t x, int32_t y, uint32_t width, uint32_t height,
                      s_buffer *buffer, uint32_t offset, uint32_t pitch)
{
    uint32_t block_width, block_height, block_bytes;
    if (!gpu_format_block_info(image->internal_format, &block_width, &block_height, &block_bytes))
        return false;
    const uint32_t copy_width = align_up(width, block_width), copy_height = align_up(height, block_height);
    const DXGI_FORMAT format = format_of(image->internal_format).resource;
    ID3D11Resource *staging = staging_get(d, copy_width, copy_height, format);
    if (staging == 0)
        return false;
    s_pending_rows *rows = buffer->pending.push();
    if (rows == 0) {
        staging_put(d, staging, copy_width, copy_height, format);
        return false;
    }
    int32_t sx = x, sy = y, dx = 0, dy = 0;
    uint32_t clipped_width = copy_width, clipped_height = copy_height;
    if (clip_copy(image, level_of(image, index), sx, sy, 0, 0, dx, dy, clipped_width, clipped_height)) {
        const D3D11_BOX box = { (UINT)sx, (UINT)sy, 0, (UINT)sx + clipped_width, (UINT)sy + clipped_height, 1 };
        d->context->lpVtbl->CopySubresourceRegion(d->context, staging, 0, (UINT)dx, (UINT)dy, 0, image->resource,
                                                  index, &box);
    }
    rows->staging = staging;
    rows->offset = offset;
    rows->row_bytes = (width + block_width - 1u) / block_width * block_bytes;
    rows->rows = (height + block_height - 1u) / block_height;
    rows->pitch = pitch;
    rows->staging_width = copy_width;
    rows->staging_height = copy_height;
    rows->staging_format = format;
    return true;
}

void copy_buffer(s_d3d11 *d, s_buffer *source, uint32_t source_offset, s_buffer *destination,
                 uint32_t destination_offset, uint32_t size)
{
    if (!recording(d, "gpu_cmd_copy_buffer") || source == 0 || destination == 0 || size == 0)
        return;
    if (source_offset > source->allocated || size > source->allocated - source_offset ||
        destination_offset > destination->allocated || size > destination->allocated - destination_offset) {
        log_text(d, "d3d11: gpu_cmd_copy_buffer of %u bytes (%u -> %u) overruns a buffer", size, source_offset,
                 destination_offset);
        return;
    }
    if (source->memory == k_gpu_memory_readback) {
        // the GPU never reads a readback buffer: what the CPU copy holds
        if (destination->memory == k_gpu_memory_readback) {
            readback_apply(d, source);
            memcpy(destination->mapped + destination_offset, source->mapped + source_offset, size);
        } else {
            const D3D11_BOX box = { destination_offset, 0, 0, destination_offset + size, 1, 1 };
            d->context->lpVtbl->UpdateSubresource(d->context, destination->buffer, 0, &box,
                                                  source->mapped + source_offset, 0, 0);
        }
        return;
    }
    sync_range(d, source, source_offset, source_offset + size);
    if (destination->memory == k_gpu_memory_readback)
        destination->written = 1;
    const D3D11_BOX box = { source_offset, 0, 0, source_offset + size, 1, 1 };
    if (source == destination) {
        // one resource cannot be its own copy's source and destination: through a scratch buffer
        s_buffer *scratch = buffer_make(d, size, k_gpu_buffer_transfer_src, k_gpu_memory_gpu);
        if (scratch == 0)
            return;
        d->context->lpVtbl->CopySubresourceRegion(d->context, scratch->buffer, 0, 0, 0, 0, source->buffer, 0, &box);
        const D3D11_BOX all = { 0, 0, 0, size, 1, 1 };
        d->context->lpVtbl->CopySubresourceRegion(d->context, destination->buffer, 0, destination_offset, 0, 0,
                                                  scratch->buffer, 0, &all);
        buffer_release(d, scratch); // the context keeps it until the copies ran
        return;
    }
    d->context->lpVtbl->CopySubresourceRegion(d->context, destination->buffer, 0, destination_offset, 0, 0,
                                              source->buffer, 0, &box);
}

// The targets of a backend pass bound (the frontend's rendering ended first).
void bind_pass_targets(s_d3d11 *d, ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv)
{
    if (d->rendering)
        end_rendering(d);
    d->context->lpVtbl->OMSetRenderTargets(d->context, rtv != 0 ? 1u : 0u, rtv != 0 ? &rtv : 0, dsv);
    d->targets_bound = 1;
    d->ps_uavs_bound = 2; // unknown
    memset(d->ps_uavs, 0, sizeof(d->ps_uavs));
    if (d->cs_uavs_bound)
        bind_exports(d, true, 0);
    forget_textures(d); // views of the targets were unbound
}

void copy_buffer_to_image(s_d3d11 *d, s_buffer *buffer, uint32_t offset, uint32_t row_length, s_image *image,
                          uint32_t width, uint32_t height)
{
    if (!recording(d, "gpu_cmd_copy_buffer_to_image") || buffer == 0 || image == 0 || width == 0 || height == 0)
        return;
    uint32_t block_width, block_height, block_bytes;
    if (image->aspect != k_aspect_color ||
        !gpu_format_block_info(image->desc.format, &block_width, &block_height, &block_bytes)) {
        log_text(d, "d3d11: gpu_cmd_copy_buffer_to_image into a %s image it cannot copy to",
                 gpu_format_name(image->desc.format));
        return;
    }
    const uint32_t texels = row_length != 0 ? row_length : width;
    const uint32_t pitch = (texels + block_width - 1u) / block_width * block_bytes;
    const uint32_t rows = (height + block_height - 1u) / block_height;
    if (buffer->mapped != 0) {
        // upload / readback memory: its bytes are the CPU copy's
        const uint64_t end = (uint64_t)offset + (uint64_t)pitch * (rows - 1u) +
                             (width + block_width - 1u) / block_width * block_bytes;
        if (end > buffer->allocated) {
            log_text(d, "d3d11: gpu_cmd_copy_buffer_to_image reads past the %u-byte buffer", buffer->allocated);
            return;
        }
        if (buffer->memory == k_gpu_memory_readback)
            readback_apply(d, buffer);
        write_texels(d, image, 0, 0, 0, width, height, 1, buffer->mapped + offset, pitch, pitch * rows,
                     image->desc.width, image->desc.height);
        return;
    }
    // device memory (memexport): Direct3D 11 copies no buffer into a texture; R8G8B8A8 texels are drawn from its raw
    // view into the image's render target
    if (image->internal_format != image->desc.format || block_bytes != 4u || block_width != 1u || image->rtv == 0 ||
        buffer->srv == 0 || (offset & 3u) != 0 || (format_of(image->internal_format).format != DXGI_FORMAT_R8G8B8A8_UNORM &&
                                                    format_of(image->internal_format).format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
        if (report_once(d, k_report_buffer_image))
            log_text(d, "d3d11: a copy from device memory into a %s image (only R8G8B8A8 render targets: skipped)",
                     gpu_format_name(image->desc.format));
        return;
    }
    bind_pass_targets(d, image->rtv, 0);
    s_pass_constants constants = {};
    constants.source_rect[0] = (int32_t)offset;
    constants.source_rect[1] = (int32_t)texels;
    constants.destination_rect[2] = (int32_t)width;
    constants.destination_rect[3] = (int32_t)height;
    const D3D11_RECT rect = { 0, 0, (int32_t)width, (int32_t)height };
    pass_draw(d, k_pass_copy_buffer, 0, 0, 0, buffer->srv, 0, constants, rect);
    unbind_targets(d);
}

void copy_image_to_buffer(s_d3d11 *d, s_image *image, uint32_t level, uint32_t layer, int32_t x, int32_t y,
                          uint32_t width, uint32_t height, s_buffer *buffer, uint32_t offset)
{
    if (!recording(d, "gpu_cmd_copy_image_to_buffer") || image == 0 || buffer == 0 || width == 0 || height == 0)
        return;
    if (buffer->memory != k_gpu_memory_readback) {
        if (report_once(d, k_report_image_buffer))
            log_text(d, "d3d11: a copy from an image into a buffer that is not readback memory (skipped)");
        return;
    }
    if (image->aspect != k_aspect_color || image->decode_bc || image->widen) {
        if (report_once(d, k_report_widen_copy))
            log_text(d, "d3d11: gpu_cmd_copy_image_to_buffer from a %s image it holds as %s (skipped)",
                     gpu_format_name(image->desc.format), gpu_format_name(image->internal_format));
        return;
    }
    uint32_t block_width, block_height, block_bytes;
    if (!gpu_format_block_info(image->internal_format, &block_width, &block_height, &block_bytes))
        return;
    if (d->rendering)
        end_rendering(d); // the image may be the rendering's target
    const uint32_t pitch = (width + block_width - 1u) / block_width * block_bytes;
    rows_to_readback(d, image, subresource(image, level, layer), x, y, width, height, buffer, offset, pitch);
}

void readback(s_d3d11 *d, s_render_target *target)
{
    if (!recording(d, "gpu_cmd_readback") || target == 0)
        return;
    if (d->rendering)
        end_rendering(d);
    s_buffer *buffer = target->readback;
    pending_clear(d, buffer); // an earlier frame's copy never read is replaced
    rows_to_readback(d, target->color, 0, 0, 0, target->width, target->height, buffer, 0, target->row_pitch);
}

// A render target view of one level and layer of an image (the caller releases it).
ID3D11RenderTargetView *transient_rtv(s_d3d11 *d, s_image *image, uint32_t level, uint32_t layer)
{
    D3D11_RENDER_TARGET_VIEW_DESC view = {};
    view.Format = format_of(image->internal_format).format;
    if (image->desc.view_type == k_gpu_view_3d) {
        view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
        view.Texture3D.MipSlice = level;
        view.Texture3D.FirstWSlice = layer;
        view.Texture3D.WSize = 1;
    } else if (image->desc.array_layers > 1) {
        view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray.MipSlice = level;
        view.Texture2DArray.FirstArraySlice = layer;
        view.Texture2DArray.ArraySize = 1;
    } else {
        view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipSlice = level;
    }
    ID3D11RenderTargetView *rtv = 0;
    const HRESULT result = d->device->lpVtbl->CreateRenderTargetView(d->device, image->resource, &view, &rtv);
    if (FAILED(result)) {
        note_memory_failure(d, result);
        return 0;
    }
    return rtv;
}

// Rectangles of a depth / stencil image into another of its format: the whole subresource by CopyResource, others by
// drawing (Direct3D 11 copies depth / stencil only whole): the depth by SV_Depth, the stencil cleared and then set bit
// by bit.
void depth_copy_rects(s_d3d11 *d, s_image *source, s_image *destination, const s_gpu_copy_rect *rects, uint32_t count)
{
    const s_gpu_copy_rect &first = rects[0];
    const bool whole = count == 1 && first.source_x == 0 && first.source_y == 0 && first.destination_x == 0 &&
                       first.destination_y == 0 && first.width == source->desc.width &&
                       first.height == source->desc.height && source->desc.width == destination->desc.width &&
                       source->desc.height == destination->desc.height &&
                       source->desc.mip_levels == destination->desc.mip_levels &&
                       source->desc.array_layers == destination->desc.array_layers;
    if (d->rendering)
        end_rendering(d);
    if (whole) {
        unbind_targets(d);
        d->context->lpVtbl->CopyResource(d->context, destination->resource, source->resource);
        return;
    }
    if (destination->dsv == 0)
        return;
    if (d->copy_depth_state == 0)
        d->copy_depth_state = write_depth_state(d, true, 0);
    bind_pass_targets(d, 0, destination->dsv);
    D3D11_RECT local[16];
    D3D11_RECT *areas = count <= 16u ? local : (D3D11_RECT *)malloc(count * sizeof(D3D11_RECT));
    if (areas == 0) {
        unbind_targets(d);
        return;
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        const s_gpu_copy_rect &r = rects[i];
        if (r.width == 0 || r.height == 0)
            continue;
        s_pass_constants constants = {};
        constants.source_rect[0] = r.source_x;
        constants.source_rect[1] = r.source_y;
        constants.source_rect[2] = (int32_t)r.width;
        constants.source_rect[3] = (int32_t)r.height;
        constants.destination_rect[0] = r.destination_x;
        constants.destination_rect[1] = r.destination_y;
        constants.destination_rect[2] = (int32_t)r.width;
        constants.destination_rect[3] = (int32_t)r.height;
        areas[n] = D3D11_RECT{ r.destination_x, r.destination_y, r.destination_x + (int32_t)r.width,
                               r.destination_y + (int32_t)r.height };
        pass_draw(d, k_pass_copy_depth, 0, d->copy_depth_state, 0, source->raw_view.srv, 0, constants, areas[n]);
        n++;
    }
    if (n != 0 && (source->aspect & destination->aspect & k_aspect_stencil) != 0) {
        // the rectangles' stencil to 0, then each bit set where the source has it
        const s_pass_constants zero = {};
        for (uint32_t i = 0; i < n; i++)
            pass_draw(d, k_pass_clear, clear_blend(d, 0), clear_depth_state(d, 2), 0, 0, 0, zero, areas[i]);
        for (uint32_t bit = 0; bit < 8; bit++) {
            if (d->copy_stencil_states[bit] == 0)
                d->copy_stencil_states[bit] = write_depth_state(d, false, 1u << bit);
            uint32_t a = 0;
            for (uint32_t i = 0; i < count; i++) {
                const s_gpu_copy_rect &r = rects[i];
                if (r.width == 0 || r.height == 0)
                    continue;
                s_pass_constants constants = {};
                constants.source_rect[0] = r.source_x;
                constants.source_rect[1] = r.source_y;
                constants.source_rect[2] = (int32_t)r.width;
                constants.source_rect[3] = (int32_t)r.height;
                constants.destination_rect[0] = r.destination_x;
                constants.destination_rect[1] = r.destination_y;
                constants.destination_rect[2] = (int32_t)r.width;
                constants.destination_rect[3] = (int32_t)r.height;
                constants.options[0] = bit;
                pass_draw(d, k_pass_copy_stencil, 0, d->copy_stencil_states[bit], 0xffu, 0, source->stencil_view.srv,
                          constants, areas[a++]);
            }
        }
    }
    if (areas != local)
        free(areas);
    unbind_targets(d);
}

void copy_image(s_d3d11 *d, s_image *source, int32_t source_x, int32_t source_y, uint32_t width, uint32_t height,
                s_image *destination, uint32_t level, uint32_t layer, int32_t destination_x, int32_t destination_y,
                uint32_t destination_width, uint32_t destination_height)
{
    if (!recording(d, "gpu_cmd_copy_image") || source == 0 || destination == 0 || width == 0 || height == 0)
        return;
    const uint32_t out_width = destination_width != 0 ? destination_width : width;
    const uint32_t out_height = destination_height != 0 ? destination_height : height;
    const bool same_size = out_width == width && out_height == height;
    if (source->aspect != k_aspect_color || destination->aspect != k_aspect_color) {
        if (source->desc.format == destination->desc.format && same_size && level == 0 && layer == 0 &&
            source != destination) {
            const s_gpu_copy_rect rect = { source_x, source_y, destination_x, destination_y, width, height };
            depth_copy_rects(d, source, destination, &rect, 1);
        } else if (report_once(d, k_report_depth_copy)) {
            log_text(d, "d3d11: a scaled or converting depth / stencil blit (skipped)");
        }
        return;
    }
    if (d->rendering)
        end_rendering(d); // either image may be the rendering's target
    if (same_size && source->internal_format == destination->internal_format && source != destination) {
        // an exact copy (a blit of equal sizes and formats)
        int32_t sx = source_x, sy = source_y, dx = destination_x, dy = destination_y;
        uint32_t w = width, h = height;
        const bool volume = destination->desc.view_type == k_gpu_view_3d;
        uint32_t level_depth = level < 32u ? destination->desc.depth >> level : 0u;
        if (level_depth == 0)
            level_depth = 1;
        if ((volume ? layer >= level_depth : layer >= destination->desc.array_layers) ||
            level >= destination->desc.mip_levels || !clip_copy(source, 0, sx, sy, destination, level, dx, dy, w, h))
            return;
        const D3D11_BOX box = { (UINT)sx, (UINT)sy, 0, (UINT)sx + w, (UINT)sy + h, 1 };
        d->context->lpVtbl->CopySubresourceRegion(d->context, destination->resource, subresource(destination, level, layer),
                                                  (UINT)dx, (UINT)dy, volume ? layer : 0u, source->resource, 0, &box);
        return;
    }
    // scaled (nearest) or converted by value: a draw into the destination
    if ((destination->bind & D3D11_BIND_RENDER_TARGET) == 0 || !format_renderable(d, destination->internal_format) ||
        format_is_integer(source->internal_format) || format_is_integer(destination->internal_format) ||
        source == destination) {
        if (report_once(d, k_report_copy_format))
            log_text(d, "d3d11: a blit from %s into %s it cannot draw (skipped)", gpu_format_name(source->desc.format),
                     gpu_format_name(destination->desc.format));
        return;
    }
    ID3D11RenderTargetView *made = 0;
    ID3D11RenderTargetView *rtv = level == 0 && layer == 0 && destination->rtv != 0
                                      ? destination->rtv
                                      : (made = transient_rtv(d, destination, level, layer));
    if (rtv == 0)
        return;
    bind_pass_targets(d, rtv, 0);
    s_pass_constants constants = {};
    constants.source_rect[0] = source_x;
    constants.source_rect[1] = source_y;
    constants.source_rect[2] = (int32_t)width;
    constants.source_rect[3] = (int32_t)height;
    constants.destination_rect[0] = destination_x;
    constants.destination_rect[1] = destination_y;
    constants.destination_rect[2] = (int32_t)out_width;
    constants.destination_rect[3] = (int32_t)out_height;
    const D3D11_RECT rect = { destination_x, destination_y, destination_x + (int32_t)out_width,
                              destination_y + (int32_t)out_height };
    pass_draw(d, k_pass_copy_color, 0, 0, 0, source->raw_view.srv, 0, constants, rect);
    unbind_targets(d);
    release(made);
}

void copy_depth(s_d3d11 *d, s_image *source, int32_t source_x, int32_t source_y, uint32_t width, uint32_t height,
                s_image *destination, int32_t destination_x, int32_t destination_y)
{
    if (!recording(d, "gpu_cmd_copy_depth") || source == 0 || destination == 0 || width == 0 || height == 0)
        return;
    if ((source->aspect & k_aspect_depth) == 0 || source->desc.format != destination->desc.format ||
        source == destination) {
        log_text(d, "d3d11: gpu_cmd_copy_depth needs two depth images of one format (%s, %s)",
                 gpu_format_name(source->desc.format), gpu_format_name(destination->desc.format));
        return;
    }
    const s_gpu_copy_rect rect = { source_x, source_y, destination_x, destination_y, width, height };
    depth_copy_rects(d, source, destination, &rect, 1);
}

void copy_rects(s_d3d11 *d, s_image *source, s_image *destination, const s_gpu_copy_rect *rects, uint32_t count)
{
    if (!recording(d, "gpu_cmd_copy_rects") || source == 0 || destination == 0 || source == destination || count == 0)
        return;
    if (source->desc.format != destination->desc.format || source->internal_format != destination->internal_format) {
        log_text(d, "d3d11: gpu_cmd_copy_rects needs two images of one format (%s as %s, %s as %s)",
                 gpu_format_name(source->desc.format), gpu_format_name(source->internal_format),
                 gpu_format_name(destination->desc.format), gpu_format_name(destination->internal_format));
        return;
    }
    bool any = false;
    for (uint32_t i = 0; i < count && !any; i++)
        any = rects[i].width != 0 && rects[i].height != 0;
    if (!any)
        return;
    if (source->aspect != k_aspect_color) {
        depth_copy_rects(d, source, destination, rects, count);
        return;
    }
    if (d->rendering)
        end_rendering(d);
    for (uint32_t i = 0; i < count; i++) {
        const s_gpu_copy_rect &r = rects[i];
        if (r.width == 0 || r.height == 0)
            continue;
        int32_t sx = r.source_x, sy = r.source_y, dx = r.destination_x, dy = r.destination_y;
        uint32_t w = r.width, h = r.height;
        if (!clip_copy(source, 0, sx, sy, destination, 0, dx, dy, w, h))
            continue;
        const D3D11_BOX box = { (UINT)sx, (UINT)sy, 0, (UINT)sx + w, (UINT)sy + h, 1 };
        d->context->lpVtbl->CopySubresourceRegion(d->context, destination->resource, 0, (UINT)dx, (UINT)dy, 0,
                                                  source->resource, 0, &box);
    }
}

// ---- the compute helper passes (t0, t1, u0; their constants in b7) ----

ID3D11ComputeShader *helper_shader(s_d3d11 *d, uint32_t helper, const char *name)
{
    if (d->helpers[helper] != 0)
        return d->helpers[helper];
    if (d->helper_failed[helper])
        return 0;
    struct s_code {
        const uint8_t *code;
        size_t size;
    };
    static const s_code k_code[k_helper_count] = {
        { k_d3d11_edram_7e3_dxbc, sizeof(k_d3d11_edram_7e3_dxbc) },
        { k_d3d11_pwl_decode_dxbc, sizeof(k_d3d11_pwl_decode_dxbc) },
        { k_d3d11_pwl_encode_dxbc, sizeof(k_d3d11_pwl_encode_dxbc) },
        { k_d3d11_depth_pack_20e4_dxbc, sizeof(k_d3d11_depth_pack_20e4_dxbc) },
        { k_d3d11_depth_pack_unorm24_dxbc, sizeof(k_d3d11_depth_pack_unorm24_dxbc) },
        { k_d3d11_display_gamma_dxbc, sizeof(k_d3d11_display_gamma_dxbc) },
        { k_d3d11_resolve_scale_dxbc, sizeof(k_d3d11_resolve_scale_dxbc) },
        { k_d3d11_resolve_downscale_dxbc, sizeof(k_d3d11_resolve_downscale_dxbc) },
    };
    const HRESULT result = d->device->lpVtbl->CreateComputeShader(d->device, k_code[helper].code, k_code[helper].size, 0,
                                                                  &d->helpers[helper]);
    if (FAILED(result)) {
        log_text(d, "d3d11: the %s shader could not be made: %s %08x", name, hresult_text(result), (uint32_t)result);
        d->helpers[helper] = 0;
        d->helper_failed[helper] = 1;
    }
    return d->helpers[helper];
}

// One helper dispatch: 8x8 groups over width x height of the destination's storage view; `constants` (size bytes) its
// cbuffer.
bool helper_pass(s_d3d11 *d, uint32_t helper, const char *name, ID3D11ShaderResourceView *t0,
                 ID3D11ShaderResourceView *t1, s_image *destination, const void *constants, uint32_t size,
                 uint32_t width, uint32_t height)
{
    if (!recording(d, name) || destination == 0)
        return false;
    if (destination->uav == 0) {
        log_text(d, "d3d11: %s into an image without storage use", name);
        return false;
    }
    ID3D11ComputeShader *shader = helper_shader(d, helper, name);
    if (shader == 0)
        return false;
    if (d->rendering)
        end_rendering(d);
    else
        unbind_targets(d);
    if (constants != 0 && size != 0)
        write_dynamic(d, d->pass_buffer, constants, size, size);
    ID3D11DeviceContext *c = d->context;
    stage_set_shader(d, k_stage_cs, shader);
    if (d->cs_uavs_bound)
        bind_exports(d, true, 0);
    ID3D11ShaderResourceView *srvs[2] = { t0, t1 };
    c->lpVtbl->CSSetShaderResources(c, 0, 2, srvs);
    c->lpVtbl->CSSetUnorderedAccessViews(c, 0, 1, &destination->uav, 0);
    c->lpVtbl->Dispatch(c, (width + 7u) / 8u, (height + 7u) / 8u, 1);
    ID3D11UnorderedAccessView *no_uav = 0;
    ID3D11ShaderResourceView *no_srvs[2] = {};
    c->lpVtbl->CSSetUnorderedAccessViews(c, 0, 1, &no_uav, 0);
    c->lpVtbl->CSSetShaderResources(c, 0, 2, no_srvs);
    forget_textures(d); // binding the destination for writing unbound its views
    return true;
}

// The resolve exponent bias pass takes these float formats.
bool scale_format(uint32_t format)
{
    return format == k_gpu_format_r16g16b16a16_sfloat || format == k_gpu_format_r16g16_sfloat ||
           format == k_gpu_format_r32g32_sfloat || format == k_gpu_format_r32g32b32a32_sfloat;
}

// The bytes of a constant range a helper reads, from the buffer's CPU copy (upload memory); NULL when it has none.
const void *helper_constants(s_d3d11 *d, s_buffer *buffer, uint32_t offset, uint32_t size, const char *name)
{
    if (buffer == 0 || buffer->mapped == 0 || offset > buffer->allocated || size > buffer->allocated - offset) {
        log_text(d, "d3d11: %s's constants are not in upload memory", name);
        return 0;
    }
    return buffer->mapped + offset;
}

// ---- occlusion queries ----

// The open record takes a query for the current rendering (begin_rendering, occlusion_begin).
void occlusion_resume(s_d3d11 *d)
{
    s_frame &frame = d->frames[d->frame_index];
    if (d->occlusion_active == 0 || d->occlusion_running != 0 || frame.records == 0)
        return;
    s_occlusion_record &record = frame.records[d->occlusion_active - 1u];
    if (record.query_count >= k_occlusion_record_queries)
        return; // the rest of its draws go uncounted
    if (frame.occlusion_used >= frame.occlusion_queries.count) {
        if (frame.occlusion_queries.count >= k_occlusion_records * 2u)
            return;
        D3D11_QUERY_DESC desc = { D3D11_QUERY_OCCLUSION, 0 };
        ID3D11Query *query = 0;
        if (FAILED(d->device->lpVtbl->CreateQuery(d->device, &desc, &query)))
            return;
        ID3D11Query **slot = frame.occlusion_queries.push();
        if (slot == 0) {
            release(query);
            return;
        }
        *slot = query;
    }
    const uint32_t index = frame.occlusion_used++;
    record.queries[record.query_count++] = index;
    d->context->lpVtbl->Begin(d->context, frame.occlusion_queries.items[index]);
    d->occlusion_running = index + 1u;
}

void occlusion_suspend(s_d3d11 *d)
{
    if (d->occlusion_running == 0)
        return;
    d->context->lpVtbl->End(d->context, d->frames[d->frame_index].occlusion_queries.items[d->occlusion_running - 1u]);
    d->occlusion_running = 0;
}

int occlusion_begin(s_d3d11 *d, uint32_t *out_serial, uint32_t *out_record)
{
    s_frame &frame = d->frames[d->frame_index];
    if (!recording(d, "gpu_occlusion_begin") || frame.records == 0 || frame.occlusion_records >= k_occlusion_records)
        return 0;
    occlusion_suspend(d); // the open record ends
    const uint32_t index = frame.occlusion_records++;
    frame.records[index].query_count = 0;
    d->occlusion_active = index + 1u;
    if (d->rendering)
        occlusion_resume(d);
    *out_serial = frame.serial;
    *out_record = index;
    return 1;
}

void occlusion_end(s_d3d11 *d)
{
    if (d->occlusion_active == 0)
        return;
    occlusion_suspend(d);
    d->occlusion_active = 0;
}

int occlusion_result(s_d3d11 *d, uint32_t serial, uint32_t record, uint64_t *out_samples)
{
    *out_samples = 0;
    for (uint32_t i = 0; i < d->frame_count; i++) {
        s_frame &frame = d->frames[i];
        if (frame.results_serial == serial && frame.serial != serial)
            return record < frame.result_count ? (*out_samples = frame.results[record], 1) : 1;
        if (frame.serial != serial)
            continue;
        if ((d->recording && i == d->frame_index) || !frame.submitted)
            return 0; // still being recorded
        uint32_t done = 0;
        if (d->context->lpVtbl->GetData(d->context, frame.done, &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH) !=
            S_OK)
            return 0; // submitted, not finished
        if (record < frame.occlusion_records) {
            uint64_t total = 0;
            const s_occlusion_record &r = frame.records[record];
            for (uint32_t q = 0; q < r.query_count; q++) {
                uint64_t samples = 0;
                if (d->context->lpVtbl->GetData(d->context, frame.occlusion_queries.items[r.queries[q]], &samples,
                                                sizeof(samples), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
                    total += samples;
            }
            *out_samples = total;
        }
        return 1;
    }
    return 1; // older than every frame slot: nothing to report
}

// ---- presentation ----

const DXGI_FORMAT k_back_buffer_format = DXGI_FORMAT_B8G8R8A8_UNORM;

void swapchain_destroy(s_d3d11 *d)
{
    if (d->swapchain == 0)
        return;
    unbind_targets(d);
    release(d->back_buffer);
    release(d->swapchain);
    d->swapchain_width = d->swapchain_height = 0;
    d->present_pending = 0;
}

void surface_destroy(s_d3d11 *d)
{
    swapchain_destroy(d);
    d->window = 0;
}

gpu_result surface_create(s_d3d11 *d, uint32_t window_system, uintptr_t window)
{
    if (window_system != k_gpu_window_system_win32 || window == 0) {
        log_text(d, "d3d11: presents to Win32 windows only (window system %u)", window_system);
        return k_gpu_unsupported;
    }
    surface_destroy(d);
    d->window = (HWND)window;
    // the port's window handles fullscreen itself (borderless): no DXGI Alt+Enter mode switch
    d->factory->lpVtbl->MakeWindowAssociation(d->factory, d->window, DXGI_MWA_NO_ALT_ENTER);
    return k_gpu_ok;
}

// The window's client area; false when it is not known (or empty: minimized).
bool client_size(s_d3d11 *d, uint32_t *out_width, uint32_t *out_height)
{
    RECT32 rect = {};
    if (d->window == 0 || d->get_client_rect == 0 || !d->get_client_rect(d->window, &rect))
        return false;
    if (rect.right <= rect.left || rect.bottom <= rect.top)
        return false;
    *out_width = (uint32_t)(rect.right - rect.left);
    *out_height = (uint32_t)(rect.bottom - rect.top);
    return true;
}

bool back_buffer_view(s_d3d11 *d)
{
    ID3D11Texture2D *texture = 0;
    HRESULT result = d->swapchain->lpVtbl->GetBuffer(d->swapchain, 0, IID_ID3D11Texture2D, (void **)&texture);
    if (SUCCEEDED(result)) {
        result = d->device->lpVtbl->CreateRenderTargetView(d->device, texture, 0, &d->back_buffer);
        release(texture);
    }
    if (FAILED(result)) {
        log_text(d, "d3d11: the back buffer's view could not be made: %s %08x", hresult_text(result), (uint32_t)result);
        d->back_buffer = 0;
        return false;
    }
    return true;
}

gpu_result swapchain_create(s_d3d11 *d, uint32_t width, uint32_t height, uint32_t vsync)
{
    if (d->window == 0) {
        log_text(d, "d3d11: gpu_swapchain_create without a surface");
        return k_gpu_surface_lost;
    }
    // the window's size (the swapchain follows it: swapchain_acquire reports a change), else the one asked for
    client_size(d, &width, &height);
    if (width == 0 || height == 0)
        width = height = 8;
    d->vsync = vsync;
    unbind_targets(d);
    release(d->back_buffer);
    HRESULT result;
    const char *model = "";
    if (d->swapchain != 0) {
        d->context->lpVtbl->Flush(d->context);
        result = d->swapchain->lpVtbl->ResizeBuffers(d->swapchain, 0, width, height, k_back_buffer_format,
                                                     d->swapchain_flags);
    } else {
        result = E_FAIL_HRESULT;
        // flip model (Windows 8 / 10: no copy into the desktop), else the blit model of older Windows
        if (d->factory2 != 0) {
            const UINT effects[2] = { DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL };
            for (uint32_t e = 0; e < 2 && FAILED(result); e++) {
                DXGI_SWAP_CHAIN_DESC1 desc = {};
                desc.Width = width;
                desc.Height = height;
                desc.Format = k_back_buffer_format;
                desc.SampleDesc.Count = 1;
                desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                desc.BufferCount = 2;
                desc.Scaling = DXGI_SCALING_STRETCH;
                desc.SwapEffect = effects[e];
                desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
                desc.Flags = d->tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
                result = d->factory2->lpVtbl->CreateSwapChainForHwnd(d->factory2, (IUnknown *)d->device, d->window,
                                                                     &desc, 0, 0, &d->swapchain);
                if (SUCCEEDED(result)) {
                    d->swapchain_flags = desc.Flags;
                    d->flip_model = 1;
                    model = e == 0 ? "flip discard" : "flip sequential";
                } else {
                    d->swapchain = 0;
                }
            }
        }
        if (FAILED(result)) {
            DXGI_SWAP_CHAIN_DESC desc = {};
            desc.BufferDesc.Width = width;
            desc.BufferDesc.Height = height;
            desc.BufferDesc.Format = k_back_buffer_format;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = 1;
            desc.OutputWindow = d->window;
            desc.Windowed = 1;
            desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            result = d->factory->lpVtbl->CreateSwapChain(d->factory, (IUnknown *)d->device, &desc, &d->swapchain);
            if (SUCCEEDED(result)) {
                d->swapchain_flags = 0;
                d->flip_model = 0;
                model = "blit";
            } else {
                d->swapchain = 0;
            }
        }
        if (SUCCEEDED(result)) {
            // the association again: a swapchain made by the factory sets its own
            d->factory->lpVtbl->MakeWindowAssociation(d->factory, d->window, DXGI_MWA_NO_ALT_ENTER);
            log_text(d, "d3d11: swapchain %ux%u, %s model%s", width, height, model,
                     (d->swapchain_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0 ? ", tearing" : "");
        }
    }
    if (FAILED(result)) {
        log_text(d, "d3d11: the swapchain (%ux%u) could not be made: %s %08x", width, height, hresult_text(result),
                 (uint32_t)result);
        if (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET)
            report_device_removed(d, "making the swapchain");
        release(d->swapchain);
        return result_of(result);
    }
    if (!back_buffer_view(d))
        return k_gpu_error;
    d->swapchain_width = width;
    d->swapchain_height = height;
    return k_gpu_ok;
}

gpu_result swapchain_acquire(s_d3d11 *d, uint32_t *out_image_index)
{
    if (!d->recording || d->swapchain == 0 || d->back_buffer == 0) {
        log_text(d, "d3d11: gpu_swapchain_acquire needs a swapchain and a frame being recorded");
        return k_gpu_error;
    }
    s_frame &frame = d->frames[d->frame_index];
    if (!frame.acquired) {
        // a resized window: the swapchain again (a minimized one keeps it)
        uint32_t width, height;
        if (client_size(d, &width, &height) && (width != d->swapchain_width || height != d->swapchain_height))
            return k_gpu_out_of_date;
        frame.acquired = 1;
    }
    if (out_image_index != 0)
        *out_image_index = 0; // Direct3D 11's buffer 0 is always the one drawn into
    return k_gpu_ok;
}

void blit_to_swapchain(s_d3d11 *d, s_render_target *target)
{
    if (!recording(d, "gpu_cmd_blit_to_swapchain") || target == 0)
        return;
    if (!d->frames[d->frame_index].acquired || d->back_buffer == 0) {
        log_text(d, "d3d11: gpu_cmd_blit_to_swapchain before gpu_swapchain_acquire");
        return;
    }
    const uint32_t sw = d->swapchain_width, sh = d->swapchain_height;
    const uint32_t tw = target->width != 0 ? target->width : 1u, th = target->height != 0 ? target->height : 1u;
    // the display's aspect ratio kept in a resized window (as the other backends): 1:1 when the window matches the
    // target, else centred 16:9 (a 9:5 target, Halo 3's 1152x640) or the target's own aspect with black bars
    uint32_t dst_x = 0, dst_y = 0, dst_w = sw, dst_h = sh;
    if (sw != tw || sh != th) {
        const uint64_t aspect_num = ((uint64_t)tw * 5u == (uint64_t)th * 9u) ? 16u : (uint64_t)tw;
        const uint64_t aspect_den = ((uint64_t)tw * 5u == (uint64_t)th * 9u) ? 9u : (uint64_t)th;
        if ((uint64_t)sw * aspect_den > (uint64_t)sh * aspect_num) {
            dst_h = sh;
            dst_w = (uint32_t)(((uint64_t)sh * aspect_num + aspect_den / 2u) / aspect_den);
            dst_w = dst_w == 0 ? 1u : dst_w > sw ? sw : dst_w;
            dst_x = (sw - dst_w) / 2u;
        } else if ((uint64_t)sw * aspect_den < (uint64_t)sh * aspect_num) {
            dst_w = sw;
            dst_h = (uint32_t)(((uint64_t)sw * aspect_den + aspect_num / 2u) / aspect_num);
            dst_h = dst_h == 0 ? 1u : dst_h > sh ? sh : dst_h;
            dst_y = (sh - dst_h) / 2u;
        }
    }
    bind_pass_targets(d, d->back_buffer, 0);
    if (dst_w < sw || dst_h < sh) {
        static const float k_black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        d->context->lpVtbl->ClearRenderTargetView(d->context, d->back_buffer, k_black);
    }
    s_pass_constants constants = {};
    constants.source_rect[2] = (int32_t)tw;
    constants.source_rect[3] = (int32_t)th;
    constants.destination_rect[0] = (int32_t)dst_x;
    constants.destination_rect[1] = (int32_t)dst_y;
    constants.destination_rect[2] = (int32_t)dst_w;
    constants.destination_rect[3] = (int32_t)dst_h;
    const D3D11_RECT rect = { (int32_t)dst_x, (int32_t)dst_y, (int32_t)(dst_x + dst_w), (int32_t)(dst_y + dst_h) };
    pass_draw(d, k_pass_copy_present, 0, 0, 0, target->color->raw_view.srv, 0, constants, rect);
    unbind_targets(d);
}

gpu_result swapchain_present(s_d3d11 *d)
{
    if (!d->present_pending || d->swapchain == 0) {
        log_text(d, "d3d11: gpu_swapchain_present without an acquired image in the last frame");
        return k_gpu_error;
    }
    d->present_pending = 0;
    const UINT flags = !d->vsync && (d->swapchain_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0
                           ? (UINT)DXGI_PRESENT_ALLOW_TEARING
                           : 0u;
    const HRESULT result = d->swapchain->lpVtbl->Present(d->swapchain, d->vsync ? 1u : 0u, flags);
    if (result == DXGI_STATUS_OCCLUDED)
        return k_gpu_ok;
    if (FAILED(result)) {
        log_text(d, "d3d11: present failed: %s %08x", hresult_text(result), (uint32_t)result);
        if (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET)
            report_device_removed(d, "presenting");
        return result_of(result);
    }
    return k_gpu_ok;
}

// ---- the operations (gpu_backend.h) ----

s_buffer *buffer_of(s_gpu_buffer *buffer) { return (s_buffer *)buffer; }
const s_buffer *buffer_of(const s_gpu_buffer *buffer) { return (const s_buffer *)buffer; }
s_image *image_of(s_gpu_image *image) { return (s_image *)image; }
const s_image *image_of(const s_gpu_image *image) { return (const s_image *)image; }
s_render_target *target_of(s_gpu_render_target *target) { return (s_render_target *)target; }
const s_render_target *target_of(const s_gpu_render_target *target) { return (const s_render_target *)target; }
const s_pipeline *pipeline_of(const s_gpu_pipeline *pipeline) { return (const s_pipeline *)pipeline; }

void backend_destroy(s_d3d11 *d);

gpu_result wait_idle(s_d3d11 *d)
{
    D3D11_QUERY_DESC desc = { D3D11_QUERY_EVENT, 0 };
    ID3D11Query *query = 0;
    if (FAILED(d->device->lpVtbl->CreateQuery(d->device, &desc, &query)))
        return k_gpu_error;
    d->context->lpVtbl->End(d->context, query);
    d->context->lpVtbl->Flush(d->context);
    const bool done = wait_query(d, query);
    release(query);
    return done ? k_gpu_ok : k_gpu_device_lost;
}

void op_destroy(s_gpu_backend *gpu) { backend_destroy(self_of(gpu)); }
gpu_result op_wait_idle(s_gpu_backend *gpu) { return wait_idle(self_of(gpu)); }

// No pipeline cache: the driver keeps its own of compiled shaders.
gpu_result op_get_pipeline_cache(s_gpu_backend *, void *, size_t *size)
{
    *size = 0;
    return k_gpu_ok;
}

uint32_t op_pipelines_created(const s_gpu_backend *gpu) { return self_of(gpu)->pipelines_created; }
uint32_t op_frame_index(const s_gpu_backend *gpu) { return self_of(gpu)->frame_index; }
uint32_t op_view_epoch(const s_gpu_backend *gpu) { return self_of(gpu)->view_epoch; }
void op_get_stats(const s_gpu_backend *gpu, s_gpu_stats *out)
{
    const s_d3d11 *d = self_of(gpu);
    *out = d->stats;
    out->memory_failures = __atomic_load_n(&d->memory_failures, __ATOMIC_RELAXED);
}

int op_rendering(const s_gpu_backend *gpu, uint32_t *out_width, uint32_t *out_height)
{
    const s_d3d11 *d = self_of(gpu);
    if (out_width != 0)
        *out_width = d->rendering_width;
    if (out_height != 0)
        *out_height = d->rendering_height;
    return d->rendering != 0;
}

int op_occlusion_active(const s_gpu_backend *gpu) { return self_of(gpu)->occlusion_active != 0; }

void op_set_checkpoint_describe(s_gpu_backend *gpu, gpu_checkpoint_describe_function describe, void *context)
{
    s_d3d11 *d = self_of(gpu);
    d->describe = describe;
    d->describe_context = context;
}

uint32_t op_format_storage(s_gpu_backend *gpu, uint32_t format)
{
    return format_has_support(self_of(gpu), format, D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) ? 1u : 0u;
}

uint32_t op_format_blendable_filterable(s_gpu_backend *gpu, uint32_t format)
{
    return format_has_support(self_of(gpu), format, D3D11_FORMAT_SUPPORT_BLENDABLE | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)
               ? 1u : 0u;
}

// buffers

s_gpu_buffer *op_buffer_create(s_gpu_backend *gpu, uint32_t size, uint32_t usage, uint32_t memory_usage)
{
    if (memory_usage > k_gpu_memory_readback)
        return 0;
    return (s_gpu_buffer *)buffer_make(self_of(gpu), size, usage, memory_usage);
}

void op_buffer_destroy(s_gpu_backend *gpu, s_gpu_buffer *buffer) { buffer_release(self_of(gpu), buffer_of(buffer)); }

void op_buffer_retire(s_gpu_backend *gpu, s_gpu_buffer *buffer)
{
    if (buffer != 0)
        retire(self_of(gpu), k_retired_buffer, buffer_of(buffer));
}

void *op_buffer_mapped(const s_gpu_backend *, const s_gpu_buffer *buffer) { return buffer_of(buffer)->mapped; }

// A readback buffer's copy brought up to date with what the GPU wrote (its frame was waited for).
void op_buffer_invalidate(s_gpu_backend *gpu, s_gpu_buffer *buffer)
{
    if (buffer != 0)
        readback_apply(self_of(gpu), buffer_of(buffer));
}

gpu_result op_buffer_download(s_gpu_backend *gpu, s_gpu_buffer *handle, uint32_t offset, void *data, uint32_t size)
{
    s_d3d11 *d = self_of(gpu);
    s_buffer *buffer = buffer_of(handle);
    if (offset > buffer->size || size > buffer->size - offset) {
        log_text(d, "d3d11: buffer download of %u bytes at %u overruns the %u-byte buffer", size, offset, buffer->size);
        return k_gpu_error;
    }
    if (size == 0)
        return k_gpu_ok;
    if (buffer->mapped != 0) {
        readback_apply(d, buffer);
        memcpy(data, buffer->mapped + offset, size);
        return k_gpu_ok;
    }
    s_buffer *staging = buffer_make(d, size, k_gpu_buffer_transfer_dst, k_gpu_memory_readback);
    if (staging == 0)
        return k_gpu_out_of_memory;
    const D3D11_BOX box = { offset, 0, 0, offset + size, 1, 1 };
    d->context->lpVtbl->CopySubresourceRegion(d->context, staging->buffer, 0, 0, 0, 0, buffer->buffer, 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    const HRESULT result = d->context->lpVtbl->Map(d->context, staging->buffer, 0, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(result)) {
        memcpy(data, mapped.pData, size);
        d->context->lpVtbl->Unmap(d->context, staging->buffer, 0);
    }
    d->stats.immediate_submits++;
    buffer_release(d, staging);
    return result_of(result);
}

gpu_result op_buffer_upload(s_gpu_backend *gpu, s_gpu_buffer *handle, uint32_t offset, const void *data, uint32_t size)
{
    s_d3d11 *d = self_of(gpu);
    s_buffer *buffer = buffer_of(handle);
    if (offset > buffer->size || size > buffer->size - offset) {
        log_text(d, "d3d11: buffer upload of %u bytes at %u overruns the %u-byte buffer", size, offset, buffer->size);
        return k_gpu_error;
    }
    if (size == 0)
        return k_gpu_ok;
    if (buffer->memory == k_gpu_memory_upload) {
        memcpy(buffer->mapped + offset, data, size);
        buffer->sync_count = 0; // sent again when read
        return k_gpu_ok;
    }
    if (buffer->memory != k_gpu_memory_gpu) {
        log_text(d, "d3d11: buffer upload into a readback buffer");
        return k_gpu_error;
    }
    // in order with the commands (the immediate context copies the bytes now)
    const D3D11_BOX box = { offset, 0, 0, offset + size, 1, 1 };
    d->context->lpVtbl->UpdateSubresource(d->context, buffer->buffer, 0, &box, data, 0, 0);
    return k_gpu_ok;
}

void op_buffer_device_address(const s_gpu_backend *, const s_gpu_buffer *, uint32_t *out_lo, uint32_t *out_hi)
{
    *out_lo = *out_hi = 0; // caps.buffer_device_address = 0: views instead
}

// images, samplers

s_gpu_image *op_image_create(s_gpu_backend *gpu, const s_gpu_image_desc *desc)
{
    return (s_gpu_image *)image_make(self_of(gpu), desc);
}

void op_image_destroy(s_gpu_backend *gpu, s_gpu_image *image)
{
    if (image == 0)
        return;
    s_d3d11 *d = self_of(gpu);
    d->view_epoch++;
    image_release(d, image_of(image));
}

void op_image_retire(s_gpu_backend *gpu, s_gpu_image *image)
{
    if (image == 0)
        return;
    s_d3d11 *d = self_of(gpu);
    d->view_epoch++; // texture groups holding its views must not be bound again (gpu_bind_groups_reset_cached)
    retire(d, k_retired_image, image_of(image));
}

void op_image_get_desc(const s_gpu_backend *, const s_gpu_image *image, s_gpu_image_desc *out)
{
    *out = image_of(image)->desc;
}

gpu_view op_image_view(const s_gpu_backend *, const s_gpu_image *image)
{
    if (image == 0)
        return GPU_NULL_HANDLE;
    return handle_of(&image_of(image)->view);
}

gpu_view op_image_sampled_view(const s_gpu_backend *, const s_gpu_image *handle)
{
    if (handle == 0)
        return GPU_NULL_HANDLE;
    const s_image *image = image_of(handle);
    return handle_of(image->sampled_view.srv != 0 ? &image->sampled_view : &image->view);
}

gpu_view op_image_array_view(s_gpu_backend *gpu, s_gpu_image *handle)
{
    s_d3d11 *d = self_of(gpu);
    s_image *image = image_of(handle);
    if (image == 0)
        return GPU_NULL_HANDLE;
    if (image->desc.view_type == k_gpu_view_2d_array)
        return op_image_sampled_view(gpu, handle);
    if (image->desc.view_type != k_gpu_view_2d)
        return GPU_NULL_HANDLE;
    if (image->array_view.srv == 0) {
        const s_format &format = format_of(image->internal_format);
        const bool depth = (image->aspect & k_aspect_depth) != 0;
        if (!make_view(d, image, &image->array_view, k_gpu_view_2d_array, depth ? format.depth : format.format,
                       depth ? 0x03030303u : swizzle_code(format, image->desc.swizzle)))
            return GPU_NULL_HANDLE;
    }
    return handle_of(&image->array_view);
}

// Another swizzle of an image's view: its SRV shared, the shaders given the other swizzle (up to 8 an image).
gpu_view op_image_swizzled_view(s_gpu_backend *gpu, s_gpu_image *handle, uint32_t swizzle)
{
    s_d3d11 *d = self_of(gpu);
    s_image *image = image_of(handle);
    if (image == 0 || image->aspect != k_aspect_color || image->view.srv == 0)
        return GPU_NULL_HANDLE;
    if (swizzle == image->desc.swizzle)
        return handle_of(&image->view);
    const uint32_t code = swizzle_code(format_of(image->internal_format), swizzle);
    for (uint32_t i = 0; i < image->swizzled_count; i++)
        if (image->swizzled[i].swizzle == code)
            return handle_of(&image->swizzled[i]);
    if (image->swizzled_count >= sizeof(image->swizzled) / sizeof(image->swizzled[0])) {
        log_text(d, "d3d11: gpu_image_swizzled_view: more than 8 swizzles of an image");
        return GPU_NULL_HANDLE;
    }
    s_view &view = image->swizzled[image->swizzled_count++];
    view.image = image;
    view.srv = image->view.srv;
    view.srv->lpVtbl->AddRef(view.srv);
    view.swizzle = code;
    return handle_of(&view);
}

gpu_result op_image_upload(s_gpu_backend *gpu, s_gpu_image *image, const s_gpu_image_region *regions,
                           uint32_t region_count, const void *data, uint32_t size)
{
    if (image == 0 || regions == 0 || region_count == 0)
        return k_gpu_error;
    return image_upload(self_of(gpu), image_of(image), regions, region_count, data, size);
}

gpu_sampler op_sampler_create(s_gpu_backend *gpu, const s_gpu_sampler_desc *desc)
{
    s_d3d11 *d = self_of(gpu);
    s_sampler *sampler = (s_sampler *)calloc(1, sizeof(s_sampler));
    if (sampler == 0)
        return GPU_NULL_HANDLE;
    sampler->state = sampler_make(d, desc);
    if (sampler->state == 0) {
        free(sampler);
        return GPU_NULL_HANDLE;
    }
    return handle_of(sampler);
}

void op_sampler_destroy(s_gpu_backend *gpu, gpu_sampler handle)
{
    s_sampler *sampler = pointer_of<s_sampler>(handle);
    if (sampler == 0)
        return;
    s_d3d11 *d = self_of(gpu);
    d->view_epoch++;
    retire(d, k_retired_sampler, sampler); // groups of this frame may still name it
}

// shader pack modules and pipelines

gpu_shader op_pack_shader_module(s_gpu_backend *gpu, s_shader_pack *, uint32_t, const char **out_entry_point)
{
    s_d3d11 *d = self_of(gpu);
    if (out_entry_point != 0)
        *out_entry_point = 0;
    if (report_once(d, k_report_v2))
        log_text(d, "d3d11: version 2 shader pack modules are SPIR-V (the Direct3D 11 renderer takes the DXBC pack)");
    return GPU_NULL_HANDLE;
}

gpu_shader op_pack_xenos_module(s_gpu_backend *gpu, s_shader_pack *pack, uint32_t module_index)
{
    s_d3d11 *d = self_of(gpu);
    if (shader_pack_module_format(pack) != SHADER_PACK_MODULE_FORMAT_DXBC) {
        if (report_once(d, k_report_v2))
            log_text(d, "d3d11: the shader pack's modules are not DXBC (halo3_shaders_dxbc.pack: shaderpack --dxbc)");
        return GPU_NULL_HANDLE;
    }
    const uint32_t count = shader_pack_module_count(pack);
    if (module_index >= count)
        return GPU_NULL_HANDLE;
    while (d->modules.count < count)
        if (d->modules.push() == 0)
            return GPU_NULL_HANDLE;
    s_shader *&shader = d->modules.items[module_index];
    if (shader == 0) {
        size_t size = 0;
        const uint32_t *code = shader_pack_module_code(pack, module_index, &size);
        if (code == 0 || size == 0) {
            log_text(d, "d3d11: shader pack module %u did not load: %s", module_index, shader_pack_last_error());
            return GPU_NULL_HANDLE;
        }
        shader = shader_wrap(d, code, size);
        if (shader == 0)
            log_text(d, "d3d11: shader pack module %u is not a shader model 5.0 container", module_index);
    }
    return handle_of(shader);
}

void shader_free(s_shader *shader)
{
    if (shader == 0)
        return;
    release(shader->object);
    free(shader);
}

void op_pack_release(s_gpu_backend *gpu)
{
    s_d3d11 *d = self_of(gpu);
    for (uint32_t i = 0; i < d->modules.count; i++)
        shader_free(d->modules.items[i]);
    d->modules.release();
    forget_bindings(d);
}

s_gpu_pipeline *op_pack_graphics_pipeline(s_gpu_backend *gpu, s_shader_pack *pack, uint32_t, uint32_t,
                                          const s_xenos_vertex_declaration *, const s_gpu_graphics_state *)
{
    op_pack_shader_module(gpu, pack, 0, 0);
    return 0;
}

s_gpu_pipeline *op_pack_compute_pipeline(s_gpu_backend *gpu, s_shader_pack *pack, uint32_t)
{
    op_pack_shader_module(gpu, pack, 0, 0);
    return 0;
}

// The universal Xenos layout: bind group 0 the six constant blocks (b0-b5), bind group 1 the textures and samplers
// (each module's reflection says which of them it reads into its own slots).
int op_xenos_layout(s_gpu_backend *gpu, s_shader_pack *pack, s_gpu_xenos_layout *out)
{
    s_d3d11 *d = self_of(gpu);
    if (pack != 0 && shader_pack_module_format(pack) != SHADER_PACK_MODULE_FORMAT_DXBC) {
        log_text(d, "d3d11: the shader pack's modules are not DXBC (halo3_shaders_dxbc.pack: shaderpack --dxbc)");
        return 0;
    }
    d->xenos_layout.kind = k_layout_xenos;
    d->bind_layouts[k_bind_constants].kind = k_bind_constants;
    d->bind_layouts[k_bind_textures].kind = k_bind_textures;
    out->layout = handle_of(&d->xenos_layout);
    out->constants = handle_of(&d->bind_layouts[k_bind_constants]);
    out->textures = handle_of(&d->bind_layouts[k_bind_textures]);
    return 1;
}

s_gpu_pipeline *op_graphics_pipeline_create_stages(s_gpu_backend *gpu, const s_gpu_shader_stage *stages,
                                                   uint32_t stage_count, gpu_pipeline_layout,
                                                   const s_gpu_graphics_state *state, uint32_t patch_control_points)
{
    if (stages == 0 || state == 0)
        return 0;
    return (s_gpu_pipeline *)graphics_pipeline(self_of(gpu), stages, stage_count, *state, patch_control_points);
}

gpu_pipeline_handle op_compute_pipeline_create_handle(s_gpu_backend *gpu, gpu_shader module, const char *,
                                                      gpu_pipeline_layout)
{
    s_d3d11 *d = self_of(gpu);
    s_shader *shader = pointer_of<s_shader>(module);
    if (shader == 0 || shader->kind != k_kind_compute || shader_object(d, shader) == 0)
        return GPU_NULL_HANDLE;
    s_pipeline *pipeline = (s_pipeline *)calloc(1, sizeof(s_pipeline));
    if (pipeline == 0)
        return GPU_NULL_HANDLE;
    pipeline->bind_point = k_gpu_bind_compute;
    pipeline->stages[k_kind_compute] = shader;
    __atomic_fetch_add(&d->pipelines_created, 1u, __ATOMIC_RELAXED);
    return handle_of(pipeline);
}

s_gpu_pipeline *op_pipeline_adopt(s_gpu_backend *, gpu_pipeline_handle handle, gpu_pipeline_layout, uint32_t bind_point)
{
    s_pipeline *pipeline = pointer_of<s_pipeline>(handle);
    if (pipeline == 0)
        return 0;
    pipeline->bind_point = bind_point;
    return (s_gpu_pipeline *)pipeline;
}

void op_pipeline_destroy(s_gpu_backend *gpu, s_gpu_pipeline *handle)
{
    s_pipeline *pipeline = (s_pipeline *)handle;
    if (pipeline == 0)
        return;
    s_d3d11 *d = self_of(gpu);
    for (s_bind_state &b : d->bind)
        if (b.pipeline == pipeline)
            b.pipeline = 0;
    pipeline_free(pipeline);
}

gpu_bind_layout op_pipeline_bind_layout(const s_gpu_backend *gpu, const s_gpu_pipeline *pipeline, uint32_t set)
{
    const s_d3d11 *d = self_of(gpu);
    if (pipeline == 0 || set > XE_SET_TEXTURES)
        return GPU_NULL_HANDLE;
    return handle_of(&d->bind_layouts[set]);
}

uint32_t op_pipeline_vertex_streams(const s_gpu_backend *, const s_gpu_pipeline *) { return 0; }

// Pipeline library parts: Direct3D 11 has none (caps.pipeline_library = 0), so the frontend never asks for them.
gpu_pipeline_handle library_unsupported(s_d3d11 *d)
{
    if (report_once(d, k_report_library))
        log_text(d, "d3d11: pipeline library parts are not supported (caps.pipeline_library = 0)");
    return GPU_NULL_HANDLE;
}

gpu_pipeline_handle op_pipeline_library_vertex_input(s_gpu_backend *gpu, const s_gpu_graphics_state *, uint32_t)
{
    return library_unsupported(self_of(gpu));
}

gpu_pipeline_handle op_pipeline_library_pre_rasterization(s_gpu_backend *gpu, const s_gpu_shader_stage *, uint32_t,
                                                          gpu_pipeline_layout, const s_gpu_graphics_state *, uint32_t)
{
    return library_unsupported(self_of(gpu));
}

gpu_pipeline_handle op_pipeline_library_fragment_shader(s_gpu_backend *gpu, gpu_shader, gpu_pipeline_layout, uint32_t)
{
    return library_unsupported(self_of(gpu));
}

gpu_pipeline_handle op_pipeline_library_fragment_output(s_gpu_backend *gpu, const s_gpu_graphics_state *)
{
    return library_unsupported(self_of(gpu));
}

// A bare handle (compute_pipeline_create_handle) never adopted.
void op_pipeline_library_destroy(s_gpu_backend *, gpu_pipeline_handle handle)
{
    pipeline_free(pointer_of<s_pipeline>(handle));
}

s_gpu_pipeline *op_pipeline_link(s_gpu_backend *gpu, const gpu_pipeline_handle *, gpu_pipeline_layout,
                                 const s_gpu_graphics_state *, uint32_t)
{
    library_unsupported(self_of(gpu));
    return 0;
}

gpu_pipeline_handle op_pipeline_link_handle(s_gpu_backend *gpu, const gpu_pipeline_handle *, gpu_pipeline_layout,
                                            uint32_t)
{
    return library_unsupported(self_of(gpu));
}

void op_pipeline_replace(s_gpu_backend *gpu, s_gpu_pipeline *, gpu_pipeline_handle handle)
{
    library_unsupported(self_of(gpu));
    pipeline_free(pointer_of<s_pipeline>(handle));
}

// Without pipeline libraries a pipeline's whole state is its key.
void op_graphics_state_static_key(const s_gpu_backend *, const s_gpu_graphics_state *state, s_gpu_graphics_state *out)
{
    *out = *state;
}

// bind groups

gpu_bind_group op_bind_group_allocate(s_gpu_backend *gpu, gpu_bind_layout layout, uint32_t lifetime)
{
    const s_bind_layout *bind_layout = pointer_of<s_bind_layout>(layout);
    if (bind_layout == 0)
        return GPU_NULL_HANDLE;
    return handle_of(group_make(self_of(gpu), bind_layout, lifetime));
}

void op_bind_group_free(s_gpu_backend *gpu, gpu_bind_group handle)
{
    s_group *group = pointer_of<s_group>(handle);
    if (group == 0)
        return;
    s_d3d11 *d = self_of(gpu);
    if (group->lifetime == k_gpu_bind_frame || group->lifetime == k_gpu_bind_frame_textures)
        return; // its frame slot recycles it
    if (group->lifetime == k_gpu_bind_cached_textures) {
        for (uint32_t i = 0; i < d->cached_groups.count; i++) {
            if (d->cached_groups.items[i] == group) {
                d->cached_groups.items[i] = d->cached_groups.items[--d->cached_groups.count];
                break;
            }
        }
    }
    retire(d, k_retired_group, group);
}

void op_bind_groups_reset_cached(s_gpu_backend *gpu)
{
    s_d3d11 *d = self_of(gpu);
    for (uint32_t i = 0; i < d->cached_groups.count; i++)
        retire(d, k_retired_group, d->cached_groups.items[i]);
    d->cached_groups.count = 0;
}

void op_bind_write_buffer(s_gpu_backend *gpu, gpu_bind_group handle, uint32_t binding, uint32_t array_element,
                          uint32_t type, s_gpu_buffer *buffer, uint32_t offset, uint32_t)
{
    s_d3d11 *d = self_of(gpu);
    s_group *group = pointer_of<s_group>(handle);
    if (group == 0)
        return;
    if (group->kind != k_bind_constants || binding >= k_blocks || array_element != 0 ||
        (type != k_gpu_binding_uniform_buffer && type != k_gpu_binding_uniform_buffer_dynamic)) {
        if (report_once(d, k_report_layout))
            log_text(d, "d3d11: a buffer binding (%u, type %u) outside the Xenos layout's constant blocks", binding, type);
        return;
    }
    group->buffers[binding] = buffer_of(buffer);
    group->offsets[binding] = offset;
}

void group_write(s_group *group, uint32_t slot, uint64_t handle)
{
    if (group->kind != k_bind_textures)
        return;
    if (slot < k_group_images) {
        const s_view *view = pointer_of<const s_view>(handle);
        ID3D11ShaderResourceView *srv = view != 0 ? view->srv : 0;
        if (srv != 0)
            srv->lpVtbl->AddRef(srv);
        release(group->srvs[slot]);
        group->srvs[slot] = srv;
        group->swizzles[slot] = view != 0 ? view->swizzle : k_identity_swizzle;
        if (slot >= group->highest_view)
            group->highest_view = slot + 1u;
    } else if (slot - k_group_images < k_group_samplers) {
        const uint32_t i = slot - k_group_images;
        const s_sampler *sampler = pointer_of<const s_sampler>(handle);
        ID3D11SamplerState *state = sampler != 0 ? sampler->state : 0;
        if (state != 0)
            state->lpVtbl->AddRef(state);
        release(group->samplers[i]);
        group->samplers[i] = state;
        if (i >= group->highest_sampler)
            group->highest_sampler = i + 1u;
    }
}

void op_bind_write_image(s_gpu_backend *gpu, gpu_bind_group handle, uint32_t binding, uint32_t array_element,
                         uint32_t type, gpu_view view)
{
    s_d3d11 *d = self_of(gpu);
    s_group *group = pointer_of<s_group>(handle);
    if (group == 0)
        return;
    if (type != k_gpu_binding_sampled_image || binding + array_element >= k_group_images) {
        if (report_once(d, k_report_layout))
            log_text(d, "d3d11: an image binding of type %u outside the Xenos layout", type);
        return;
    }
    group_write(group, binding + array_element, (uint64_t)view);
}

void op_bind_write_sampler(s_gpu_backend *gpu, gpu_bind_group handle, uint32_t binding, uint32_t array_element,
                           gpu_sampler sampler)
{
    s_group *group = pointer_of<s_group>(handle);
    if (group != 0 && binding + array_element >= k_group_images)
        group_write(group, binding + array_element, (uint64_t)sampler);
    (void)gpu;
}

void op_bind_write_textures(s_gpu_backend *, gpu_bind_group handle, uint32_t count, const uint32_t *binding,
                            const uint64_t *handles, uint32_t first_sampler)
{
    s_group *group = pointer_of<s_group>(handle);
    if (group == 0)
        return;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t slot = binding[i] < first_sampler ? binding[i] : k_group_images + (binding[i] - first_sampler);
        group_write(group, slot, handles[i]);
    }
}

// frames

gpu_result op_frame_begin(s_gpu_backend *gpu) { return frame_begin(self_of(gpu)); }
gpu_result op_frame_end(s_gpu_backend *gpu, uint32_t wait) { return frame_end(self_of(gpu), wait); }
gpu_result op_frame_wait(s_gpu_backend *gpu, uint32_t slot) { return frame_wait(self_of(gpu), slot); }

// offscreen render targets

s_gpu_render_target *op_render_target_create(s_gpu_backend *gpu, uint32_t width, uint32_t height, uint32_t color_format,
                                             uint32_t flags)
{
    return (s_gpu_render_target *)render_target_make(self_of(gpu), width, height, color_format, flags);
}

void op_render_target_destroy(s_gpu_backend *gpu, s_gpu_render_target *target)
{
    s_d3d11 *d = self_of(gpu);
    d->view_epoch++;
    render_target_destroy(d, target_of(target));
}

void op_render_target_get_info(const s_gpu_backend *, const s_gpu_render_target *handle, s_gpu_render_target_info *out)
{
    const s_render_target *target = target_of(handle);
    out->width = target->width;
    out->height = target->height;
    out->color_format = target->color->desc.format;
    out->depth_format = target->depth != 0 ? target->depth->desc.format : (uint32_t)k_gpu_format_undefined;
    out->readback_row_pitch = target->row_pitch;
}

s_gpu_image *op_render_target_color_image(s_gpu_backend *, s_gpu_render_target *target)
{
    return target != 0 ? (s_gpu_image *)target_of(target)->color : 0;
}

const void *op_render_target_read(s_gpu_backend *gpu, s_gpu_render_target *target)
{
    s_render_target *t = target_of(target);
    readback_apply(self_of(gpu), t->readback);
    return t->readback->mapped;
}

// commands

void op_cmd_begin_rendering(s_gpu_backend *gpu, s_gpu_image *const *colors, uint32_t color_count, s_gpu_image *depth,
                            const s_gpu_clear *clear)
{
    begin_rendering(self_of(gpu), colors, color_count, depth, clear);
}

void op_cmd_end_rendering(s_gpu_backend *gpu)
{
    s_d3d11 *d = self_of(gpu);
    if (d->rendering)
        end_rendering(d);
}

void op_cmd_clear_attachments(s_gpu_backend *gpu, const s_gpu_clear *clear, const int32_t *rects, uint32_t rect_count)
{
    clear_attachments(self_of(gpu), clear, rects, rect_count);
}

void op_cmd_copy_image(s_gpu_backend *gpu, s_gpu_image *source, int32_t source_x, int32_t source_y, uint32_t width,
                       uint32_t height, s_gpu_image *destination, uint32_t destination_level,
                       uint32_t destination_layer, int32_t destination_x, int32_t destination_y,
                       uint32_t destination_width, uint32_t destination_height)
{
    copy_image(self_of(gpu), image_of(source), source_x, source_y, width, height, image_of(destination),
               destination_level, destination_layer, destination_x, destination_y, destination_width, destination_height);
}

void op_cmd_copy_depth(s_gpu_backend *gpu, s_gpu_image *source, int32_t source_x, int32_t source_y, uint32_t width,
                       uint32_t height, s_gpu_image *destination, int32_t destination_x, int32_t destination_y)
{
    copy_depth(self_of(gpu), image_of(source), source_x, source_y, width, height, image_of(destination), destination_x,
               destination_y);
}

void op_cmd_copy_rects(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination, const s_gpu_copy_rect *rects,
                       uint32_t count)
{
    copy_rects(self_of(gpu), image_of(source), image_of(destination), rects, count);
}

void op_cmd_set_viewport(s_gpu_backend *gpu, float x, float y, float width, float height, float min_depth,
                         float max_depth)
{
    s_d3d11 *d = self_of(gpu);
    if (d->viewport_valid && d->viewport.TopLeftX == x && d->viewport.TopLeftY == y && d->viewport.Width == width &&
        d->viewport.Height == height && d->viewport.MinDepth == min_depth && d->viewport.MaxDepth == max_depth)
        return; // what the context has
    set_viewport(d, x, y, width, height, min_depth, max_depth);
}

void op_cmd_set_scissor(s_gpu_backend *gpu, int32_t x, int32_t y, uint32_t width, uint32_t height)
{
    s_d3d11 *d = self_of(gpu);
    if (d->scissor_valid && d->scissor.left == x && d->scissor.top == y && d->scissor.right == x + (int32_t)width &&
        d->scissor.bottom == y + (int32_t)height)
        return;
    set_scissor(d, x, y, width, height);
}

void op_cmd_bind_pipeline(s_gpu_backend *gpu, const s_gpu_pipeline *pipeline, const s_gpu_graphics_state *state)
{
    bind_pipeline(self_of(gpu), pipeline_of(pipeline), state);
}

void op_cmd_bind_group(s_gpu_backend *gpu, const s_gpu_pipeline *pipeline, uint32_t, gpu_bind_group group,
                       uint32_t offset_count, const uint32_t *offsets)
{
    bind_group(self_of(gpu), pipeline_of(pipeline), group, offset_count, offsets);
}

void op_cmd_bind_group_pair(s_gpu_backend *gpu, const s_gpu_pipeline *pipeline, gpu_bind_group group0,
                            uint32_t offset_count0, const uint32_t *offsets0, gpu_bind_group group1)
{
    bind_group(self_of(gpu), pipeline_of(pipeline), group0, offset_count0, offsets0);
    bind_group(self_of(gpu), pipeline_of(pipeline), group1, 0, 0);
}

// Version 2 packs' fixed-function vertex input (never here: the DXBC pack fetches its own vertices).
void op_cmd_bind_vertex_buffer(s_gpu_backend *gpu, uint32_t, const s_gpu_buffer *, uint32_t, uint32_t)
{
    s_d3d11 *d = self_of(gpu);
    if (report_once(d, k_report_vertex_buffer))
        log_text(d, "d3d11: fixed-function vertex buffers are not supported (a version 2 pack's draws)");
}

void op_cmd_bind_index_buffer(s_gpu_backend *gpu, const s_gpu_buffer *buffer, uint32_t offset, uint32_t index_type)
{
    bind_index_buffer(self_of(gpu), (s_buffer *)buffer_of(buffer), offset, index_type);
}

void op_cmd_xenos_bind_memory(s_gpu_backend *gpu, const s_gpu_pipeline *pipeline, s_gpu_buffer *const *streams,
                              s_gpu_buffer *const *exports)
{
    xenos_bind_memory(self_of(gpu), pipeline_of(pipeline), (s_buffer *const *)streams, (s_buffer *const *)exports);
}

void op_cmd_draw(s_gpu_backend *gpu, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
                 uint32_t first_instance)
{
    draw(self_of(gpu), vertex_count, instance_count, first_vertex, first_instance);
}

void op_cmd_draw_indexed(s_gpu_backend *gpu, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                         int32_t vertex_offset, uint32_t first_instance)
{
    draw_indexed(self_of(gpu), index_count, instance_count, first_index, vertex_offset, first_instance);
}

void op_cmd_dispatch(s_gpu_backend *gpu, uint32_t groups_x, uint32_t groups_y, uint32_t groups_z)
{
    dispatch(self_of(gpu), groups_x, groups_y, groups_z);
}

// Direct3D 11 orders every access itself (unordered-access writes included, between commands).
void op_cmd_memory_barrier(s_gpu_backend *) {}

void op_cmd_copy_buffer(s_gpu_backend *gpu, s_gpu_buffer *source, uint32_t source_offset, s_gpu_buffer *destination,
                        uint32_t destination_offset, uint32_t size)
{
    copy_buffer(self_of(gpu), buffer_of(source), source_offset, buffer_of(destination), destination_offset, size);
}

void op_cmd_copy_buffer_to_image(s_gpu_backend *gpu, s_gpu_buffer *buffer, uint32_t offset, uint32_t row_length,
                                 s_gpu_image *image, uint32_t width, uint32_t height)
{
    copy_buffer_to_image(self_of(gpu), buffer_of(buffer), offset, row_length, image_of(image), width, height);
}

void op_cmd_copy_image_to_buffer(s_gpu_backend *gpu, s_gpu_image *image, uint32_t level, uint32_t layer, int32_t x,
                                 int32_t y, uint32_t width, uint32_t height, s_gpu_buffer *buffer, uint32_t offset)
{
    copy_image_to_buffer(self_of(gpu), image_of(image), level, layer, x, y, width, height, buffer_of(buffer), offset);
}

void op_cmd_readback(s_gpu_backend *gpu, s_gpu_render_target *target) { readback(self_of(gpu), target_of(target)); }

// Device-loss checkpoints are not kept (caps.checkpoints = 0): GetDeviceRemovedReason and HALO3_D3D11_DEBUG instead.
void op_cmd_checkpoint(s_gpu_backend *, const void *) {}

void op_cmd_reinterpret_7e3(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination)
{
    s_image *from = image_of(source), *to = image_of(destination);
    if (to == 0 || from == 0)
        return;
    helper_pass(self_of(gpu), k_helper_7e3, "gpu_cmd_reinterpret_7e3", from->raw_view.srv, 0, to, 0, 0, to->desc.width,
                to->desc.height);
}

uint32_t op_cmd_convert_pwl(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination, uint32_t encode)
{
    s_image *from = image_of(source), *to = image_of(destination);
    s_d3d11 *d = self_of(gpu);
    if (to == 0 || from == 0 || from == to || !recording(d, "gpu_cmd_convert_pwl"))
        return 0;
    if (to->uav == 0) {
        // a target Direct3D 11.0 cannot store to (B8G8R8A8): the same conversion drawn
        if (to->rtv == 0 || from->raw_view.srv == 0)
            return 0;
        if (d->rendering)
            end_rendering(d);
        bind_pass_targets(d, to->rtv, 0);
        s_pass_constants constants = {};
        const uint32_t width = to->desc.width < from->desc.width ? to->desc.width : from->desc.width;
        const uint32_t height = to->desc.height < from->desc.height ? to->desc.height : from->desc.height;
        constants.destination_rect[2] = (int32_t)width;
        constants.destination_rect[3] = (int32_t)height;
        const D3D11_RECT rect = { 0, 0, (int32_t)width, (int32_t)height };
        pass_draw(d, encode ? k_pass_pwl_encode : k_pass_pwl_decode, 0, 0, 0, from->raw_view.srv, 0, constants, rect);
        unbind_targets(d);
        return 1;
    }
    return helper_pass(self_of(gpu), encode ? k_helper_pwl_encode : k_helper_pwl_decode, "gpu_cmd_convert_pwl",
                       from->raw_view.srv, 0, to, 0, 0, to->desc.width, to->desc.height)
               ? 1u : 0u;
}

uint32_t op_cmd_downscale_image(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination)
{
    s_image *from = image_of(source), *to = image_of(destination);
    if (to == 0 || from == 0 || to->uav == 0)
        return 0;
    return helper_pass(self_of(gpu), k_helper_downscale, "gpu_cmd_downscale_image", from->raw_view.srv, 0, to, 0, 0,
                       to->desc.width, to->desc.height)
               ? 1u : 0u;
}

uint32_t op_cmd_pack_depth_stencil(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination,
                                   uint32_t float_depth)
{
    s_d3d11 *d = self_of(gpu);
    s_image *from = image_of(source), *to = image_of(destination);
    if (from == 0 || to == 0)
        return 0;
    if ((from->aspect & k_aspect_stencil) == 0 || from->sampled_view.srv == 0 ||
        to->desc.format != k_gpu_format_r8g8b8a8_unorm || to->uav == 0 || to->desc.swizzle != 0) {
        log_text(d, "d3d11: gpu_cmd_pack_depth_stencil needs a sampled depth/stencil image and an R8G8B8A8_UNORM "
                    "storage image with the identity view");
        return 0;
    }
    return helper_pass(d, float_depth ? k_helper_depth_20e4 : k_helper_depth_unorm24, "gpu_cmd_pack_depth_stencil",
                       from->sampled_view.srv, from->stencil_view.srv, to, 0, 0, to->desc.width, to->desc.height)
               ? 1u : 0u;
}

void op_cmd_apply_display_gamma(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination, s_gpu_buffer *ramp,
                                uint32_t ramp_offset)
{
    s_d3d11 *d = self_of(gpu);
    s_image *from = image_of(source), *to = image_of(destination);
    if (to == 0 || from == 0 || ramp == 0)
        return;
    if (to->desc.format != k_gpu_format_r8g8b8a8_unorm) {
        log_text(d, "d3d11: gpu_cmd_apply_display_gamma into an image that is not R8G8B8A8_UNORM");
        return;
    }
    const void *constants =
        helper_constants(d, buffer_of(ramp), ramp_offset, GPU_DISPLAY_GAMMA_RAMP_SIZE, "gpu_cmd_apply_display_gamma");
    if (constants != 0)
        helper_pass(d, k_helper_display_gamma, "gpu_cmd_apply_display_gamma", from->raw_view.srv, 0, to, constants,
                    GPU_DISPLAY_GAMMA_RAMP_SIZE, to->desc.width, to->desc.height);
}

uint32_t op_cmd_scale_image_rect(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination,
                                 s_gpu_buffer *parameters, uint32_t parameters_offset, uint32_t width, uint32_t height)
{
    s_d3d11 *d = self_of(gpu);
    s_image *from = image_of(source), *to = image_of(destination);
    if (from == 0 || to == 0 || parameters == 0 || to->uav == 0 || !scale_format(to->desc.format))
        return 0;
    const void *constants = helper_constants(d, buffer_of(parameters), parameters_offset,
                                             GPU_SCALE_IMAGE_PARAMETERS_SIZE, "gpu_cmd_scale_image_rect");
    if (constants == 0)
        return 0;
    return helper_pass(d, k_helper_resolve_scale, "gpu_cmd_scale_image_rect", from->raw_view.srv, 0, to, constants,
                       GPU_SCALE_IMAGE_PARAMETERS_SIZE, width, height)
               ? 1u : 0u;
}

int op_occlusion_begin(s_gpu_backend *gpu, uint32_t *out_serial, uint32_t *out_record)
{
    return occlusion_begin(self_of(gpu), out_serial, out_record);
}

void op_occlusion_end(s_gpu_backend *gpu) { occlusion_end(self_of(gpu)); }

int op_occlusion_result(s_gpu_backend *gpu, uint32_t serial, uint32_t record, uint64_t *out_samples)
{
    return occlusion_result(self_of(gpu), serial, record, out_samples);
}

gpu_result op_surface_create(s_gpu_backend *gpu, uint32_t window_system, void *, uintptr_t window)
{
    return surface_create(self_of(gpu), window_system, window);
}

void op_surface_destroy(s_gpu_backend *gpu) { surface_destroy(self_of(gpu)); }

gpu_result op_swapchain_create(s_gpu_backend *gpu, uint32_t width, uint32_t height, uint32_t vsync)
{
    return swapchain_create(self_of(gpu), width, height, vsync);
}

void op_swapchain_destroy(s_gpu_backend *gpu) { swapchain_destroy(self_of(gpu)); }

gpu_result op_swapchain_acquire(s_gpu_backend *gpu, uint32_t *out_image_index)
{
    return swapchain_acquire(self_of(gpu), out_image_index);
}

void op_cmd_blit_to_swapchain(s_gpu_backend *gpu, s_gpu_render_target *target)
{
    blit_to_swapchain(self_of(gpu), target_of(target));
}

gpu_result op_swapchain_present(s_gpu_backend *gpu) { return swapchain_present(self_of(gpu)); }

const s_gpu_backend_ops k_ops = {
    op_destroy,
    op_wait_idle,
    op_get_pipeline_cache,
    op_pipelines_created,
    op_frame_index,
    op_view_epoch,
    op_get_stats,
    op_rendering,
    op_occlusion_active,
    op_set_checkpoint_describe,
    op_format_storage,
    op_format_blendable_filterable,
    op_buffer_create,
    op_buffer_destroy,
    op_buffer_retire,
    op_buffer_mapped,
    op_buffer_invalidate,
    op_buffer_download,
    op_buffer_upload,
    op_buffer_device_address,
    op_image_create,
    op_image_destroy,
    op_image_retire,
    op_image_get_desc,
    op_image_view,
    op_image_sampled_view,
    op_image_array_view,
    op_image_swizzled_view,
    op_image_upload,
    op_sampler_create,
    op_sampler_destroy,
    op_pack_shader_module,
    op_pack_xenos_module,
    op_pack_release,
    op_pack_graphics_pipeline,
    op_pack_compute_pipeline,
    op_xenos_layout,
    op_graphics_pipeline_create_stages,
    op_compute_pipeline_create_handle,
    op_pipeline_adopt,
    op_pipeline_destroy,
    op_pipeline_bind_layout,
    op_pipeline_vertex_streams,
    op_pipeline_library_vertex_input,
    op_pipeline_library_pre_rasterization,
    op_pipeline_library_fragment_shader,
    op_pipeline_library_fragment_output,
    op_pipeline_library_destroy,
    op_pipeline_link,
    op_pipeline_link_handle,
    op_pipeline_replace,
    op_graphics_state_static_key,
    op_bind_group_allocate,
    op_bind_group_free,
    op_bind_groups_reset_cached,
    op_bind_write_buffer,
    op_bind_write_image,
    op_bind_write_sampler,
    op_bind_write_textures,
    op_frame_begin,
    op_frame_end,
    op_frame_wait,
    op_render_target_create,
    op_render_target_destroy,
    op_render_target_get_info,
    op_render_target_color_image,
    op_render_target_read,
    op_cmd_begin_rendering,
    op_cmd_end_rendering,
    op_cmd_clear_attachments,
    op_cmd_copy_image,
    op_cmd_copy_depth,
    op_cmd_copy_rects,
    op_cmd_set_viewport,
    op_cmd_set_scissor,
    op_cmd_bind_pipeline,
    op_cmd_bind_group,
    op_cmd_bind_group_pair,
    op_cmd_bind_vertex_buffer,
    op_cmd_bind_index_buffer,
    op_cmd_xenos_bind_memory,
    op_cmd_draw,
    op_cmd_draw_indexed,
    op_cmd_dispatch,
    op_cmd_memory_barrier,
    op_cmd_copy_buffer,
    op_cmd_copy_buffer_to_image,
    op_cmd_copy_image_to_buffer,
    op_cmd_readback,
    op_cmd_checkpoint,
    op_cmd_reinterpret_7e3,
    op_cmd_convert_pwl,
    op_cmd_downscale_image,
    op_cmd_pack_depth_stencil,
    op_cmd_apply_display_gamma,
    op_cmd_scale_image_rect,
    op_occlusion_begin,
    op_occlusion_end,
    op_occlusion_result,
    op_surface_create,
    op_surface_destroy,
    op_swapchain_create,
    op_swapchain_destroy,
    op_swapchain_acquire,
    op_cmd_blit_to_swapchain,
    op_swapchain_present,
};
static_assert(sizeof(k_ops) == 106 * sizeof(void *), "every operation of s_gpu_backend_ops");

// ---- creation ----

// An environment variable as a decimal number; `fallback` when unset or not a number.
int32_t environment_number(const char *name, int32_t fallback)
{
    const char *text = getenv(name);
    if (text == 0 || *text < '0' || *text > '9')
        return fallback;
    int32_t value = 0;
    for (; *text >= '0' && *text <= '9' && value < 100000; text++)
        value = value * 10 + (*text - '0');
    return value;
}

template <typename T> T load_symbol(void *module, const char *name)
{
    T function;
    void *address = module != 0 ? host_GetProcAddress(module, name) : 0;
    memcpy(&function, &address, sizeof(function));
    return function;
}

// The adapter's description as ASCII (caps.device_name).
void adapter_name(const DXGI_ADAPTER_DESC1 &desc, char *out, size_t size)
{
    size_t n = 0;
    for (; n + 1 < size && n < 128 && desc.Description[n] != 0; n++)
        out[n] = desc.Description[n] < 128 ? (char)desc.Description[n] : '?';
    out[n] = '\0';
}

typedef HRESULT(__stdcall *PFN_CREATE_DXGI_FACTORY1)(REFIID riid, void **factory);
const UINT k_adapter_flag_software = 2;   // DXGI_ADAPTER_FLAG_SOFTWARE
const UINT k_vendor_microsoft = 0x1414;   // the Basic Render Driver

ID3D11Buffer *dynamic_constants(s_d3d11 *d, uint32_t size)
{
    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = align_up(size, 16u);
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *buffer = 0;
    if (FAILED(d->device->lpVtbl->CreateBuffer(d->device, &desc, 0, &buffer)))
        return 0;
    return buffer;
}

gpu_result create_device(s_d3d11 *d, const s_gpu_backend_create_info *info)
{
    d->d3d11_module = host_LoadLibraryA("d3d11.dll");
    d->dxgi_module = host_LoadLibraryA("dxgi.dll");
    const PFN_D3D11_CREATE_DEVICE d3d11_create =
        load_symbol<PFN_D3D11_CREATE_DEVICE>(d->d3d11_module, "D3D11CreateDevice");
    const PFN_CREATE_DXGI_FACTORY1 create_factory =
        load_symbol<PFN_CREATE_DXGI_FACTORY1>(d->dxgi_module, "CreateDXGIFactory1");
    if (d3d11_create == 0 || create_factory == 0) {
        log_text(d, "d3d11: Direct3D 11 is not available (%s)",
                 d->d3d11_module == 0 ? "no d3d11.dll" : d->dxgi_module == 0 ? "no dxgi.dll" : "no DXGI 1.1 factory");
        return k_gpu_unsupported;
    }
    d->user32_module = host_LoadLibraryA("user32.dll");
    d->get_client_rect = load_symbol<int(__stdcall *)(HWND, RECT32 *)>(d->user32_module, "GetClientRect");
    HRESULT result = create_factory(IID_IDXGIFactory1, (void **)&d->factory);
    if (FAILED(result)) {
        log_text(d, "d3d11: CreateDXGIFactory1 failed: %s %08x", hresult_text(result), (uint32_t)result);
        return k_gpu_unsupported;
    }
    if (FAILED(d->factory->lpVtbl->QueryInterface(d->factory, IID_IDXGIFactory2, (void **)&d->factory2)))
        d->factory2 = 0;
    if (FAILED(d->factory->lpVtbl->QueryInterface(d->factory, IID_IDXGIFactory5, (void **)&d->factory5)))
        d->factory5 = 0;
    if (d->factory5 != 0) {
        BOOL tearing = 0;
        if (SUCCEEDED(d->factory5->lpVtbl->CheckFeatureSupport(d->factory5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing,
                                                               sizeof(tearing))))
            d->tearing = tearing != 0;
    }
    // the adapter: the one asked for (device_index, HALO3_D3D11_DEVICE), else the hardware one with the most video
    // memory (a laptop's discrete GPU before its integrated one)
    const int32_t wanted = info->device_index >= 0 ? info->device_index : environment_number("HALO3_D3D11_DEVICE", -1);
    IDXGIAdapter1 *adapter = 0;
    uint64_t best_memory = 0;
    for (uint32_t i = 0;; i++) {
        IDXGIAdapter1 *candidate = 0;
        if (FAILED(d->factory->lpVtbl->EnumAdapters1(d->factory, i, &candidate)))
            break; // DXGI_ERROR_NOT_FOUND: no more
        DXGI_ADAPTER_DESC1 desc = {};
        candidate->lpVtbl->GetDesc1(candidate, &desc);
        const bool software = (desc.Flags & k_adapter_flag_software) != 0 || desc.VendorId == k_vendor_microsoft;
        const uint64_t memory = (uint64_t)desc.DedicatedVideoMemory + 1u;
        if ((wanted >= 0 && (int32_t)i == wanted) || (wanted < 0 && !software && memory > best_memory)) {
            release(adapter);
            adapter = candidate;
            best_memory = memory;
            if (wanted >= 0)
                break;
        } else {
            release(candidate);
        }
    }
    // the debug layer (HALO3_D3D11_DEBUG=1, or the launch's validation request): needs the SDK layers installed
    const int32_t debug = environment_number("HALO3_D3D11_DEBUG", info->validation ? 1 : 0);
    const UINT levels[1] = { D3D_FEATURE_LEVEL_11_0 };
    UINT level = 0;
    for (uint32_t attempt = 0; attempt < 2 && d->device == 0; attempt++) {
        const bool with_debug = debug > 0 && attempt == 0;
        if (debug > 0 && attempt == 1)
            log_text(d, "d3d11: HALO3_D3D11_DEBUG: the debug layer is not installed (Graphics Tools / SDK)");
        if (debug <= 0 && attempt == 1)
            break;
        result = d3d11_create(adapter, adapter != 0 ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, 0,
                               with_debug ? (UINT)D3D11_CREATE_DEVICE_DEBUG : 0u, levels, 1, D3D11_SDK_VERSION,
                               &d->device, &level, &d->context);
        if (SUCCEEDED(result))
            d->debug = with_debug ? 1u : 0u;
        else
            d->device = 0, d->context = 0;
    }
    if (adapter != 0) {
        DXGI_ADAPTER_DESC1 desc = {};
        adapter->lpVtbl->GetDesc1(adapter, &desc);
        adapter_name(desc, d->base.caps.device_name, sizeof(d->base.caps.device_name));
        release(adapter);
    }
    if (d->device == 0 || d->context == 0) {
        log_text(d, "d3d11: %s makes no feature level 11_0 device: %s %08x",
                 d->base.caps.device_name[0] != 0 ? d->base.caps.device_name : "no adapter", hresult_text(result),
                 (uint32_t)result);
        return k_gpu_unsupported;
    }
    d->feature_level = level;
    d->base.caps.api_major = level >> 12;
    d->base.caps.api_minor = (level >> 8) & 15u;
    // the formats
    for (uint32_t format = 0; format < k_gpu_format_count; format++) {
        const s_format &f = format_of(format);
        UINT support = 0;
        if (f.format != DXGI_FORMAT_UNKNOWN && SUCCEEDED(d->device->lpVtbl->CheckFormatSupport(d->device, f.format, &support)))
            d->format_support[format] = support;
    }
    for (uint32_t i = 0; i < 3; i++) {
        const uint32_t format = k_gpu_format_b4g4r4a4_unorm_pack16 + i;
        d->packed16_native[i] = (d->format_support[format] & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) != 0 ? 1u : 0u;
    }
    d->depth_format = format_has_support(d, k_gpu_format_d32_sfloat_s8_uint, D3D11_FORMAT_SUPPORT_DEPTH_STENCIL)
                          ? (uint32_t)k_gpu_format_d32_sfloat_s8_uint
                          : (uint32_t)k_gpu_format_d24_unorm_s8_uint;
    if (environment_number("HALO3_D3D11_DEPTH24", 0) != 0)
        d->depth_format = k_gpu_format_d24_unorm_s8_uint; // half the depth bandwidth (slow integrated GPUs)
    // the constant buffers: the six blocks, the swizzles of the vertex / pixel / compute stages, the passes' (as large
    // as the display gamma ramp, the largest constants of a helper)
    for (uint32_t i = 0; i < k_blocks; i++)
        if ((d->blocks[i].buffer = dynamic_constants(d, k_block_size[i])) == 0 ||
            (d->blocks[i].shadow = (uint8_t *)malloc(k_block_size[i])) == 0)
            return k_gpu_out_of_memory;
        else
            d->blocks[i].size = 0xffffffffu; // nothing written yet
    for (uint32_t i = 0; i < 3; i++)
        if ((d->swizzle_buffers[i] = dynamic_constants(d, k_max_textures * 4u)) == 0)
            return k_gpu_out_of_memory;
    const uint32_t pass_size = (uint32_t)sizeof(s_pass_constants) > GPU_DISPLAY_GAMMA_RAMP_SIZE
                                   ? (uint32_t)sizeof(s_pass_constants)
                                   : GPU_DISPLAY_GAMMA_RAMP_SIZE;
    if ((d->pass_buffer = dynamic_constants(d, pass_size)) == 0)
        return k_gpu_out_of_memory;
    // the passes' fixed states
    D3D11_RASTERIZER_DESC raster = {};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = 1;
    raster.ScissorEnable = 1;
    D3D11_DEPTH_STENCIL_DESC depth = {};
    depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
    depth.StencilReadMask = depth.StencilWriteMask = 0xff;
    depth.FrontFace.StencilFailOp = depth.FrontFace.StencilDepthFailOp = depth.FrontFace.StencilPassOp =
        D3D11_STENCIL_OP_KEEP;
    depth.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    depth.BackFace = depth.FrontFace;
    D3D11_SAMPLER_DESC sampler = {};
    sampler.Filter = basic_filter(1, 1, 0, 0);
    sampler.AddressU = sampler.AddressV = sampler.AddressW = 3; // D3D11_TEXTURE_ADDRESS_CLAMP
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MaxLOD = 1000.0f;
    result = d->device->lpVtbl->CreateRasterizerState(d->device, &raster, &d->pass_raster);
    if (SUCCEEDED(result))
        result = d->device->lpVtbl->CreateDepthStencilState(d->device, &depth, &d->pass_depth_off);
    if (SUCCEEDED(result))
        result = d->device->lpVtbl->CreateSamplerState(d->device, &sampler, &d->linear_clamp);
    if (SUCCEEDED(result) && (d->pass_blend = clear_blend(d, 15u)) == 0)
        result = E_FAIL_HRESULT;
    if (FAILED(result)) {
        log_text(d, "d3d11: the passes' states could not be made: %s %08x", hresult_text(result), (uint32_t)result);
        return result_of(result);
    }
    d->pass_blend->lpVtbl->AddRef(d->pass_blend); // also held by clear_blends[15]
    // frames
    d->frame_count = info->frames_in_flight == 0 ? 2u : info->frames_in_flight > GPU_FRAMES_MAX ? GPU_FRAMES_MAX
                                                                                                : info->frames_in_flight;
    d->stats.gpu_frame_ms = -1.0f;
    for (uint32_t i = 0; i < d->frame_count; i++) {
        s_frame &frame = d->frames[i];
        D3D11_QUERY_DESC query = { D3D11_QUERY_EVENT, 0 };
        result = d->device->lpVtbl->CreateQuery(d->device, &query, &frame.done);
        if (FAILED(result)) {
            log_text(d, "d3d11: frame slot %u could not be made: %s %08x", i, hresult_text(result), (uint32_t)result);
            return result_of(result);
        }
        query.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        bool timestamps = SUCCEEDED(d->device->lpVtbl->CreateQuery(d->device, &query, &frame.timestamp_disjoint));
        query.Query = D3D11_QUERY_TIMESTAMP;
        timestamps = timestamps && SUCCEEDED(d->device->lpVtbl->CreateQuery(d->device, &query, &frame.timestamp_begin)) &&
                     SUCCEEDED(d->device->lpVtbl->CreateQuery(d->device, &query, &frame.timestamp_end));
        if (!timestamps) {
            release(frame.timestamp_disjoint);
            release(frame.timestamp_begin);
            release(frame.timestamp_end);
        }
        frame.records = (s_occlusion_record *)calloc(k_occlusion_records, sizeof(s_occlusion_record));
        frame.results = (uint64_t *)calloc(k_occlusion_records, sizeof(uint64_t));
        if (frame.records == 0 || frame.results == 0)
            return k_gpu_out_of_memory;
    }
    d->frame_index = d->frame_count - 1u; // the first frame_begin takes slot 0
    d->xenos_layout.kind = k_layout_xenos;
    d->bind_layouts[k_bind_constants].kind = k_bind_constants;
    d->bind_layouts[k_bind_textures].kind = k_bind_textures;
    bind_constant_buffers(d);
    forget_bindings(d);
    return k_gpu_ok;
}

void backend_destroy(s_d3d11 *d)
{
    if (d == 0)
        return;
    if (d->context != 0) {
        surface_destroy(d);
        d->context->lpVtbl->ClearState(d->context);
        d->context->lpVtbl->Flush(d->context);
    }
    for (uint32_t i = 0; i < GPU_FRAMES_MAX; i++) {
        s_frame &frame = d->frames[i];
        destroy_retired(d, frame);
        for (uint32_t g = 0; g < frame.groups.count; g++)
            group_release(d, frame.groups.items[g]);
        frame.groups.release();
        frame.retired.release();
        for (uint32_t q = 0; q < frame.occlusion_queries.count; q++)
            release(frame.occlusion_queries.items[q]);
        frame.occlusion_queries.release();
        release(frame.done);
        release(frame.timestamp_disjoint);
        release(frame.timestamp_begin);
        release(frame.timestamp_end);
        free(frame.records);
        free(frame.results);
    }
    for (uint32_t i = 0; i < d->cached_groups.count; i++)
        group_release(d, d->cached_groups.items[i]);
    d->cached_groups.release();
    while (d->free_groups != 0) {
        s_group *next = d->free_groups->next_free;
        free(d->free_groups);
        d->free_groups = next;
    }
    for (uint32_t i = 0; i < d->staging_pool.count; i++)
        release(d->staging_pool.items[i].resource);
    d->staging_pool.release();
    for (uint32_t i = 0; i < d->modules.count; i++)
        shader_free(d->modules.items[i]);
    d->modules.release();
    for (uint32_t i = 0; i < k_blocks; i++) {
        release(d->blocks[i].buffer);
        free(d->blocks[i].shadow);
    }
    for (uint32_t i = 0; i < 3; i++)
        release(d->swizzle_buffers[i]);
    release(d->pass_buffer);
    for (uint32_t i = 0; i < k_pass_count; i++)
        release(d->passes[i]);
    release(d->pass_vs);
    for (uint32_t i = 0; i < k_helper_count; i++)
        release(d->helpers[i]);
    release(d->linear_clamp);
    release(d->pass_raster);
    release(d->pass_depth_off);
    release(d->pass_blend);
    for (uint32_t i = 0; i < sizeof(d->clear_blends) / sizeof(d->clear_blends[0]); i++)
        release(d->clear_blends[i]);
    for (uint32_t i = 1; i < 4; i++)
        release(d->clear_depths[i]);
    release(d->copy_depth_state);
    for (uint32_t i = 0; i < 8; i++)
        release(d->copy_stencil_states[i]);
    release(d->context);
    release(d->device);
    release(d->factory5);
    release(d->factory2);
    release(d->factory);
    if (d->user32_module != 0)
        host_FreeLibrary(d->user32_module);
    if (d->dxgi_module != 0)
        host_FreeLibrary(d->dxgi_module);
    if (d->d3d11_module != 0)
        host_FreeLibrary(d->d3d11_module);
    free(d);
}

} // namespace

extern "C" gpu_result d3d11_gpu_backend_create(const s_gpu_backend_create_info *info, s_gpu_backend **out_backend)
{
    *out_backend = 0;
    s_d3d11 *d = (s_d3d11 *)calloc(1, sizeof(s_d3d11));
    if (d == 0)
        return k_gpu_out_of_memory;
    d->log = info->log != 0 ? info->log : default_log;
    d->log_context = info->log != 0 ? info->log_context : 0;
    d->base.ops = &k_ops;
    const gpu_result result = create_device(d, info);
    if (result != k_gpu_ok) {
        backend_destroy(d);
        return result;
    }
    s_gpu_caps &caps = d->base.caps;
    caps.kind = k_gpu_backend_d3d11;
    caps.name = "d3d11";
    caps.api_name = "Direct3D 11";
    caps.shader_module_format = SHADER_PACK_MODULE_FORMAT_DXBC;
    caps.pipeline_cache_file = gpu_backend_pipeline_cache_file(k_gpu_backend_d3d11);
    caps.frames_in_flight = d->frame_count;
    caps.upload_ring_bytes = 0;
    caps.uniform_offset_alignment = 256;
    caps.depth_stencil_format = d->depth_format;
    caps.validation = d->debug != 0;
    caps.checkpoints = 0;
    caps.buffer_device_address = 0;          // vertex fetch and memexport through views
    caps.vertex_id_excludes_base_vertex = 1; // SV_VertexID counts from 0
    caps.point_sprites = 0;                  // points through the pack's point geometry shader
    caps.triangle_fans = 0;                  // the frontend draws fans as lists
    caps.clip_distance = 1;
    caps.geometry = 1;
    caps.tessellation = 1;
    caps.full_draw_index = 1;
    caps.sampler_mirror_clamp_to_edge = 1;   // D3D11_TEXTURE_ADDRESS_MIRROR_ONCE
    caps.pipeline_library = 0;
    caps.pipeline_library_fast_link = 0;
    caps.dynamic_draw_state = 0;
    // the universal layout's counts: each module's reflection compacts what it reads into 32 textures and 16 samplers
    caps.max_stage_samplers = 2048;
    caps.max_stage_sampled_images = 1000000;
    caps.max_stage_uniform_buffers = 14;
    caps.max_dynamic_uniform_buffers = k_blocks;
    caps.max_bind_groups = 2;
    d->base.frame_index_ptr = &d->frame_index;
    d->base.rendering_ptr = &d->rendering;
    d->base.rendering_width_ptr = &d->rendering_width;
    d->base.rendering_height_ptr = &d->rendering_height;
    log_text(d, "d3d11: %s, feature level %u_%u%s%s", caps.device_name, caps.api_major, caps.api_minor,
             d->debug ? ", debug layer" : "", d->tearing ? ", tearing" : "");
    *out_backend = &d->base;
    return k_gpu_ok;
}


#endif // _WIN32
