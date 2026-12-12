// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#include "mgpu_cocos_renderer.h"

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
    #define NOMINMAX
#endif
#include <windows.h>

// The same order of the D3D12 headers as mgpu_ui_layer.cpp.
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "nau/3d/dag_3dConst_base.h"
#include "nau/3d/dag_texFlags.h"
#include "nau/3d/ui_draw_frame.h"
#include "nau/directx/d3dx12.h"

namespace nau::mgpu::ui_layer
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using nau::ui::DrawCommandType;

        constexpr DXGI_FORMAT kLayerFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

        // Root parameters of the cocos shaders (ui/src/shaders): constants b1, textures t0.., samplers s0...
        constexpr UINT kRootConstants = 0;
        constexpr UINT kRootTextures = 1;
        constexpr UINT kRootSamplers = 2;
        constexpr UINT kTextureSlots = nau::ui::DrawMaxTextures;

        // Mip generation (Nau's generateMips): every level is drawn from the one above with a linear sampler.
        const char kMipShader[] = R"(
Texture2D source : register(t0);
SamplerState linearClamp : register(s0);
struct Vertex
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};
Vertex VSMain(uint id : SV_VertexID)
{
    Vertex result;
    result.uv = float2((id << 1) & 2, id & 2);
    result.position = float4(result.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return result;
}
float4 PSMain(Vertex input) : SV_Target
{
    return source.SampleLevel(linearClamp, input.uv, 0);
}
)";

        std::atomic<uint64_t> g_sessions{0};

        void check(const HRESULT result, const char* operation)
        {
            if (FAILED(result))
            {
                char message[200];
                std::snprintf(message, sizeof(message), "cocos on GPU1: %s failed (0x%08X)", operation,
                              static_cast<unsigned>(result));
                throw std::runtime_error(message);
            }
        }

        constexpr size_t alignUp(const size_t value, const size_t alignment)
        {
            return (value + alignment - 1) / alignment * alignment;
        }

        ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* target)
        {
            ComPtr<ID3DBlob> code;
            ComPtr<ID3DBlob> errors;
            const HRESULT result = D3DCompile(source, std::strlen(source), "cocos_mips", nullptr, nullptr, entry, target,
                                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
            if (FAILED(result))
            {
                const std::string details = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no details";
                throw std::runtime_error(std::string("cocos on GPU1: shader ") + entry + " compilation failed: " + details);
            }
            return code;
        }

        // ---- Formats: TEXFMT as drv3d_DX12 maps it (format_store.cpp) ----

        enum class Expand : uint8_t
        {
            None,
            B4G4R4A4,
            B5G6R5,
            B5G5R5A1
        };

        struct Format
        {
            DXGI_FORMAT resource = DXGI_FORMAT_UNKNOWN;
            DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN; // shader resource and render target view
            DXGI_FORMAT depthView = DXGI_FORMAT_UNKNOWN;
            uint32_t sourceBytes = 0; // per pixel in the frame (GPU0's format)
            uint32_t bytes = 0;       // per pixel of the resource
            Expand expand = Expand::None;
            bool depth = false;
        };

        Format nauFormat(const uint32_t texfmt)
        {
            const auto color = [](DXGI_FORMAT format, uint32_t bytes, Expand expand = Expand::None)
            {
                Format result;
                result.resource = result.view = format;
                result.sourceBytes = result.bytes = bytes;
                result.expand = expand;
                return result;
            };
            switch (texfmt)
            {
                case TEXFMT_R8G8B8A8:
                    return color(DXGI_FORMAT_R8G8B8A8_UNORM, 4);
                case TEXFMT_A8R8G8B8:
                    return color(DXGI_FORMAT_B8G8R8A8_UNORM, 4);
                case TEXFMT_A4R4G4B4:
                    return color(DXGI_FORMAT_B4G4R4A4_UNORM, 2, Expand::B4G4R4A4);
                case TEXFMT_R5G6B5:
                    return color(DXGI_FORMAT_B5G6R5_UNORM, 2, Expand::B5G6R5);
                case TEXFMT_A1R5G5B5:
                    return color(DXGI_FORMAT_B5G5R5A1_UNORM, 2, Expand::B5G5R5A1);
                case TEXFMT_A8:
                    return color(DXGI_FORMAT_A8_UNORM, 1);
                case TEXFMT_R8:
                    return color(DXGI_FORMAT_R8_UNORM, 1);
                case TEXFMT_R8G8:
                    return color(DXGI_FORMAT_R8G8_UNORM, 2);
                case TEXFMT_DEPTH24:
                {
                    Format result;
                    result.resource = DXGI_FORMAT_R24G8_TYPELESS;
                    result.view = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                    result.depthView = DXGI_FORMAT_D24_UNORM_S8_UINT;
                    result.sourceBytes = result.bytes = 4;
                    result.depth = true;
                    return result;
                }
                default:
                    break;
            }
            char message[96];
            std::snprintf(message, sizeof(message), "cocos on GPU1: texture format 0x%08X is not supported", texfmt);
            throw std::runtime_error(message);
        }

        // 16-bit pixels of an optional DXGI format as R8G8B8A8 (UNORM: the same values the sampler would return).
        void expandPixels(const Expand expand, const uint8_t* source, uint8_t* target, const uint32_t count)
        {
            const auto scale = [](uint32_t value, uint32_t max)
            {
                return uint8_t((value * 255 + max / 2) / max);
            };
            for (uint32_t i = 0; i < count; ++i)
            {
                uint16_t v;
                std::memcpy(&v, source + i * 2, 2);
                uint8_t* out = target + i * 4;
                switch (expand)
                {
                    case Expand::B4G4R4A4:
                        out[0] = scale((v >> 8) & 0xF, 15);
                        out[1] = scale((v >> 4) & 0xF, 15);
                        out[2] = scale(v & 0xF, 15);
                        out[3] = scale(v >> 12, 15);
                        break;
                    case Expand::B5G6R5:
                        out[0] = scale(v >> 11, 31);
                        out[1] = scale((v >> 5) & 0x3F, 63);
                        out[2] = scale(v & 0x1F, 31);
                        out[3] = 255;
                        break;
                    case Expand::B5G5R5A1:
                        out[0] = scale((v >> 10) & 0x1F, 31);
                        out[1] = scale((v >> 5) & 0x1F, 31);
                        out[2] = scale(v & 0x1F, 31);
                        out[3] = (v >> 15) ? 255 : 0;
                        break;
                    default:
                        break;
                }
            }
        }

        DXGI_FORMAT vertexFormat(const uint32_t vsdt)
        {
            // drv3d_DX12 device.cpp VSDTToDXGIFormat.
            switch (vsdt)
            {
                case VSDT_FLOAT1:
                    return DXGI_FORMAT_R32_FLOAT;
                case VSDT_FLOAT2:
                    return DXGI_FORMAT_R32G32_FLOAT;
                case VSDT_FLOAT3:
                    return DXGI_FORMAT_R32G32B32_FLOAT;
                case VSDT_FLOAT4:
                    return DXGI_FORMAT_R32G32B32A32_FLOAT;
                case VSDT_INT1:
                    return DXGI_FORMAT_R32_SINT;
                case VSDT_INT2:
                    return DXGI_FORMAT_R32G32_SINT;
                case VSDT_INT3:
                    return DXGI_FORMAT_R32G32B32_SINT;
                case VSDT_INT4:
                    return DXGI_FORMAT_R32G32B32A32_SINT;
                case VSDT_UINT1:
                    return DXGI_FORMAT_R32_UINT;
                case VSDT_UINT2:
                    return DXGI_FORMAT_R32G32_UINT;
                case VSDT_UINT3:
                    return DXGI_FORMAT_R32G32B32_UINT;
                case VSDT_UINT4:
                    return DXGI_FORMAT_R32G32B32A32_UINT;
                case VSDT_E3DCOLOR:
                    return DXGI_FORMAT_B8G8R8A8_UNORM;
                case VSDT_UBYTE4:
                    return DXGI_FORMAT_R8G8B8A8_UINT;
                default:
                    throw std::runtime_error("cocos on GPU1: unexpected vertex element type");
            }
        }

        D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType(const uint32_t primitive)
        {
            switch (primitive)
            {
                case PRIM_POINTLIST:
                    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
                case PRIM_LINELIST:
                case PRIM_LINESTRIP:
                    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
                default:
                    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            }
        }

        // drv3d_DX12 sampler_state.h (SamplerState::fromSamplerInfo + asDesc).
        D3D12_SAMPLER_DESC samplerDesc(const d3d::SamplerInfo& info)
        {
            const auto filter = [](d3d::FilterMode mode)
            {
                return mode == d3d::FilterMode::Point || mode == d3d::FilterMode::Disabled ? D3D12_FILTER_TYPE_POINT
                                                                                          : D3D12_FILTER_TYPE_LINEAR;
            };
            const D3D12_FILTER_TYPE mip = info.mip_map_mode == d3d::MipMapMode::Point ||
                                                  info.mip_map_mode == d3d::MipMapMode::Disabled
                                              ? D3D12_FILTER_TYPE_POINT
                                              : D3D12_FILTER_TYPE_LINEAR;
            const int anisoExponent = info.anisotropic_max == 0.f ? 0 : std::clamp(std::ilogb(std::fabs(info.anisotropic_max)), 0, 4);
            const auto reduction = info.isCompare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;

            D3D12_SAMPLER_DESC desc = {};
            desc.MaxAnisotropy = 1u << anisoExponent;
            desc.Filter = desc.MaxAnisotropy > 1 ? D3D12_ENCODE_ANISOTROPIC_FILTER(reduction)
                                                 : D3D12_ENCODE_BASIC_FILTER(filter(info.filter_min_mode),
                                                                             filter(info.filter_mag_mode), mip, reduction);
            desc.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(info.address_mode_u);
            desc.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(info.address_mode_v);
            desc.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(info.address_mode_w);
            desc.MipLODBias = info.mip_map_bias;
            desc.ComparisonFunc = info.isCompare ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_ALWAYS;
            desc.MinLOD = 0;
            desc.MaxLOD = FLT_MAX;
            const auto& border = info.border_color;
            const float rgb = (border.r || border.g || border.b) ? 1.f : 0.f;
            desc.BorderColor[0] = desc.BorderColor[1] = desc.BorderColor[2] = rgb;
            desc.BorderColor[3] = border.a ? 1.f : 0.f;
            return desc;
        }

        // Byte keys of the caches below.
        struct KeyWriter
        {
            std::string bytes;

            template <typename T>
            KeyWriter& add(const T& value)
            {
                bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
                return *this;
            }
        };

        void addSamplerKey(KeyWriter& key, const d3d::SamplerInfo& info)
        {
            key.add(info.mip_map_mode).add(info.filter_min_mode).add(info.filter_mag_mode).add(info.isCompare);
            key.add(info.address_mode_u).add(info.address_mode_v).add(info.address_mode_w);
            key.add(info.border_color.u).add(info.anisotropic_max).add(info.mip_map_bias);
        }
    }  // namespace

    struct CocosRenderer::Impl
    {
        struct Texture
        {
            ComPtr<ID3D12Resource> resource;
            Format format;
            uint32_t width = 0;
            uint32_t height = 0;
            uint32_t mips = 1;
            bool renderTarget = false; // drawn into by cocos passes
            bool drawable = false;     // has render target views (render targets, and mips generated by drawing)
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON; // all subresources
            ComPtr<ID3D12DescriptorHeap> viewHeap; // RTV or DSV of level 0
        };

        struct Program
        {
            std::shared_ptr<const nau::ui::DrawBytes> vs;
            std::shared_ptr<const nau::ui::DrawBytes> ps;
        };

        // Upload memory and shader-visible descriptors of one recorded frame; reused when GPU1 has passed it.
        struct FrameContext
        {
            uint64_t fence = 0;
            bool pending = false; // recorded, not submitted yet

            ComPtr<ID3D12Resource> upload;
            size_t uploadCapacity = 0;
            uint8_t* mapped = nullptr;

            ComPtr<ID3D12DescriptorHeap> views; // CBV/SRV/UAV, shader visible
            UINT viewCapacity = 0;
            ComPtr<ID3D12DescriptorHeap> samplers; // shader visible
            UINT samplerCapacity = 0;
            ComPtr<ID3D12DescriptorHeap> rtvs; // levels of mip generation
            UINT rtvCapacity = 0;

            ComPtr<ID3D12CommandAllocator> allocator; // recordTextures()
            ComPtr<ID3D12GraphicsCommandList> list;
        };

        struct Garbage
        {
            uint64_t fence = 0; // UINT64_MAX: used by the frame being recorded
            ComPtr<ID3D12Object> object;
        };

        // Targets of the current pass.
        struct Pass
        {
            bool layer = true;           // color target is the UI layer
            Texture* color = nullptr;    // else this texture
            bool internalDepth = false;
            Texture* depth = nullptr;    // depth attachment
            bool valid = true;           // false: a target GPU1 does not have (the pass is skipped)
            bool bound = false;
        };

        // State of one record call.
        struct Recording
        {
            ID3D12GraphicsCommandList* list = nullptr;
            const nau::ui::DrawFrame* frame = nullptr;
            const Layer* layer = nullptr; // nullptr: textures only
            FrameContext* context = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS uploadAddress = 0;
            size_t uploadOffset = 0; // next free byte after the frame data
            UINT nextView = 0;
            UINT nextRtv = 0;
            std::vector<UINT> samplerTables; // per draw
            Pass pass;
            bool rootBound = false;
            ID3D12PipelineState* pipeline = nullptr;
            uint32_t lastTextures[kTextureSlots] = {};
            bool hasLastTextures = false;
            D3D12_GPU_DESCRIPTOR_HANDLE lastTable = {};
        };

        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3D12RootSignature> mipRoot;
        ComPtr<ID3DBlob> mipVs;
        ComPtr<ID3DBlob> mipPs;
        ComPtr<ID3D12Resource> zeroConstants; // b1 of a program without uniforms
        UINT viewSize = 0;
        UINT samplerSize = 0;
        UINT rtvSize = 0;

        uint64_t session = 0;
        uint64_t completed = 0;
        uint64_t lastSubmitted = 0;

        std::unordered_map<uint32_t, Texture> textures;
        std::unordered_map<uint32_t, Program> programs;
        std::unordered_map<std::string, ComPtr<ID3D12PipelineState>> pipelines;
        std::unordered_map<DXGI_FORMAT, ComPtr<ID3D12PipelineState>> mipPipelines;
        std::unordered_map<DXGI_FORMAT, UINT> formatSupport;
        std::vector<std::unique_ptr<FrameContext>> contexts;
        FrameContext* current = nullptr; // recorded, waits for submitted()
        std::vector<Garbage> garbage;

        Texture internalDepth;

        // ---- Lifetime ----

        void initialize(ID3D12Device* d3dDevice)
        {
            device = d3dDevice;
            viewSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            samplerSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            rtvSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

            {
                CD3DX12_DESCRIPTOR_RANGE textureRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kTextureSlots, 0);
                CD3DX12_DESCRIPTOR_RANGE samplerRange(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kTextureSlots, 0);
                CD3DX12_ROOT_PARAMETER parameters[3];
                parameters[kRootConstants].InitAsConstantBufferView(1);
                parameters[kRootTextures].InitAsDescriptorTable(1, &textureRange);
                parameters[kRootSamplers].InitAsDescriptorTable(1, &samplerRange);
                const CD3DX12_ROOT_SIGNATURE_DESC desc(3, parameters, 0, nullptr,
                                                       D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
                ComPtr<ID3DBlob> blob;
                check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr),
                      "D3D12SerializeRootSignature");
                check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)),
                      "CreateRootSignature");
            }
            {
                CD3DX12_DESCRIPTOR_RANGE range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
                CD3DX12_ROOT_PARAMETER parameter;
                parameter.InitAsDescriptorTable(1, &range, D3D12_SHADER_VISIBILITY_PIXEL);
                const CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                                          D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
                const CD3DX12_ROOT_SIGNATURE_DESC desc(1, &parameter, 1, &sampler);
                ComPtr<ID3DBlob> blob;
                check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr),
                      "D3D12SerializeRootSignature (mips)");
                check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mipRoot)),
                      "CreateRootSignature (mips)");
            }
            mipVs = compile(kMipShader, "VSMain", "vs_5_1");
            mipPs = compile(kMipShader, "PSMain", "ps_5_1");

            {
                const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_UPLOAD);
                const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
                check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                      nullptr, IID_PPV_ARGS(&zeroConstants)),
                      "CreateCommittedResource (constants)");
                void* mapped = nullptr;
                check(zeroConstants->Map(0, nullptr, &mapped), "Map (constants)");
                std::memset(mapped, 0, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
                zeroConstants->Unmap(0, nullptr);
            }

            session = ++g_sessions;
        }

        void release()
        {
            textures.clear();
            programs.clear();
            pipelines.clear();
            mipPipelines.clear();
            formatSupport.clear();
            contexts.clear();
            current = nullptr;
            garbage.clear();
            internalDepth = {};
            zeroConstants.Reset();
            mipVs.Reset();
            mipPs.Reset();
            mipRoot.Reset();
            root.Reset();
            device.Reset();
        }

        void reset()
        {
            // The objects of the frame that failed were never submitted: they wait for what was.
            for (auto& item : garbage)
            {
                if (item.fence == UINT64_MAX)
                {
                    item.fence = lastSubmitted;
                }
            }
            for (auto& [id, texture] : textures)
            {
                discard(texture.resource, lastSubmitted);
                discard(texture.viewHeap, lastSubmitted);
            }
            textures.clear();
            programs.clear();
            discard(internalDepth.resource, lastSubmitted);
            discard(internalDepth.viewHeap, lastSubmitted);
            internalDepth = {};
            if (current)
            {
                current->pending = false;
                current->fence = lastSubmitted;
                current = nullptr;
            }
            session = ++g_sessions;
        }

        template <typename T>
        void discard(ComPtr<T>& object, const uint64_t fence)
        {
            if (object)
            {
                Garbage item;
                item.fence = fence;
                check(object.As(&item.object), "QueryInterface (ID3D12Object)");
                garbage.push_back(std::move(item));
                object.Reset();
            }
        }

        void submitted(const uint64_t fenceValue)
        {
            lastSubmitted = fenceValue;
            for (auto& item : garbage)
            {
                if (item.fence == UINT64_MAX)
                {
                    item.fence = fenceValue;
                }
            }
            if (current)
            {
                current->fence = fenceValue;
                current->pending = false;
                current = nullptr;
            }
        }

        void collect(const uint64_t completedValue)
        {
            completed = completedValue;
            garbage.erase(std::remove_if(garbage.begin(), garbage.end(), [&](const Garbage& item)
            {
                return item.fence <= completed;
            }), garbage.end());
        }

        // ---- Per-frame resources ----

        FrameContext& acquireContext()
        {
            for (auto& context : contexts)
            {
                if (!context->pending && context->fence <= completed)
                {
                    return *context;
                }
            }
            contexts.push_back(std::make_unique<FrameContext>());
            return *contexts.back();
        }

        void ensureHeap(ComPtr<ID3D12DescriptorHeap>& heap, UINT& capacity, const UINT required,
                        const D3D12_DESCRIPTOR_HEAP_TYPE type, const bool shaderVisible, const char* what)
        {
            if (heap && capacity >= required)
            {
                return;
            }
            capacity = std::max<UINT>(required, std::max<UINT>(64, capacity * 2));
            if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
            {
                capacity = std::min<UINT>(capacity, D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE);
                if (capacity < required)
                {
                    throw std::runtime_error("cocos on GPU1: too many different samplers in a frame");
                }
            }
            D3D12_DESCRIPTOR_HEAP_DESC desc = {};
            desc.Type = type;
            desc.NumDescriptors = capacity;
            desc.Flags = shaderVisible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            heap.Reset(); // the context is not in flight
            check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), what);
        }

        void ensureUpload(FrameContext& context, const size_t required)
        {
            if (context.upload && context.uploadCapacity >= required)
            {
                return;
            }
            context.upload.Reset();
            context.mapped = nullptr;
            context.uploadCapacity = std::max<size_t>(alignUp(required, 64 * 1024), context.uploadCapacity * 2);
            const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_UPLOAD);
            const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(context.uploadCapacity);
            check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&context.upload)),
                  "CreateCommittedResource (upload)");
            check(context.upload->Map(0, nullptr, reinterpret_cast<void**>(&context.mapped)), "Map (upload)");
        }

        UINT support(const DXGI_FORMAT format)
        {
            const auto found = formatSupport.find(format);
            if (found != formatSupport.end())
            {
                return found->second;
            }
            D3D12_FEATURE_DATA_FORMAT_SUPPORT data = {format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
            const UINT result = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &data, sizeof(data)))
                                    ? UINT(data.Support1)
                                    : 0u;
            formatSupport.emplace(format, result);
            return result;
        }

        // ---- Textures ----

        void transition(ID3D12GraphicsCommandList* list, Texture& texture, const D3D12_RESOURCE_STATES state)
        {
            if (texture.state == state)
            {
                return;
            }
            const CD3DX12_RESOURCE_BARRIER barrier =
                CD3DX12_RESOURCE_BARRIER::Transition(texture.resource.Get(), texture.state, state);
            list->ResourceBarrier(1, &barrier);
            texture.state = state;
        }

        Texture* findTexture(const uint32_t id)
        {
            const auto found = textures.find(id);
            return found != textures.end() ? &found->second : nullptr;
        }

        void createTexture(Recording& rec, const nau::ui::DrawTextureDesc& desc)
        {
            if (auto* old = findTexture(desc.id))
            {
                discard(old->resource, UINT64_MAX);
                discard(old->viewHeap, UINT64_MAX);
                textures.erase(desc.id);
            }
            textures.emplace(desc.id, makeTexture(rec, desc));
            rec.pass.bound = false; // the pass may name this id
        }

        // A texture as Nau creates it for the backend of cocos (texture_nau.cpp): cleared, with its views.
        Texture makeTexture(Recording& rec, const nau::ui::DrawTextureDesc& desc)
        {
            Texture texture;
            texture.format = nauFormat(desc.format);
            texture.width = std::max(1u, desc.width);
            texture.height = std::max(1u, desc.height);
            texture.mips = std::max(1u, desc.mipLevels);
            texture.renderTarget = desc.renderTarget;

            const UINT sampled = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
            const UINT drawable = sampled | D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
            const bool needsDrawing = !texture.format.depth && (texture.renderTarget || texture.mips > 1);
            if (texture.format.expand != Expand::None &&
                (support(texture.format.resource) & (needsDrawing ? drawable : sampled)) != (needsDrawing ? drawable : sampled))
            {
                // An optional 16-bit format GPU1 lacks: the same values in R8G8B8A8.
                texture.format.resource = texture.format.view = DXGI_FORMAT_R8G8B8A8_UNORM;
                texture.format.bytes = 4;
            }
            else
            {
                texture.format.expand = Expand::None;
            }
            texture.drawable = needsDrawing && (support(texture.format.resource) & drawable) == drawable;

            D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
            if (texture.format.depth)
            {
                flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            }
            else if (texture.drawable)
            {
                flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            }
            const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
            const CD3DX12_RESOURCE_DESC resourceDesc = CD3DX12_RESOURCE_DESC::Tex2D(
                texture.format.resource, texture.width, texture.height, 1, UINT16(texture.mips), 1, 0, flags);
            texture.state = texture.format.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_COMMON;
            D3D12_CLEAR_VALUE clear = {};
            clear.Format = texture.format.depth ? texture.format.depthView : texture.format.view;
            const bool hasClearValue = texture.format.depth || texture.drawable;
            check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resourceDesc, texture.state,
                                                  hasClearValue ? &clear : nullptr, IID_PPV_ARGS(&texture.resource)),
                  "CreateCommittedResource (texture)");
            texture.resource->SetName(L"Cocos texture (GPU1)");

            // Nau creates the textures cleared (TEXCF_CLEAR_ON_CREATE). Committed sampled textures start zeroed; render
            // targets and depth buffers must be cleared before use.
            if (texture.format.depth || texture.drawable)
            {
                D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
                heapDesc.Type = texture.format.depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
                heapDesc.NumDescriptors = 1;
                check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&texture.viewHeap)), "CreateDescriptorHeap (texture)");
                const D3D12_CPU_DESCRIPTOR_HANDLE view = texture.viewHeap->GetCPUDescriptorHandleForHeapStart();
                if (texture.format.depth)
                {
                    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
                    dsv.Format = texture.format.depthView;
                    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                    device->CreateDepthStencilView(texture.resource.Get(), &dsv, view);
                    rec.list->ClearDepthStencilView(view, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.f, 0, 0, nullptr);
                }
                else
                {
                    D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
                    rtv.Format = texture.format.view;
                    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                    device->CreateRenderTargetView(texture.resource.Get(), &rtv, view);
                    transition(rec.list, texture, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    const FLOAT zero[4] = {};
                    rec.list->ClearRenderTargetView(view, zero, 0, nullptr);
                }
            }
            return texture;
        }

        void uploadTexture(Recording& rec, const nau::ui::DrawTextureUpload& upload)
        {
            Texture* texture = findTexture(upload.texture);
            if (!texture || texture->format.depth || upload.level >= texture->mips || !upload.width || !upload.height)
            {
                return;
            }
            const auto& format = texture->format;
            const uint32_t rowBytes = upload.width * format.bytes;
            const uint32_t rowPitch = uint32_t(alignUp(rowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
            rec.uploadOffset = alignUp(rec.uploadOffset, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            if (rec.uploadOffset + size_t(rowPitch) * upload.height > rec.context->uploadCapacity ||
                size_t(upload.data.offset) + size_t(upload.rowPitch) * upload.height > rec.frame->data.size())
            {
                throw std::runtime_error("cocos on GPU1: a texture upload does not fit its memory");
            }
            uint8_t* target = rec.context->mapped + rec.uploadOffset;
            const uint8_t* source = rec.frame->data.data() + upload.data.offset;
            for (uint32_t row = 0; row < upload.height; ++row)
            {
                const uint8_t* sourceRow = source + size_t(row) * upload.rowPitch;
                uint8_t* targetRow = target + size_t(row) * rowPitch;
                if (format.expand != Expand::None)
                {
                    expandPixels(format.expand, sourceRow, targetRow, upload.width);
                }
                else
                {
                    std::memcpy(targetRow, sourceRow, rowBytes);
                }
            }

            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
            footprint.Offset = rec.uploadOffset;
            footprint.Footprint.Format = format.resource;
            footprint.Footprint.Width = upload.width;
            footprint.Footprint.Height = upload.height;
            footprint.Footprint.Depth = 1;
            footprint.Footprint.RowPitch = rowPitch;
            rec.uploadOffset += size_t(rowPitch) * upload.height;

            transition(rec.list, *texture, D3D12_RESOURCE_STATE_COPY_DEST);
            const CD3DX12_TEXTURE_COPY_LOCATION destination(texture->resource.Get(), upload.level);
            const CD3DX12_TEXTURE_COPY_LOCATION from(rec.context->upload.Get(), footprint);
            rec.list->CopyTextureRegion(&destination, upload.x, upload.y, 0, &from, nullptr);
        }

        ID3D12PipelineState* mipPipeline(const DXGI_FORMAT format)
        {
            auto& pipeline = mipPipelines[format];
            if (pipeline)
            {
                return pipeline.Get();
            }
            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
            desc.pRootSignature = mipRoot.Get();
            desc.VS = {mipVs->GetBufferPointer(), mipVs->GetBufferSize()};
            desc.PS = {mipPs->GetBufferPointer(), mipPs->GetBufferSize()};
            desc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
            desc.SampleMask = UINT_MAX;
            desc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
            desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            desc.DepthStencilState.DepthEnable = FALSE;
            desc.DepthStencilState.StencilEnable = FALSE;
            desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.NumRenderTargets = 1;
            desc.RTVFormats[0] = format;
            desc.SampleDesc.Count = 1;
            check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)), "CreateGraphicsPipelineState (mips)");
            return pipeline.Get();
        }

        void generateMips(Recording& rec, const uint32_t id)
        {
            Texture* texture = findTexture(id);
            if (!texture || texture->mips <= 1 || !texture->drawable)
            {
                return;
            }
            auto* list = rec.list;
            transition(list, *texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            list->SetGraphicsRootSignature(mipRoot.Get());
            list->SetPipelineState(mipPipeline(texture->format.view));
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            for (uint32_t level = 1; level < texture->mips; ++level)
            {
                const CD3DX12_RESOURCE_BARRIER toTarget = CD3DX12_RESOURCE_BARRIER::Transition(
                    texture->resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET, level);
                list->ResourceBarrier(1, &toTarget);

                const UINT view = rec.nextView++;
                D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
                srv.Format = texture->format.view;
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srv.Texture2D.MostDetailedMip = level - 1;
                srv.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(texture->resource.Get(), &srv, viewCpu(rec, view));

                const UINT rtvIndex = rec.nextRtv++;
                const CD3DX12_CPU_DESCRIPTOR_HANDLE rtvHandle(rec.context->rtvs->GetCPUDescriptorHandleForHeapStart(),
                                                              INT(rtvIndex), rtvSize);
                D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
                rtv.Format = texture->format.view;
                rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                rtv.Texture2D.MipSlice = level;
                device->CreateRenderTargetView(texture->resource.Get(), &rtv, rtvHandle);

                const float width = float(std::max(1u, texture->width >> level));
                const float height = float(std::max(1u, texture->height >> level));
                const CD3DX12_VIEWPORT viewport(0.f, 0.f, width, height);
                const CD3DX12_RECT scissor(0, 0, LONG(width), LONG(height));
                list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
                list->SetGraphicsRootDescriptorTable(0, viewGpu(rec, view));
                list->RSSetViewports(1, &viewport);
                list->RSSetScissorRects(1, &scissor);
                list->DrawInstanced(3, 1, 0, 0);

                const CD3DX12_RESOURCE_BARRIER toSource = CD3DX12_RESOURCE_BARRIER::Transition(
                    texture->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, level);
                list->ResourceBarrier(1, &toSource);
            }
            rec.rootBound = false;
            rec.pipeline = nullptr;
            rec.pass.bound = false;
        }

        // ---- Descriptors of the frame ----

        D3D12_CPU_DESCRIPTOR_HANDLE viewCpu(const Recording& rec, const UINT index) const
        {
            return CD3DX12_CPU_DESCRIPTOR_HANDLE(rec.context->views->GetCPUDescriptorHandleForHeapStart(), INT(index), viewSize);
        }

        D3D12_GPU_DESCRIPTOR_HANDLE viewGpu(const Recording& rec, const UINT index) const
        {
            return CD3DX12_GPU_DESCRIPTOR_HANDLE(rec.context->views->GetGPUDescriptorHandleForHeapStart(), INT(index), viewSize);
        }

        void writeTextureView(const Recording& rec, Texture* texture, const D3D12_CPU_DESCRIPTOR_HANDLE target)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (texture)
            {
                srv.Format = texture->format.view;
                srv.Texture2D.MipLevels = texture->mips;
                device->CreateShaderResourceView(texture->resource.Get(), &srv, target);
            }
            else
            {
                // Nothing bound in the slot: reads return zero.
                srv.Format = kLayerFormat;
                srv.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(nullptr, &srv, target);
            }
        }

        // ---- Passes ----

        D3D12_CPU_DESCRIPTOR_HANDLE colorView(const Recording& rec) const
        {
            if (rec.pass.layer)
            {
                return D3D12_CPU_DESCRIPTOR_HANDLE{rec.layer->rtv};
            }
            return rec.pass.color->viewHeap->GetCPUDescriptorHandleForHeapStart();
        }

        DXGI_FORMAT colorFormat(const Recording& rec) const
        {
            return rec.pass.layer ? kLayerFormat : rec.pass.color->format.view;
        }

        Texture* depthTarget(Recording& rec)
        {
            if (rec.pass.depth)
            {
                return rec.pass.depth;
            }
            if (!rec.pass.internalDepth)
            {
                return nullptr;
            }
            // Nau's backend keeps one depth-stencil buffer for passes without a depth attachment, of the size of the
            // target the frame is drawn into; a larger color target gets a larger one here.
            uint32_t width = rec.frame->width;
            uint32_t height = rec.frame->height;
            if (!rec.pass.layer)
            {
                width = std::max(width, rec.pass.color->width);
                height = std::max(height, rec.pass.color->height);
            }
            if (!internalDepth.resource || internalDepth.width < width || internalDepth.height < height)
            {
                discard(internalDepth.resource, UINT64_MAX);
                discard(internalDepth.viewHeap, UINT64_MAX);
                nau::ui::DrawTextureDesc desc;
                desc.format = TEXFMT_DEPTH24;
                desc.width = std::max(width, internalDepth.width);
                desc.height = std::max(height, internalDepth.height);
                desc.renderTarget = true;
                internalDepth = makeTexture(rec, desc);
            }
            return &internalDepth;
        }

        // The pass needs the layer, which this recording does not draw.
        bool skipsPass(const Recording& rec) const
        {
            return !rec.pass.valid || (rec.pass.layer && rec.layer == nullptr);
        }

        void bindPass(Recording& rec)
        {
            if (rec.pass.bound)
            {
                return;
            }
            auto* list = rec.list;
            if (!rec.pass.layer)
            {
                transition(list, *rec.pass.color, D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
            Texture* depth = depthTarget(rec);
            if (depth)
            {
                transition(list, *depth, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE color = colorView(rec);
            if (depth)
            {
                const D3D12_CPU_DESCRIPTOR_HANDLE dsv = depth->viewHeap->GetCPUDescriptorHandleForHeapStart();
                list->OMSetRenderTargets(1, &color, FALSE, &dsv);
            }
            else
            {
                list->OMSetRenderTargets(1, &color, FALSE, nullptr);
            }
            rec.pass.bound = true;
        }

        void setTarget(Recording& rec, const nau::ui::DrawTarget& target)
        {
            Pass pass;
            pass.layer = target.color == 0;
            if (!pass.layer)
            {
                pass.color = findTexture(target.color);
                pass.valid = pass.color && pass.color->drawable;
            }
            if (target.depth != 0)
            {
                pass.depth = findTexture(target.depth);
                pass.valid = pass.valid && pass.depth && pass.depth->format.depth;
            }
            pass.internalDepth = target.internalDepth;
            rec.pass = pass;
        }

        void clear(Recording& rec, const nau::ui::DrawClear& clearCommand)
        {
            if (skipsPass(rec))
            {
                return;
            }
            bindPass(rec);
            auto* list = rec.list;
            if ((clearCommand.mask & CLEAR_TARGET) != 0)
            {
                // E3DCOLOR: A8R8G8B8, as d3d::clearview converts it.
                const uint32_t c = clearCommand.color;
                const FLOAT color[4] = {float((c >> 16) & 0xFF) / 255.f, float((c >> 8) & 0xFF) / 255.f, float(c & 0xFF) / 255.f,
                                        float((c >> 24) & 0xFF) / 255.f};
                list->ClearRenderTargetView(colorView(rec), color, 0, nullptr);
            }
            D3D12_CLEAR_FLAGS flags = D3D12_CLEAR_FLAGS(0);
            if ((clearCommand.mask & CLEAR_ZBUFFER) != 0)
            {
                flags |= D3D12_CLEAR_FLAG_DEPTH;
            }
            if ((clearCommand.mask & CLEAR_STENCIL) != 0)
            {
                flags |= D3D12_CLEAR_FLAG_STENCIL;
            }
            Texture* depth = depthTarget(rec);
            if (flags != 0 && depth)
            {
                list->ClearDepthStencilView(depth->viewHeap->GetCPUDescriptorHandleForHeapStart(), flags, clearCommand.depth,
                                            UINT8(clearCommand.stencil), 0, nullptr);
            }
        }

        // ---- Draws ----

        ID3D12PipelineState* pipeline(const nau::ui::DrawCall& draw, const DXGI_FORMAT rtvFormat, const DXGI_FORMAT dsvFormat)
        {
            const auto& state = draw.state;
            const bool depthBound = dsvFormat != DXGI_FORMAT_UNKNOWN;
            const auto& blend = state.blendParams[0];

            KeyWriter key;
            key.add(draw.program).add(draw.elementCount);
            for (uint32_t i = 0; i < draw.elementCount; ++i)
            {
                const auto& element = draw.elements[i];
                key.bytes.append(element.semantic ? element.semantic : "");
                key.add(element.semanticIndex).add(element.vsdt).add(element.offset);
            }
            key.add(topologyType(draw.primitive)).add(rtvFormat).add(dsvFormat);
            key.add(uint32_t(state.ztest)).add(uint32_t(state.zwrite)).add(uint32_t(state.zFunc)).add(uint32_t(state.zClip));
            key.add(uint32_t(state.stencil.func)).add(uint32_t(state.stencil.fail)).add(uint32_t(state.stencil.zFail));
            key.add(uint32_t(state.stencil.pass)).add(uint32_t(state.stencil.readMask)).add(uint32_t(state.stencil.writeMask));
            key.add(uint32_t(state.cull)).add(state.colorWr).add(uint32_t(state.alphaToCoverage));
            key.add(uint32_t(blend.ablend)).add(uint32_t(blend.sepablend)).add(uint32_t(blend.blendOp)).add(uint32_t(blend.sepablendOp));
            key.add(uint32_t(blend.ablendFactors.src)).add(uint32_t(blend.ablendFactors.dst));
            key.add(uint32_t(blend.sepablendFactors.src)).add(uint32_t(blend.sepablendFactors.dst));
            key.add(state.zBias).add(state.slopeZBias);

            auto& cached = pipelines[key.bytes];
            if (cached)
            {
                return cached.Get();
            }

            const auto program = programs.find(draw.program);
            if (program == programs.end())
            {
                throw std::runtime_error("cocos on GPU1: a draw uses a program the frame did not list");
            }

            D3D12_INPUT_ELEMENT_DESC elements[nau::ui::DrawMaxVertexElements] = {};
            for (uint32_t i = 0; i < draw.elementCount; ++i)
            {
                const auto& element = draw.elements[i];
                elements[i].SemanticName = element.semantic;
                elements[i].SemanticIndex = element.semanticIndex;
                elements[i].Format = vertexFormat(element.vsdt);
                elements[i].InputSlot = 0;
                elements[i].AlignedByteOffset = element.offset;
                elements[i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
            }

            D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
            desc.pRootSignature = root.Get();
            desc.VS = {program->second.vs->data(), program->second.vs->size()};
            desc.PS = {program->second.ps->data(), program->second.ps->size()};
            desc.InputLayout = {elements, draw.elementCount};
            desc.PrimitiveTopologyType = topologyType(draw.primitive);
            desc.SampleMask = UINT_MAX;
            desc.SampleDesc.Count = 1;
            desc.NumRenderTargets = 1;
            desc.RTVFormats[0] = rtvFormat;
            desc.DSVFormat = dsvFormat;

            // drv3d_DX12 render_state.h: StaticState::fromRenderState, getBlendDesc, getRasterizerDesc, getDepthStencilDesc.
            desc.BlendState.AlphaToCoverageEnable = state.alphaToCoverage;
            desc.BlendState.IndependentBlendEnable = FALSE;
            auto& target = desc.BlendState.RenderTarget[0];
            target.RenderTargetWriteMask = UINT8(state.colorWr & 0xF); // drv3d_DX12 writes all channels (NAU-1797)
            if (blend.ablend)
            {
                target.BlendEnable = TRUE;
                target.BlendOp = D3D12_BLEND_OP(blend.blendOp);
                target.SrcBlend = D3D12_BLEND(blend.ablendFactors.src);
                target.DestBlend = D3D12_BLEND(blend.ablendFactors.dst);
                if (blend.sepablend)
                {
                    target.BlendOpAlpha = D3D12_BLEND_OP(blend.sepablendOp);
                    target.SrcBlendAlpha = D3D12_BLEND(blend.sepablendFactors.src);
                    target.DestBlendAlpha = D3D12_BLEND(blend.sepablendFactors.dst);
                }
                else
                {
                    static const D3D12_BLEND colorToAlpha[] = {
                        D3D12_BLEND_ZERO,          D3D12_BLEND_ZERO,           D3D12_BLEND_ONE,           D3D12_BLEND_SRC_ALPHA,
                        D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_SRC_ALPHA,      D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA,
                        D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_DEST_ALPHA,    D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_SRC_ALPHA_SAT,
                        D3D12_BLEND_ZERO,          D3D12_BLEND_ZERO,           D3D12_BLEND_BLEND_FACTOR,  D3D12_BLEND_INV_BLEND_FACTOR};
                    target.BlendOpAlpha = target.BlendOp;
                    target.SrcBlendAlpha = colorToAlpha[blend.ablendFactors.src & 0xF];
                    target.DestBlendAlpha = colorToAlpha[blend.ablendFactors.dst & 0xF];
                }
            }
            else
            {
                target.BlendEnable = FALSE;
                target.BlendOp = target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                target.SrcBlend = target.SrcBlendAlpha = D3D12_BLEND_ONE;
                target.DestBlend = target.DestBlendAlpha = D3D12_BLEND_ZERO;
            }
            target.LogicOpEnable = FALSE;
            target.LogicOp = D3D12_LOGIC_OP_NOOP;

            auto& raster = desc.RasterizerState;
            raster.FillMode = D3D12_FILL_MODE_SOLID;
            raster.CullMode = state.cull == CULL_NONE  ? D3D12_CULL_MODE_NONE
                              : state.cull == CULL_CCW ? D3D12_CULL_MODE_BACK
                                                       : D3D12_CULL_MODE_FRONT;
            raster.FrontCounterClockwise = TRUE;
            raster.DepthBias = INT(state.ztest ? state.zBias / 2e-5f : 0.f); // depthBias / MINIMUM_REPRESENTABLE_D16
            raster.SlopeScaledDepthBias = state.ztest ? state.slopeZBias : 0.f;
            raster.DepthClipEnable = state.zClip;
            raster.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

            // Without a depth target nothing is tested (as on GPU0, where D3D12 passes the test then).
            auto& depth = desc.DepthStencilState;
            depth.DepthEnable = depthBound && state.ztest;
            depth.DepthWriteMask = state.zwrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
            depth.DepthFunc = state.ztest ? D3D12_COMPARISON_FUNC(state.zFunc) : D3D12_COMPARISON_FUNC_ALWAYS;
            depth.StencilEnable = depthBound && state.stencil.func != 0;
            if (state.stencil.func != 0)
            {
                depth.StencilReadMask = UINT8(state.stencil.readMask);
                depth.StencilWriteMask = UINT8(state.stencil.writeMask);
                depth.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC(state.stencil.func);
                depth.FrontFace.StencilFailOp = D3D12_STENCIL_OP(state.stencil.fail);
                depth.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP(state.stencil.zFail);
                depth.FrontFace.StencilPassOp = D3D12_STENCIL_OP(state.stencil.pass);
            }
            else
            {
                depth.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
                depth.FrontFace.StencilFailOp = depth.FrontFace.StencilDepthFailOp = depth.FrontFace.StencilPassOp =
                    D3D12_STENCIL_OP_KEEP;
            }
            depth.BackFace = depth.FrontFace;
            if (!depth.DepthEnable)
            {
                depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            }

            check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&cached)), "CreateGraphicsPipelineState");
            return cached.Get();
        }

        void drawCall(Recording& rec, const nau::ui::DrawCall& draw, const UINT samplerTable)
        {
            if (skipsPass(rec) || draw.count == 0)
            {
                return;
            }
            bindPass(rec);
            auto* list = rec.list;

            Texture* depth = depthTarget(rec);
            ID3D12PipelineState* pso = pipeline(draw, colorFormat(rec), depth ? depth->format.depthView : DXGI_FORMAT_UNKNOWN);

            // Textures of the draw, read by the pixel shader.
            Texture* bound[kTextureSlots] = {};
            for (UINT slot = 0; slot < kTextureSlots; ++slot)
            {
                if (draw.textures[slot].texture != 0)
                {
                    bound[slot] = findTexture(draw.textures[slot].texture);
                    if (bound[slot] && !bound[slot]->format.depth)
                    {
                        transition(list, *bound[slot], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    }
                    else
                    {
                        bound[slot] = nullptr;
                    }
                }
            }

            if (!rec.rootBound)
            {
                list->SetGraphicsRootSignature(root.Get());
                rec.rootBound = true;
                rec.hasLastTextures = false;
            }
            if (rec.pipeline != pso)
            {
                list->SetPipelineState(pso);
                rec.pipeline = pso;
            }

            const D3D12_GPU_VIRTUAL_ADDRESS constants =
                draw.uniforms.size ? rec.uploadAddress + draw.uniforms.offset : zeroConstants->GetGPUVirtualAddress();
            list->SetGraphicsRootConstantBufferView(kRootConstants, constants);

            uint32_t ids[kTextureSlots] = {};
            for (UINT slot = 0; slot < kTextureSlots; ++slot)
            {
                ids[slot] = bound[slot] ? draw.textures[slot].texture : 0;
            }
            if (!rec.hasLastTextures || std::memcmp(ids, rec.lastTextures, sizeof(ids)) != 0)
            {
                const UINT first = rec.nextView;
                rec.nextView += kTextureSlots;
                for (UINT slot = 0; slot < kTextureSlots; ++slot)
                {
                    writeTextureView(rec, bound[slot], viewCpu(rec, first + slot));
                }
                rec.lastTable = viewGpu(rec, first);
                std::memcpy(rec.lastTextures, ids, sizeof(ids));
                rec.hasLastTextures = true;
            }
            list->SetGraphicsRootDescriptorTable(kRootTextures, rec.lastTable);
            list->SetGraphicsRootDescriptorTable(
                kRootSamplers, CD3DX12_GPU_DESCRIPTOR_HANDLE(rec.context->samplers->GetGPUDescriptorHandleForHeapStart(),
                                                             INT(samplerTable * kTextureSlots), samplerSize));

            const D3D12_VERTEX_BUFFER_VIEW vertices = {rec.uploadAddress + draw.vertices.offset, draw.vertices.size, draw.stride};
            list->IASetVertexBuffers(0, 1, &vertices);
            if (draw.indexSize)
            {
                const D3D12_INDEX_BUFFER_VIEW indices = {rec.uploadAddress + draw.indices.offset, draw.indices.size,
                                                         draw.indexSize == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
                list->IASetIndexBuffer(&indices);
            }
            list->IASetPrimitiveTopology(static_cast<D3D12_PRIMITIVE_TOPOLOGY>(draw.primitive)); // PRIM_* = D3D topologies

            const D3D12_VIEWPORT viewport = {float(draw.viewport[0]), float(draw.viewport[1]), float(draw.viewport[2]),
                                             float(draw.viewport[3]), 0.f, 1.f};
            list->RSSetViewports(1, &viewport);
            // drv3d_DX12 uses the viewport as the scissor while the render state has no scissor test.
            const int* rect = draw.state.scissorEnabled ? draw.scissor : draw.viewport;
            const D3D12_RECT scissor = {rect[0], rect[1], rect[0] + rect[2], rect[1] + rect[3]};
            list->RSSetScissorRects(1, &scissor);
            list->OMSetStencilRef(draw.state.stencilRef);

            if (draw.indexSize)
            {
                list->DrawIndexedInstanced(draw.count, 1, draw.first, 0, 0);
            }
            else
            {
                list->DrawInstanced(draw.count, 1, draw.first, 0);
            }
        }

        // ---- Frame ----

        bool hasTextureWork(const nau::ui::DrawFrame& frame) const
        {
            if (!frame.textures.empty() || !frame.uploads.empty() || !frame.mipGenerations.empty() ||
                !frame.releasedTextures.empty())
            {
                return true;
            }
            for (const auto& target : frame.targets)
            {
                if (target.color != 0)
                {
                    return true;
                }
            }
            return false;
        }

        void recordFrame(ID3D12GraphicsCommandList* list, const nau::ui::DrawFrame& frame, const Layer* layer, FrameContext& context)
        {
            for (const uint32_t id : frame.releasedTextures)
            {
                if (auto* texture = findTexture(id))
                {
                    discard(texture->resource, lastSubmitted);
                    discard(texture->viewHeap, lastSubmitted);
                    textures.erase(id);
                }
            }
            for (const auto& program : frame.programs)
            {
                auto& entry = programs[program.id];
                if (!entry.vs)
                {
                    entry.vs = program.vs;
                    entry.ps = program.ps;
                }
            }

            Recording rec;
            rec.list = list;
            rec.frame = &frame;
            rec.layer = layer;
            rec.context = &context;

            // Samplers: one table of all slots per distinct combination in the frame.
            std::unordered_map<std::string, UINT> samplerTables;
            std::vector<const nau::ui::DrawCall*> tableDraws;
            rec.samplerTables.resize(frame.draws.size());
            for (size_t i = 0; i < frame.draws.size(); ++i)
            {
                KeyWriter key;
                for (const auto& binding : frame.draws[i].textures)
                {
                    addSamplerKey(key, binding.sampler);
                }
                const auto [found, added] = samplerTables.emplace(key.bytes, UINT(tableDraws.size()));
                if (added)
                {
                    tableDraws.push_back(&frame.draws[i]);
                }
                rec.samplerTables[i] = found->second;
            }

            // Upload memory: the frame data, then the texture uploads in their footprints.
            size_t uploadBytes = alignUp(frame.data.size(), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            for (const auto& upload : frame.uploads)
            {
                const auto* texture = findTexture(upload.texture);
                const uint32_t bytes = texture ? texture->format.bytes : 4;
                uploadBytes += alignUp(alignUp(size_t(upload.width) * bytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) * upload.height,
                                       D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
            }
            // Textures created in this frame are not known yet: count their uploads at four bytes per pixel (above).
            ensureUpload(context, std::max<size_t>(uploadBytes, 256));
            if (!frame.data.empty())
            {
                std::memcpy(context.mapped, frame.data.data(), frame.data.size());
            }
            rec.uploadAddress = context.upload->GetGPUVirtualAddress();
            rec.uploadOffset = frame.data.size();

            UINT mipLevels = 0;
            for (const uint32_t id : frame.mipGenerations)
            {
                (void)id;
                mipLevels += 16; // at most 16 levels (8192 px); counted generously, the heap is reused
            }
            ensureHeap(context.views, context.viewCapacity, UINT(frame.draws.size()) * kTextureSlots + mipLevels + 1,
                       D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, true, "CreateDescriptorHeap (views)");
            ensureHeap(context.samplers, context.samplerCapacity, std::max<UINT>(1, UINT(tableDraws.size())) * kTextureSlots,
                       D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, true, "CreateDescriptorHeap (samplers)");
            ensureHeap(context.rtvs, context.rtvCapacity, mipLevels + 1, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, false,
                       "CreateDescriptorHeap (mip targets)");
            for (UINT table = 0; table < UINT(tableDraws.size()); ++table)
            {
                for (UINT slot = 0; slot < kTextureSlots; ++slot)
                {
                    const D3D12_SAMPLER_DESC desc = samplerDesc(tableDraws[table]->textures[slot].sampler);
                    device->CreateSampler(&desc, CD3DX12_CPU_DESCRIPTOR_HANDLE(context.samplers->GetCPUDescriptorHandleForHeapStart(),
                                                                               INT(table * kTextureSlots + slot), samplerSize));
                }
            }

            ID3D12DescriptorHeap* heaps[] = {context.views.Get(), context.samplers.Get()};
            list->SetDescriptorHeaps(2, heaps);

            for (const auto& command : frame.commands)
            {
                switch (command.type)
                {
                    case DrawCommandType::CreateTexture:
                        createTexture(rec, frame.textures[command.index]);
                        break;
                    case DrawCommandType::UploadTexture:
                        uploadTexture(rec, frame.uploads[command.index]);
                        break;
                    case DrawCommandType::GenerateMips:
                        generateMips(rec, frame.mipGenerations[command.index]);
                        break;
                    case DrawCommandType::Target:
                        setTarget(rec, frame.targets[command.index]);
                        break;
                    case DrawCommandType::Clear:
                        clear(rec, frame.clears[command.index]);
                        break;
                    case DrawCommandType::Draw:
                        drawCall(rec, frame.draws[command.index], rec.samplerTables[command.index]);
                        break;
                }
            }
        }

        bool record(ID3D12GraphicsCommandList* list, const nau::ui::DrawFrame& frame, const Layer& layer)
        {
            if (frame.session != session)
            {
                return false;
            }
            FrameContext& context = acquireContext();
            context.pending = true;
            current = &context;
            recordFrame(list, frame, &layer, context);
            return true;
        }

        ID3D12GraphicsCommandList* recordTextures(const nau::ui::DrawFrame& frame)
        {
            if (frame.session != session || !hasTextureWork(frame))
            {
                return nullptr;
            }
            FrameContext& context = acquireContext();
            context.pending = true;
            current = &context;
            if (!context.allocator)
            {
                check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&context.allocator)),
                      "CreateCommandAllocator");
                check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.Get(), nullptr,
                                                IID_PPV_ARGS(&context.list)),
                      "CreateCommandList");
                context.list->SetName(L"Cocos textures (GPU1)");
            }
            else
            {
                check(context.allocator->Reset(), "ID3D12CommandAllocator::Reset");
                check(context.list->Reset(context.allocator.Get(), nullptr), "ID3D12GraphicsCommandList::Reset");
            }
            try
            {
                recordFrame(context.list.Get(), frame, nullptr, context);
            }
            catch (...)
            {
                context.list->Close();
                throw;
            }
            check(context.list->Close(), "ID3D12GraphicsCommandList::Close");
            return context.list.Get();
        }
    };

    CocosRenderer::CocosRenderer() : m_impl(std::make_unique<Impl>())
    {
    }

    CocosRenderer::~CocosRenderer() = default;

    void CocosRenderer::initialize(ID3D12Device* device)
    {
        m_impl->initialize(device);
    }

    void CocosRenderer::release()
    {
        m_impl->release();
    }

    uint64_t CocosRenderer::session() const
    {
        return m_impl->session;
    }

    void CocosRenderer::reset()
    {
        m_impl->reset();
    }

    bool CocosRenderer::record(ID3D12GraphicsCommandList* list, const nau::ui::DrawFrame& frame, const Layer& layer)
    {
        return m_impl->record(list, frame, layer);
    }

    ID3D12GraphicsCommandList* CocosRenderer::recordTextures(const nau::ui::DrawFrame& frame)
    {
        return m_impl->recordTextures(frame);
    }

    void CocosRenderer::submitted(const uint64_t fenceValue)
    {
        m_impl->submitted(fenceValue);
    }

    void CocosRenderer::collect(const uint64_t completedValue)
    {
        m_impl->collect(completedValue);
    }
}  // namespace nau::mgpu::ui_layer
