#ifndef PORT_D3D_D3D11_MINI_H
#define PORT_D3D_D3D11_MINI_H

/*
 * The Direct3D 11 and DXGI subset the PC port's Direct3D 11 backend (d3d11_backend.cpp) uses, self-contained: no Windows
 * SDK header, no d3d11.lib / dxgi.lib (the backend opens d3d11.dll at run time), as d3d12_mini.h. Windows C++ only,
 * inside namespace d3d11; the names are the SDK's. COM objects in the C form (a pointer to a vtable of __stdcall
 * slots, `This` first); the vtables' slot order is generated from the MinGW-w64 headers (every slot named; slots the
 * backend does not call are d3d11_unused_method) and each vtable's size is asserted. Child objects the backend only
 * releases (views, shaders, states, queries, resources) share IUnknown's form.
 */

#if !defined(_WIN32) || !defined(__cplusplus)
#error "d3d11_mini.h: Windows C++ only (the Direct3D 11 backend)"
#endif

#include <stddef.h>
#include <stdint.h>

#define D3D11_MINI_STDCALL __stdcall

namespace d3d11 {

typedef int32_t HRESULT;
typedef int32_t BOOL;
typedef int32_t INT;
typedef uint32_t UINT;
typedef uint8_t UINT8;
typedef uint64_t UINT64;
typedef float FLOAT;
typedef uintptr_t SIZE_T;
typedef struct HWND__ *HWND;
typedef uint16_t WCHAR;

struct GUID {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t Data4[8];
};
typedef const GUID &REFIID;

struct LUID {
    uint32_t LowPart;
    int32_t HighPart;
};

inline bool SUCCEEDED(HRESULT hr) { return hr >= 0; }
inline bool FAILED(HRESULT hr) { return hr < 0; }

static const HRESULT S_OK = 0;
static const HRESULT S_FALSE = 1;
static const HRESULT E_OUTOFMEMORY = (HRESULT)0x8007000Eu;
static const HRESULT DXGI_ERROR_DEVICE_REMOVED = (HRESULT)0x887A0005u;
static const HRESULT DXGI_ERROR_DEVICE_RESET = (HRESULT)0x887A0007u;
static const HRESULT DXGI_STATUS_OCCLUDED = (HRESULT)0x087A0001u;

typedef void(D3D11_MINI_STDCALL *d3d11_unused_method)(void);

static const GUID IID_IDXGIDevice = { 0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c } };
static const GUID IID_IDXGIFactory1 = { 0x770aae78, 0xf26f, 0x4dba, { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
static const GUID IID_IDXGIFactory2 = { 0x50c83a1c, 0xe072, 0x4c48, { 0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0 } };
static const GUID IID_IDXGIFactory5 = { 0x7632e1f5, 0xee65, 0x4dca, { 0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d } };
static const GUID IID_ID3D11Texture2D = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };

enum DXGI_FORMAT {
    DXGI_FORMAT_UNKNOWN = 0,
    DXGI_FORMAT_R32G32B32A32_TYPELESS = 1,
    DXGI_FORMAT_R32G32B32A32_FLOAT = 2,
    DXGI_FORMAT_R32G32B32A32_UINT = 3,
    DXGI_FORMAT_R32G32B32A32_SINT = 4,
    DXGI_FORMAT_R32G32B32_TYPELESS = 5,
    DXGI_FORMAT_R32G32B32_FLOAT = 6,
    DXGI_FORMAT_R32G32B32_UINT = 7,
    DXGI_FORMAT_R32G32B32_SINT = 8,
    DXGI_FORMAT_R16G16B16A16_TYPELESS = 9,
    DXGI_FORMAT_R16G16B16A16_FLOAT = 10,
    DXGI_FORMAT_R16G16B16A16_UNORM = 11,
    DXGI_FORMAT_R16G16B16A16_UINT = 12,
    DXGI_FORMAT_R16G16B16A16_SNORM = 13,
    DXGI_FORMAT_R16G16B16A16_SINT = 14,
    DXGI_FORMAT_R32G32_TYPELESS = 15,
    DXGI_FORMAT_R32G32_FLOAT = 16,
    DXGI_FORMAT_R32G32_UINT = 17,
    DXGI_FORMAT_R32G32_SINT = 18,
    DXGI_FORMAT_R32G8X24_TYPELESS = 19,
    DXGI_FORMAT_D32_FLOAT_S8X24_UINT = 20,
    DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS = 21,
    DXGI_FORMAT_X32_TYPELESS_G8X24_UINT = 22,
    DXGI_FORMAT_R10G10B10A2_TYPELESS = 23,
    DXGI_FORMAT_R10G10B10A2_UNORM = 24,
    DXGI_FORMAT_R10G10B10A2_UINT = 25,
    DXGI_FORMAT_R11G11B10_FLOAT = 26,
    DXGI_FORMAT_R8G8B8A8_TYPELESS = 27,
    DXGI_FORMAT_R8G8B8A8_UNORM = 28,
    DXGI_FORMAT_R8G8B8A8_UNORM_SRGB = 29,
    DXGI_FORMAT_R8G8B8A8_UINT = 30,
    DXGI_FORMAT_R8G8B8A8_SNORM = 31,
    DXGI_FORMAT_R8G8B8A8_SINT = 32,
    DXGI_FORMAT_R16G16_TYPELESS = 33,
    DXGI_FORMAT_R16G16_FLOAT = 34,
    DXGI_FORMAT_R16G16_UNORM = 35,
    DXGI_FORMAT_R16G16_UINT = 36,
    DXGI_FORMAT_R16G16_SNORM = 37,
    DXGI_FORMAT_R16G16_SINT = 38,
    DXGI_FORMAT_R32_TYPELESS = 39,
    DXGI_FORMAT_D32_FLOAT = 40,
    DXGI_FORMAT_R32_FLOAT = 41,
    DXGI_FORMAT_R32_UINT = 42,
    DXGI_FORMAT_R32_SINT = 43,
    DXGI_FORMAT_R24G8_TYPELESS = 44,
    DXGI_FORMAT_D24_UNORM_S8_UINT = 45,
    DXGI_FORMAT_R24_UNORM_X8_TYPELESS = 46,
    DXGI_FORMAT_X24_TYPELESS_G8_UINT = 47,
    DXGI_FORMAT_R8G8_TYPELESS = 48,
    DXGI_FORMAT_R8G8_UNORM = 49,
    DXGI_FORMAT_R8G8_UINT = 50,
    DXGI_FORMAT_R8G8_SNORM = 51,
    DXGI_FORMAT_R8G8_SINT = 52,
    DXGI_FORMAT_R16_TYPELESS = 53,
    DXGI_FORMAT_R16_FLOAT = 54,
    DXGI_FORMAT_D16_UNORM = 55,
    DXGI_FORMAT_R16_UNORM = 56,
    DXGI_FORMAT_R16_UINT = 57,
    DXGI_FORMAT_R16_SNORM = 58,
    DXGI_FORMAT_R16_SINT = 59,
    DXGI_FORMAT_R8_TYPELESS = 60,
    DXGI_FORMAT_R8_UNORM = 61,
    DXGI_FORMAT_R8_UINT = 62,
    DXGI_FORMAT_R8_SNORM = 63,
    DXGI_FORMAT_R8_SINT = 64,
    DXGI_FORMAT_A8_UNORM = 65,
    DXGI_FORMAT_BC1_TYPELESS = 70,
    DXGI_FORMAT_BC1_UNORM = 71,
    DXGI_FORMAT_BC1_UNORM_SRGB = 72,
    DXGI_FORMAT_BC2_TYPELESS = 73,
    DXGI_FORMAT_BC2_UNORM = 74,
    DXGI_FORMAT_BC2_UNORM_SRGB = 75,
    DXGI_FORMAT_BC3_TYPELESS = 76,
    DXGI_FORMAT_BC3_UNORM = 77,
    DXGI_FORMAT_BC3_UNORM_SRGB = 78,
    DXGI_FORMAT_BC4_TYPELESS = 79,
    DXGI_FORMAT_BC4_UNORM = 80,
    DXGI_FORMAT_BC4_SNORM = 81,
    DXGI_FORMAT_BC5_TYPELESS = 82,
    DXGI_FORMAT_BC5_UNORM = 83,
    DXGI_FORMAT_BC5_SNORM = 84,
    DXGI_FORMAT_B5G6R5_UNORM = 85,
    DXGI_FORMAT_B5G5R5A1_UNORM = 86,
    DXGI_FORMAT_B8G8R8A8_UNORM = 87,
    DXGI_FORMAT_B8G8R8X8_UNORM = 88,
    DXGI_FORMAT_B8G8R8A8_TYPELESS = 90,
    DXGI_FORMAT_B8G8R8A8_UNORM_SRGB = 91,
    DXGI_FORMAT_B4G4R4A4_UNORM = 115,
    DXGI_FORMAT_FORCE_UINT = 0x7fffffff,
};

// ---- enumerations (values as the SDK's) ----

enum {
    D3D_DRIVER_TYPE_UNKNOWN = 0,
    D3D_DRIVER_TYPE_HARDWARE = 1,
    D3D_DRIVER_TYPE_WARP = 5,
    D3D_FEATURE_LEVEL_10_0 = 0xa000,
    D3D_FEATURE_LEVEL_10_1 = 0xa100,
    D3D_FEATURE_LEVEL_11_0 = 0xb000,
    D3D_FEATURE_LEVEL_11_1 = 0xb100,
    D3D11_SDK_VERSION = 7,
    D3D11_CREATE_DEVICE_SINGLETHREADED = 0x1,
    D3D11_CREATE_DEVICE_DEBUG = 0x2,
    D3D11_CREATE_DEVICE_BGRA_SUPPORT = 0x20,
};

enum {
    D3D11_USAGE_DEFAULT = 0,
    D3D11_USAGE_IMMUTABLE = 1,
    D3D11_USAGE_DYNAMIC = 2,
    D3D11_USAGE_STAGING = 3,
    D3D11_BIND_VERTEX_BUFFER = 0x1,
    D3D11_BIND_INDEX_BUFFER = 0x2,
    D3D11_BIND_CONSTANT_BUFFER = 0x4,
    D3D11_BIND_SHADER_RESOURCE = 0x8,
    D3D11_BIND_RENDER_TARGET = 0x20,
    D3D11_BIND_DEPTH_STENCIL = 0x40,
    D3D11_BIND_UNORDERED_ACCESS = 0x80,
    D3D11_CPU_ACCESS_WRITE = 0x10000,
    D3D11_CPU_ACCESS_READ = 0x20000,
    D3D11_RESOURCE_MISC_TEXTURECUBE = 0x4,
    D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS = 0x20,
    D3D11_MAP_READ = 1,
    D3D11_MAP_WRITE = 2,
    D3D11_MAP_READ_WRITE = 3,
    D3D11_MAP_WRITE_DISCARD = 4,
    D3D11_MAP_WRITE_NO_OVERWRITE = 5,
    D3D11_ASYNC_GETDATA_DONOTFLUSH = 0x1,
};

enum {
    D3D11_SRV_DIMENSION_BUFFER = 1,
    D3D11_SRV_DIMENSION_TEXTURE2D = 4,
    D3D11_SRV_DIMENSION_TEXTURE2DARRAY = 5,
    D3D11_SRV_DIMENSION_TEXTURE3D = 8,
    D3D11_SRV_DIMENSION_TEXTURECUBE = 9,
    D3D11_SRV_DIMENSION_BUFFEREX = 11,
    D3D11_BUFFEREX_SRV_FLAG_RAW = 0x1,
    D3D11_UAV_DIMENSION_BUFFER = 1,
    D3D11_UAV_DIMENSION_TEXTURE2D = 4,
    D3D11_UAV_DIMENSION_TEXTURE2DARRAY = 5,
    D3D11_UAV_DIMENSION_TEXTURE3D = 8,
    D3D11_BUFFER_UAV_FLAG_RAW = 0x1,
    D3D11_RTV_DIMENSION_TEXTURE2D = 4,
    D3D11_RTV_DIMENSION_TEXTURE2DARRAY = 5,
    D3D11_RTV_DIMENSION_TEXTURE3D = 8,
    D3D11_DSV_DIMENSION_TEXTURE2D = 3,
    D3D11_DSV_DIMENSION_TEXTURE2DARRAY = 4,
    D3D11_DSV_READ_ONLY_DEPTH = 0x1,
    D3D11_DSV_READ_ONLY_STENCIL = 0x2,
    D3D11_CLEAR_DEPTH = 0x1,
    D3D11_CLEAR_STENCIL = 0x2,
};

enum {
    D3D11_BLEND_ZERO = 1,
    D3D11_BLEND_ONE = 2,
    D3D11_BLEND_SRC_COLOR = 3,
    D3D11_BLEND_INV_SRC_COLOR = 4,
    D3D11_BLEND_SRC_ALPHA = 5,
    D3D11_BLEND_INV_SRC_ALPHA = 6,
    D3D11_BLEND_DEST_ALPHA = 7,
    D3D11_BLEND_INV_DEST_ALPHA = 8,
    D3D11_BLEND_DEST_COLOR = 9,
    D3D11_BLEND_INV_DEST_COLOR = 10,
    D3D11_BLEND_SRC_ALPHA_SAT = 11,
    D3D11_BLEND_BLEND_FACTOR = 14,
    D3D11_BLEND_INV_BLEND_FACTOR = 15,
    D3D11_BLEND_OP_ADD = 1, // SUBTRACT 2, REV_SUBTRACT 3, MIN 4, MAX 5 (Vulkan's order + 1)
    D3D11_COLOR_WRITE_ENABLE_ALL = 15,
    D3D11_FILL_WIREFRAME = 2,
    D3D11_FILL_SOLID = 3,
    D3D11_CULL_NONE = 1,
    D3D11_CULL_FRONT = 2,
    D3D11_CULL_BACK = 3,
    D3D11_DEPTH_WRITE_MASK_ZERO = 0,
    D3D11_DEPTH_WRITE_MASK_ALL = 1,
    D3D11_COMPARISON_NEVER = 1, // .. ALWAYS 8 (Vulkan's order + 1)
    D3D11_COMPARISON_ALWAYS = 8,
    D3D11_STENCIL_OP_KEEP = 1, // .. DECR 8 (Vulkan's order + 1)
    D3D11_STENCIL_OP_REPLACE = 3,
    D3D11_FILTER_ANISOTROPIC = 0x55,
    D3D11_FILTER_COMPARISON_ANISOTROPIC = 0xd5,
    D3D11_TEXTURE_ADDRESS_WRAP = 1, // MIRROR 2, CLAMP 3, BORDER 4, MIRROR_ONCE 5
    D3D11_QUERY_EVENT = 0,
    D3D11_QUERY_OCCLUSION = 1,
    D3D11_QUERY_TIMESTAMP = 2,
    D3D11_QUERY_TIMESTAMP_DISJOINT = 3,
};

enum {
    D3D11_PRIMITIVE_TOPOLOGY_POINTLIST = 1,
    D3D11_PRIMITIVE_TOPOLOGY_LINELIST = 2,
    D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP = 3,
    D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST = 4,
    D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP = 5,
    D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST = 33,
};

enum {
    D3D11_FORMAT_SUPPORT_SHADER_SAMPLE = 0x200,
    D3D11_FORMAT_SUPPORT_RENDER_TARGET = 0x4000,
    D3D11_FORMAT_SUPPORT_BLENDABLE = 0x8000,
    D3D11_FORMAT_SUPPORT_DEPTH_STENCIL = 0x10000,
    D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW = 0x2000000,
    D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS = 4,
};

enum {
    DXGI_USAGE_RENDER_TARGET_OUTPUT = 0x20,
    DXGI_SWAP_EFFECT_DISCARD = 0,
    DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL = 3,
    DXGI_SWAP_EFFECT_FLIP_DISCARD = 4,
    DXGI_SCALING_STRETCH = 0,
    DXGI_ALPHA_MODE_IGNORE = 3,
    DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING = 2048,
    DXGI_PRESENT_ALLOW_TEARING = 0x200,
    DXGI_MWA_NO_ALT_ENTER = 2,
    DXGI_FEATURE_PRESENT_ALLOW_TEARING = 0,
};

// ---- structures ----

struct DXGI_SAMPLE_DESC {
    UINT Count;
    UINT Quality;
};

struct D3D11_BUFFER_DESC {
    UINT ByteWidth;
    UINT Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
    UINT StructureByteStride;
};

struct D3D11_SUBRESOURCE_DATA {
    const void *pSysMem;
    UINT SysMemPitch;
    UINT SysMemSlicePitch;
};

struct D3D11_TEXTURE2D_DESC {
    UINT Width;
    UINT Height;
    UINT MipLevels;
    UINT ArraySize;
    DXGI_FORMAT Format;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
};

struct D3D11_TEXTURE3D_DESC {
    UINT Width;
    UINT Height;
    UINT Depth;
    UINT MipLevels;
    DXGI_FORMAT Format;
    UINT Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
};

struct D3D11_SHADER_RESOURCE_VIEW_DESC {
    DXGI_FORMAT Format;
    UINT ViewDimension;
    union {
        struct { UINT FirstElement, NumElements, Flags; } BufferEx;
        struct { UINT MostDetailedMip, MipLevels; } Texture2D;
        struct { UINT MostDetailedMip, MipLevels, FirstArraySlice, ArraySize; } Texture2DArray;
        struct { UINT MostDetailedMip, MipLevels; } Texture3D;
        struct { UINT MostDetailedMip, MipLevels; } TextureCube;
        UINT pad[4];
    };
};

struct D3D11_UNORDERED_ACCESS_VIEW_DESC {
    DXGI_FORMAT Format;
    UINT ViewDimension;
    union {
        struct { UINT FirstElement, NumElements, Flags; } Buffer;
        struct { UINT MipSlice; } Texture2D;
        struct { UINT MipSlice, FirstArraySlice, ArraySize; } Texture2DArray;
        struct { UINT MipSlice, FirstWSlice, WSize; } Texture3D;
    };
};

struct D3D11_RENDER_TARGET_VIEW_DESC {
    DXGI_FORMAT Format;
    UINT ViewDimension;
    union {
        struct { UINT MipSlice; } Texture2D;
        struct { UINT MipSlice, FirstArraySlice, ArraySize; } Texture2DArray;
        struct { UINT MipSlice, FirstWSlice, WSize; } Texture3D;
    };
};

struct D3D11_DEPTH_STENCIL_VIEW_DESC {
    DXGI_FORMAT Format;
    UINT ViewDimension;
    UINT Flags;
    union {
        struct { UINT MipSlice; } Texture2D;
        struct { UINT MipSlice, FirstArraySlice, ArraySize; } Texture2DArray;
    };
};

struct D3D11_RENDER_TARGET_BLEND_DESC {
    BOOL BlendEnable;
    UINT SrcBlend;
    UINT DestBlend;
    UINT BlendOp;
    UINT SrcBlendAlpha;
    UINT DestBlendAlpha;
    UINT BlendOpAlpha;
    UINT8 RenderTargetWriteMask;
};

struct D3D11_BLEND_DESC {
    BOOL AlphaToCoverageEnable;
    BOOL IndependentBlendEnable;
    D3D11_RENDER_TARGET_BLEND_DESC RenderTarget[8];
};

struct D3D11_DEPTH_STENCILOP_DESC {
    UINT StencilFailOp;
    UINT StencilDepthFailOp;
    UINT StencilPassOp;
    UINT StencilFunc;
};

struct D3D11_DEPTH_STENCIL_DESC {
    BOOL DepthEnable;
    UINT DepthWriteMask;
    UINT DepthFunc;
    BOOL StencilEnable;
    UINT8 StencilReadMask;
    UINT8 StencilWriteMask;
    D3D11_DEPTH_STENCILOP_DESC FrontFace;
    D3D11_DEPTH_STENCILOP_DESC BackFace;
};

struct D3D11_RASTERIZER_DESC {
    UINT FillMode;
    UINT CullMode;
    BOOL FrontCounterClockwise;
    INT DepthBias;
    FLOAT DepthBiasClamp;
    FLOAT SlopeScaledDepthBias;
    BOOL DepthClipEnable;
    BOOL ScissorEnable;
    BOOL MultisampleEnable;
    BOOL AntialiasedLineEnable;
};

struct D3D11_SAMPLER_DESC {
    UINT Filter;
    UINT AddressU;
    UINT AddressV;
    UINT AddressW;
    FLOAT MipLODBias;
    UINT MaxAnisotropy;
    UINT ComparisonFunc;
    FLOAT BorderColor[4];
    FLOAT MinLOD;
    FLOAT MaxLOD;
};

struct D3D11_QUERY_DESC {
    UINT Query;
    UINT MiscFlags;
};

struct D3D11_QUERY_DATA_TIMESTAMP_DISJOINT {
    UINT64 Frequency;
    BOOL Disjoint;
};

struct D3D11_MAPPED_SUBRESOURCE {
    void *pData;
    UINT RowPitch;
    UINT DepthPitch;
};

struct D3D11_VIEWPORT {
    FLOAT TopLeftX;
    FLOAT TopLeftY;
    FLOAT Width;
    FLOAT Height;
    FLOAT MinDepth;
    FLOAT MaxDepth;
};

struct D3D11_RECT {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

struct D3D11_BOX {
    UINT left;
    UINT top;
    UINT front;
    UINT right;
    UINT bottom;
    UINT back;
};

struct D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS {
    BOOL ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x;
};

struct DXGI_ADAPTER_DESC1 {
    WCHAR Description[128];
    UINT VendorId;
    UINT DeviceId;
    UINT SubSysId;
    UINT Revision;
    SIZE_T DedicatedVideoMemory;
    SIZE_T DedicatedSystemMemory;
    SIZE_T SharedSystemMemory;
    LUID AdapterLuid;
    UINT Flags;
};

struct DXGI_RATIONAL {
    UINT Numerator;
    UINT Denominator;
};

struct DXGI_MODE_DESC {
    UINT Width;
    UINT Height;
    DXGI_RATIONAL RefreshRate;
    DXGI_FORMAT Format;
    UINT ScanlineOrdering;
    UINT Scaling;
};

struct DXGI_SWAP_CHAIN_DESC {
    DXGI_MODE_DESC BufferDesc;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT BufferUsage;
    UINT BufferCount;
    HWND OutputWindow;
    BOOL Windowed;
    UINT SwapEffect;
    UINT Flags;
};

struct DXGI_SWAP_CHAIN_DESC1 {
    UINT Width;
    UINT Height;
    DXGI_FORMAT Format;
    BOOL Stereo;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT BufferUsage;
    UINT BufferCount;
    UINT Scaling;
    UINT SwapEffect;
    UINT AlphaMode;
    UINT Flags;
};

// ---- interfaces ----

struct IUnknownVtbl;
struct IUnknown {
    const IUnknownVtbl *lpVtbl;
};
struct IUnknownVtbl {
    HRESULT(D3D11_MINI_STDCALL *QueryInterface)(IUnknown *This, REFIID riid, void **object);
    UINT(D3D11_MINI_STDCALL *AddRef)(IUnknown *This);
    UINT(D3D11_MINI_STDCALL *Release)(IUnknown *This);
};

// objects the backend only makes, binds and releases
typedef IUnknown ID3D11Resource;
typedef IUnknown ID3D11Buffer;
typedef IUnknown ID3D11Texture2D;
typedef IUnknown ID3D11Texture3D;
typedef IUnknown ID3D11ShaderResourceView;
typedef IUnknown ID3D11UnorderedAccessView;
typedef IUnknown ID3D11RenderTargetView;
typedef IUnknown ID3D11DepthStencilView;
typedef IUnknown ID3D11VertexShader;
typedef IUnknown ID3D11GeometryShader;
typedef IUnknown ID3D11PixelShader;
typedef IUnknown ID3D11HullShader;
typedef IUnknown ID3D11DomainShader;
typedef IUnknown ID3D11ComputeShader;
typedef IUnknown ID3D11BlendState;
typedef IUnknown ID3D11DepthStencilState;
typedef IUnknown ID3D11RasterizerState;
typedef IUnknown ID3D11SamplerState;
typedef IUnknown ID3D11Query;

#define D3D11_MINI_INTERFACE(name)                                                                                     \
    struct name##Vtbl;                                                                                                 \
    struct name {                                                                                                      \
        const struct name##Vtbl *lpVtbl;                                                                               \
    };
D3D11_MINI_INTERFACE(ID3D11Device)
D3D11_MINI_INTERFACE(ID3D11DeviceContext)
D3D11_MINI_INTERFACE(IDXGIDevice)
D3D11_MINI_INTERFACE(IDXGIAdapter1)
D3D11_MINI_INTERFACE(IDXGIFactory5)
D3D11_MINI_INTERFACE(IDXGISwapChain1)

#define D3D11_MINI_IUNKNOWN_SLOT(self, name) D3D11_MINI_IUNKNOWN_##name(self)
#define D3D11_MINI_IUNKNOWN_QueryInterface(self) HRESULT(D3D11_MINI_STDCALL *QueryInterface)(self * This, REFIID riid, void **object);
#define D3D11_MINI_IUNKNOWN_AddRef(self) UINT(D3D11_MINI_STDCALL *AddRef)(self * This);
#define D3D11_MINI_IUNKNOWN_Release(self) UINT(D3D11_MINI_STDCALL *Release)(self * This);

struct ID3D11DeviceVtbl {
    D3D11_MINI_IUNKNOWN_SLOT(ID3D11Device, QueryInterface)
    D3D11_MINI_IUNKNOWN_SLOT(ID3D11Device, AddRef)
    D3D11_MINI_IUNKNOWN_SLOT(ID3D11Device, Release)
    HRESULT (D3D11_MINI_STDCALL *CreateBuffer)(ID3D11Device *This, const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *data, ID3D11Buffer **out);
    d3d11_unused_method CreateTexture1D;
    HRESULT (D3D11_MINI_STDCALL *CreateTexture2D)(ID3D11Device *This, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *data, ID3D11Texture2D **out);
    HRESULT (D3D11_MINI_STDCALL *CreateTexture3D)(ID3D11Device *This, const D3D11_TEXTURE3D_DESC *desc, const D3D11_SUBRESOURCE_DATA *data, ID3D11Texture3D **out);
    HRESULT (D3D11_MINI_STDCALL *CreateShaderResourceView)(ID3D11Device *This, ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC *desc, ID3D11ShaderResourceView **out);
    HRESULT (D3D11_MINI_STDCALL *CreateUnorderedAccessView)(ID3D11Device *This, ID3D11Resource *resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc, ID3D11UnorderedAccessView **out);
    HRESULT (D3D11_MINI_STDCALL *CreateRenderTargetView)(ID3D11Device *This, ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC *desc, ID3D11RenderTargetView **out);
    HRESULT (D3D11_MINI_STDCALL *CreateDepthStencilView)(ID3D11Device *This, ID3D11Resource *resource, const D3D11_DEPTH_STENCIL_VIEW_DESC *desc, ID3D11DepthStencilView **out);
    d3d11_unused_method CreateInputLayout;
    HRESULT (D3D11_MINI_STDCALL *CreateVertexShader)(ID3D11Device *This, const void *code, SIZE_T size, void *linkage, ID3D11VertexShader **out);
    HRESULT (D3D11_MINI_STDCALL *CreateGeometryShader)(ID3D11Device *This, const void *code, SIZE_T size, void *linkage, ID3D11GeometryShader **out);
    d3d11_unused_method CreateGeometryShaderWithStreamOutput;
    HRESULT (D3D11_MINI_STDCALL *CreatePixelShader)(ID3D11Device *This, const void *code, SIZE_T size, void *linkage, ID3D11PixelShader **out);
    HRESULT (D3D11_MINI_STDCALL *CreateHullShader)(ID3D11Device *This, const void *code, SIZE_T size, void *linkage, ID3D11HullShader **out);
    HRESULT (D3D11_MINI_STDCALL *CreateDomainShader)(ID3D11Device *This, const void *code, SIZE_T size, void *linkage, ID3D11DomainShader **out);
    HRESULT (D3D11_MINI_STDCALL *CreateComputeShader)(ID3D11Device *This, const void *code, SIZE_T size, void *linkage, ID3D11ComputeShader **out);
    d3d11_unused_method CreateClassLinkage;
    HRESULT (D3D11_MINI_STDCALL *CreateBlendState)(ID3D11Device *This, const D3D11_BLEND_DESC *desc, ID3D11BlendState **out);
    HRESULT (D3D11_MINI_STDCALL *CreateDepthStencilState)(ID3D11Device *This, const D3D11_DEPTH_STENCIL_DESC *desc, ID3D11DepthStencilState **out);
    HRESULT (D3D11_MINI_STDCALL *CreateRasterizerState)(ID3D11Device *This, const D3D11_RASTERIZER_DESC *desc, ID3D11RasterizerState **out);
    HRESULT (D3D11_MINI_STDCALL *CreateSamplerState)(ID3D11Device *This, const D3D11_SAMPLER_DESC *desc, ID3D11SamplerState **out);
    HRESULT (D3D11_MINI_STDCALL *CreateQuery)(ID3D11Device *This, const D3D11_QUERY_DESC *desc, ID3D11Query **out);
    d3d11_unused_method CreatePredicate;
    d3d11_unused_method CreateCounter;
    d3d11_unused_method CreateDeferredContext;
    d3d11_unused_method OpenSharedResource;
    HRESULT (D3D11_MINI_STDCALL *CheckFormatSupport)(ID3D11Device *This, DXGI_FORMAT format, UINT *support);
    d3d11_unused_method CheckMultisampleQualityLevels;
    d3d11_unused_method CheckCounterInfo;
    d3d11_unused_method CheckCounter;
    HRESULT (D3D11_MINI_STDCALL *CheckFeatureSupport)(ID3D11Device *This, UINT feature, void *data, UINT size);
    d3d11_unused_method GetPrivateData;
    d3d11_unused_method SetPrivateData;
    d3d11_unused_method SetPrivateDataInterface;
    UINT (D3D11_MINI_STDCALL *GetFeatureLevel)(ID3D11Device *This);
    d3d11_unused_method GetCreationFlags;
    HRESULT (D3D11_MINI_STDCALL *GetDeviceRemovedReason)(ID3D11Device *This);
    void (D3D11_MINI_STDCALL *GetImmediateContext)(ID3D11Device *This, ID3D11DeviceContext **out);
    d3d11_unused_method SetExceptionMode;
    d3d11_unused_method GetExceptionMode;
};
static_assert(sizeof(ID3D11DeviceVtbl) == 43 * sizeof(void *), "ID3D11Device: 43 slots");

struct ID3D11DeviceContextVtbl {
    D3D11_MINI_IUNKNOWN_SLOT(ID3D11DeviceContext, QueryInterface)
    D3D11_MINI_IUNKNOWN_SLOT(ID3D11DeviceContext, AddRef)
    D3D11_MINI_IUNKNOWN_SLOT(ID3D11DeviceContext, Release)
    d3d11_unused_method GetDevice;
    d3d11_unused_method GetPrivateData;
    d3d11_unused_method SetPrivateData;
    d3d11_unused_method SetPrivateDataInterface;
    void (D3D11_MINI_STDCALL *VSSetConstantBuffers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11Buffer *const *buffers);
    void (D3D11_MINI_STDCALL *PSSetShaderResources)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11ShaderResourceView *const *views);
    void (D3D11_MINI_STDCALL *PSSetShader)(ID3D11DeviceContext *This, ID3D11PixelShader *shader, void *const *instances, UINT count);
    void (D3D11_MINI_STDCALL *PSSetSamplers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11SamplerState *const *samplers);
    void (D3D11_MINI_STDCALL *VSSetShader)(ID3D11DeviceContext *This, ID3D11VertexShader *shader, void *const *instances, UINT count);
    void (D3D11_MINI_STDCALL *DrawIndexed)(ID3D11DeviceContext *This, UINT index_count, UINT first_index, INT base_vertex);
    void (D3D11_MINI_STDCALL *Draw)(ID3D11DeviceContext *This, UINT vertex_count, UINT first_vertex);
    HRESULT (D3D11_MINI_STDCALL *Map)(ID3D11DeviceContext *This, ID3D11Resource *resource, UINT subresource, UINT type, UINT flags, D3D11_MAPPED_SUBRESOURCE *out);
    void (D3D11_MINI_STDCALL *Unmap)(ID3D11DeviceContext *This, ID3D11Resource *resource, UINT subresource);
    void (D3D11_MINI_STDCALL *PSSetConstantBuffers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11Buffer *const *buffers);
    void (D3D11_MINI_STDCALL *IASetInputLayout)(ID3D11DeviceContext *This, void *layout);
    void (D3D11_MINI_STDCALL *IASetVertexBuffers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *strides, const UINT *offsets);
    void (D3D11_MINI_STDCALL *IASetIndexBuffer)(ID3D11DeviceContext *This, ID3D11Buffer *buffer, DXGI_FORMAT format, UINT offset);
    void (D3D11_MINI_STDCALL *DrawIndexedInstanced)(ID3D11DeviceContext *This, UINT index_count, UINT instance_count, UINT first_index, INT base_vertex, UINT first_instance);
    void (D3D11_MINI_STDCALL *DrawInstanced)(ID3D11DeviceContext *This, UINT vertex_count, UINT instance_count, UINT first_vertex, UINT first_instance);
    void (D3D11_MINI_STDCALL *GSSetConstantBuffers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11Buffer *const *buffers);
    void (D3D11_MINI_STDCALL *GSSetShader)(ID3D11DeviceContext *This, ID3D11GeometryShader *shader, void *const *instances, UINT count);
    void (D3D11_MINI_STDCALL *IASetPrimitiveTopology)(ID3D11DeviceContext *This, UINT topology);
    void (D3D11_MINI_STDCALL *VSSetShaderResources)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11ShaderResourceView *const *views);
    void (D3D11_MINI_STDCALL *VSSetSamplers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11SamplerState *const *samplers);
    void (D3D11_MINI_STDCALL *Begin)(ID3D11DeviceContext *This, ID3D11Query *query);
    void (D3D11_MINI_STDCALL *End)(ID3D11DeviceContext *This, ID3D11Query *query);
    HRESULT (D3D11_MINI_STDCALL *GetData)(ID3D11DeviceContext *This, ID3D11Query *query, void *data, UINT size, UINT flags);
    d3d11_unused_method SetPredication;
    d3d11_unused_method GSSetShaderResources;
    d3d11_unused_method GSSetSamplers;
    void (D3D11_MINI_STDCALL *OMSetRenderTargets)(ID3D11DeviceContext *This, UINT count, ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth);
    void (D3D11_MINI_STDCALL *OMSetRenderTargetsAndUnorderedAccessViews)(ID3D11DeviceContext *This, UINT count, ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth, UINT uav_start, UINT uav_count, ID3D11UnorderedAccessView *const *uavs, const UINT *initial_counts);
    void (D3D11_MINI_STDCALL *OMSetBlendState)(ID3D11DeviceContext *This, ID3D11BlendState *state, const FLOAT factor[4], UINT sample_mask);
    void (D3D11_MINI_STDCALL *OMSetDepthStencilState)(ID3D11DeviceContext *This, ID3D11DepthStencilState *state, UINT stencil_ref);
    d3d11_unused_method SOSetTargets;
    d3d11_unused_method DrawAuto;
    d3d11_unused_method DrawIndexedInstancedIndirect;
    d3d11_unused_method DrawInstancedIndirect;
    void (D3D11_MINI_STDCALL *Dispatch)(ID3D11DeviceContext *This, UINT x, UINT y, UINT z);
    d3d11_unused_method DispatchIndirect;
    void (D3D11_MINI_STDCALL *RSSetState)(ID3D11DeviceContext *This, ID3D11RasterizerState *state);
    void (D3D11_MINI_STDCALL *RSSetViewports)(ID3D11DeviceContext *This, UINT count, const D3D11_VIEWPORT *viewports);
    void (D3D11_MINI_STDCALL *RSSetScissorRects)(ID3D11DeviceContext *This, UINT count, const D3D11_RECT *rects);
    void (D3D11_MINI_STDCALL *CopySubresourceRegion)(ID3D11DeviceContext *This, ID3D11Resource *destination, UINT destination_subresource, UINT x, UINT y, UINT z, ID3D11Resource *source, UINT source_subresource, const D3D11_BOX *box);
    void (D3D11_MINI_STDCALL *CopyResource)(ID3D11DeviceContext *This, ID3D11Resource *destination, ID3D11Resource *source);
    void (D3D11_MINI_STDCALL *UpdateSubresource)(ID3D11DeviceContext *This, ID3D11Resource *destination, UINT subresource, const D3D11_BOX *box, const void *data, UINT row_pitch, UINT depth_pitch);
    d3d11_unused_method CopyStructureCount;
    void (D3D11_MINI_STDCALL *ClearRenderTargetView)(ID3D11DeviceContext *This, ID3D11RenderTargetView *view, const FLOAT color[4]);
    d3d11_unused_method ClearUnorderedAccessViewUint;
    d3d11_unused_method ClearUnorderedAccessViewFloat;
    void (D3D11_MINI_STDCALL *ClearDepthStencilView)(ID3D11DeviceContext *This, ID3D11DepthStencilView *view, UINT flags, FLOAT depth, UINT8 stencil);
    d3d11_unused_method GenerateMips;
    d3d11_unused_method SetResourceMinLOD;
    d3d11_unused_method GetResourceMinLOD;
    d3d11_unused_method ResolveSubresource;
    d3d11_unused_method ExecuteCommandList;
    d3d11_unused_method HSSetShaderResources;
    void (D3D11_MINI_STDCALL *HSSetShader)(ID3D11DeviceContext *This, ID3D11HullShader *shader, void *const *instances, UINT count);
    d3d11_unused_method HSSetSamplers;
    void (D3D11_MINI_STDCALL *HSSetConstantBuffers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11Buffer *const *buffers);
    void (D3D11_MINI_STDCALL *DSSetShaderResources)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11ShaderResourceView *const *views);
    void (D3D11_MINI_STDCALL *DSSetShader)(ID3D11DeviceContext *This, ID3D11DomainShader *shader, void *const *instances, UINT count);
    void (D3D11_MINI_STDCALL *DSSetSamplers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11SamplerState *const *samplers);
    void (D3D11_MINI_STDCALL *DSSetConstantBuffers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11Buffer *const *buffers);
    void (D3D11_MINI_STDCALL *CSSetShaderResources)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11ShaderResourceView *const *views);
    void (D3D11_MINI_STDCALL *CSSetUnorderedAccessViews)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11UnorderedAccessView *const *uavs, const UINT *initial_counts);
    void (D3D11_MINI_STDCALL *CSSetShader)(ID3D11DeviceContext *This, ID3D11ComputeShader *shader, void *const *instances, UINT count);
    void (D3D11_MINI_STDCALL *CSSetSamplers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11SamplerState *const *samplers);
    void (D3D11_MINI_STDCALL *CSSetConstantBuffers)(ID3D11DeviceContext *This, UINT start, UINT count, ID3D11Buffer *const *buffers);
    d3d11_unused_method VSGetConstantBuffers;
    d3d11_unused_method PSGetShaderResources;
    d3d11_unused_method PSGetShader;
    d3d11_unused_method PSGetSamplers;
    d3d11_unused_method VSGetShader;
    d3d11_unused_method PSGetConstantBuffers;
    d3d11_unused_method IAGetInputLayout;
    d3d11_unused_method IAGetVertexBuffers;
    d3d11_unused_method IAGetIndexBuffer;
    d3d11_unused_method GSGetConstantBuffers;
    d3d11_unused_method GSGetShader;
    d3d11_unused_method IAGetPrimitiveTopology;
    d3d11_unused_method VSGetShaderResources;
    d3d11_unused_method VSGetSamplers;
    d3d11_unused_method GetPredication;
    d3d11_unused_method GSGetShaderResources;
    d3d11_unused_method GSGetSamplers;
    d3d11_unused_method OMGetRenderTargets;
    d3d11_unused_method OMGetRenderTargetsAndUnorderedAccessViews;
    d3d11_unused_method OMGetBlendState;
    d3d11_unused_method OMGetDepthStencilState;
    d3d11_unused_method SOGetTargets;
    d3d11_unused_method RSGetState;
    d3d11_unused_method RSGetViewports;
    d3d11_unused_method RSGetScissorRects;
    d3d11_unused_method HSGetShaderResources;
    d3d11_unused_method HSGetShader;
    d3d11_unused_method HSGetSamplers;
    d3d11_unused_method HSGetConstantBuffers;
    d3d11_unused_method DSGetShaderResources;
    d3d11_unused_method DSGetShader;
    d3d11_unused_method DSGetSamplers;
    d3d11_unused_method DSGetConstantBuffers;
    d3d11_unused_method CSGetShaderResources;
    d3d11_unused_method CSGetUnorderedAccessViews;
    d3d11_unused_method CSGetShader;
    d3d11_unused_method CSGetSamplers;
    d3d11_unused_method CSGetConstantBuffers;
    void (D3D11_MINI_STDCALL *ClearState)(ID3D11DeviceContext *This);
    void (D3D11_MINI_STDCALL *Flush)(ID3D11DeviceContext *This);
    d3d11_unused_method GetType;
    d3d11_unused_method GetContextFlags;
    d3d11_unused_method FinishCommandList;
};
static_assert(sizeof(ID3D11DeviceContextVtbl) == 115 * sizeof(void *), "ID3D11DeviceContext: 115 slots");

struct IDXGIDeviceVtbl {
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIDevice, QueryInterface)
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIDevice, AddRef)
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIDevice, Release)
    d3d11_unused_method SetPrivateData;
    d3d11_unused_method SetPrivateDataInterface;
    d3d11_unused_method GetPrivateData;
    d3d11_unused_method GetParent;
    HRESULT (D3D11_MINI_STDCALL *GetAdapter)(IDXGIDevice *This, IDXGIAdapter1 **adapter);
    d3d11_unused_method CreateSurface;
    d3d11_unused_method QueryResourceResidency;
    HRESULT (D3D11_MINI_STDCALL *SetGPUThreadPriority)(IDXGIDevice *This, INT priority);
    d3d11_unused_method GetGPUThreadPriority;
};
static_assert(sizeof(IDXGIDeviceVtbl) == 12 * sizeof(void *), "IDXGIDevice: 12 slots");

struct IDXGIAdapter1Vtbl {
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIAdapter1, QueryInterface)
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIAdapter1, AddRef)
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIAdapter1, Release)
    d3d11_unused_method SetPrivateData;
    d3d11_unused_method SetPrivateDataInterface;
    d3d11_unused_method GetPrivateData;
    HRESULT (D3D11_MINI_STDCALL *GetParent)(IDXGIAdapter1 *This, REFIID riid, void **parent);
    d3d11_unused_method EnumOutputs;
    d3d11_unused_method GetDesc;
    d3d11_unused_method CheckInterfaceSupport;
    HRESULT (D3D11_MINI_STDCALL *GetDesc1)(IDXGIAdapter1 *This, DXGI_ADAPTER_DESC1 *desc);
};
static_assert(sizeof(IDXGIAdapter1Vtbl) == 11 * sizeof(void *), "IDXGIAdapter1: 11 slots");

struct IDXGIFactory5Vtbl {
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIFactory5, QueryInterface)
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIFactory5, AddRef)
    D3D11_MINI_IUNKNOWN_SLOT(IDXGIFactory5, Release)
    d3d11_unused_method SetPrivateData;
    d3d11_unused_method SetPrivateDataInterface;
    d3d11_unused_method GetPrivateData;
    d3d11_unused_method GetParent;
    d3d11_unused_method EnumAdapters;
    HRESULT (D3D11_MINI_STDCALL *MakeWindowAssociation)(IDXGIFactory5 *This, HWND window, UINT flags);
    d3d11_unused_method GetWindowAssociation;
    HRESULT (D3D11_MINI_STDCALL *CreateSwapChain)(IDXGIFactory5 *This, IUnknown *device, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain1 **out);
    d3d11_unused_method CreateSoftwareAdapter;
    HRESULT (D3D11_MINI_STDCALL *EnumAdapters1)(IDXGIFactory5 *This, UINT index, IDXGIAdapter1 **adapter);
    d3d11_unused_method IsCurrent;
    d3d11_unused_method IsWindowedStereoEnabled;
    HRESULT (D3D11_MINI_STDCALL *CreateSwapChainForHwnd)(IDXGIFactory5 *This, IUnknown *device, HWND window, const DXGI_SWAP_CHAIN_DESC1 *desc, const void *fullscreen, void *output, IDXGISwapChain1 **out);
    d3d11_unused_method CreateSwapChainForCoreWindow;
    d3d11_unused_method GetSharedResourceAdapterLuid;
    d3d11_unused_method RegisterStereoStatusWindow;
    d3d11_unused_method RegisterStereoStatusEvent;
    d3d11_unused_method UnregisterStereoStatus;
    d3d11_unused_method RegisterOcclusionStatusWindow;
    d3d11_unused_method RegisterOcclusionStatusEvent;
    d3d11_unused_method UnregisterOcclusionStatus;
    d3d11_unused_method CreateSwapChainForComposition;
    d3d11_unused_method GetCreationFlags;
    d3d11_unused_method EnumAdapterByLuid;
    d3d11_unused_method EnumWarpAdapter;
    HRESULT (D3D11_MINI_STDCALL *CheckFeatureSupport)(IDXGIFactory5 *This, UINT feature, void *data, UINT size);
};
static_assert(sizeof(IDXGIFactory5Vtbl) == 29 * sizeof(void *), "IDXGIFactory5: 29 slots");

struct IDXGISwapChain1Vtbl {
    D3D11_MINI_IUNKNOWN_SLOT(IDXGISwapChain1, QueryInterface)
    D3D11_MINI_IUNKNOWN_SLOT(IDXGISwapChain1, AddRef)
    D3D11_MINI_IUNKNOWN_SLOT(IDXGISwapChain1, Release)
    d3d11_unused_method SetPrivateData;
    d3d11_unused_method SetPrivateDataInterface;
    d3d11_unused_method GetPrivateData;
    d3d11_unused_method GetParent;
    d3d11_unused_method GetDevice;
    HRESULT (D3D11_MINI_STDCALL *Present)(IDXGISwapChain1 *This, UINT sync_interval, UINT flags);
    HRESULT (D3D11_MINI_STDCALL *GetBuffer)(IDXGISwapChain1 *This, UINT index, REFIID riid, void **surface);
    d3d11_unused_method SetFullscreenState;
    d3d11_unused_method GetFullscreenState;
    d3d11_unused_method GetDesc;
    HRESULT (D3D11_MINI_STDCALL *ResizeBuffers)(IDXGISwapChain1 *This, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags);
    d3d11_unused_method ResizeTarget;
    d3d11_unused_method GetContainingOutput;
    d3d11_unused_method GetFrameStatistics;
    d3d11_unused_method GetLastPresentCount;
    d3d11_unused_method GetDesc1;
    d3d11_unused_method GetFullscreenDesc;
    d3d11_unused_method GetHwnd;
    d3d11_unused_method GetCoreWindow;
    d3d11_unused_method Present1;
    d3d11_unused_method IsTemporaryMonoSupported;
    d3d11_unused_method GetRestrictToOutput;
    d3d11_unused_method SetBackgroundColor;
    d3d11_unused_method GetBackgroundColor;
    d3d11_unused_method SetRotation;
    d3d11_unused_method GetRotation;
};
static_assert(sizeof(IDXGISwapChain1Vtbl) == 29 * sizeof(void *), "IDXGISwapChain1: 29 slots");

typedef HRESULT(D3D11_MINI_STDCALL *PFN_D3D11_CREATE_DEVICE)(IDXGIAdapter1 *adapter, UINT driver_type, void *software,
                                                             UINT flags, const UINT *feature_levels, UINT levels,
                                                             UINT sdk_version, ID3D11Device **device,
                                                             UINT *feature_level, ID3D11DeviceContext **context);

} // namespace d3d11

#endif
