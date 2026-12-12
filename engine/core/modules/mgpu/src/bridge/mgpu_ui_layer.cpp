// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

// Second-GPU renderer of the UI layer, see include/nau/mgpu/bridge/mgpu_ui_layer.h.
// Plain D3D12: the bridge owns a device on the second adapter, its queues and resources. GPU0 is Nau's device.

#include "nau/mgpu/bridge/mgpu_ui_layer.h"

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
    #define NOMINMAX
#endif
#include <windows.h>

// Nau's copy of the D3D12 headers first: <d3d12.h> of the Windows SDK, included by the profiler header below, is
// then skipped by its include guard.
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "nau/3d/ui_draw_frame.h"
#include "nau/directx/d3dx12.h"
#include "nau/gpu_profiler/d3d12_timestamp_source.h"
#include "ui_blur_shader.h"

namespace nau::mgpu::ui_layer
{
    using Microsoft::WRL::ComPtr;

    namespace
    {
        constexpr uint32_t kSlotCount = SLOT_COUNT;

        // The copy into Nau's texture (DRV3D_COMMAND_D3D12_COPY_FROM_EXTERNAL_RESOURCE) needs exactly the format
        // drv3d_DX12 created that texture with: TEXFMT_R8G8B8A8 | TEXCF_RTARGET without sRGB flags is
        // R8G8B8A8_UNORM (checked: the driver refused R8G8B8A8_TYPELESS for it). UNORM: the UI is written without sRGB
        // conversion, as into Nau's ui_layer.
        constexpr DXGI_FORMAT kLayerFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

        // Vertex/index buffers Dear ImGui's backend keeps in a ring. The bridge starts a layer only when GPU1 has
        // finished the previous one, so one is in flight at a time; three leave room.
        constexpr int kImGuiFramesInFlight = 3;

        // Descriptors of the bridge on GPU1.
        constexpr UINT kRtvLayer = 0;
        constexpr UINT kRtvBlurred = 1;
        constexpr UINT kRtvCount = 2;
        constexpr UINT kSrvFont = 0; // font atlas of Dear ImGui's backend
        constexpr UINT kSrvLayer = 1; // the layer, read by the blur
        constexpr UINT kSrvCount = 2;

        // A queue or a fence that does not answer for this long is treated as lost (device removed or hung).
        constexpr DWORD kWaitTimeoutMs = 10000;

        std::atomic<bool> g_enabled{false};

        void check(const HRESULT result, const char* operation)
        {
            if (FAILED(result))
            {
                char message[160];
                std::snprintf(message, sizeof(message), "%s failed (0x%08X)", operation, static_cast<unsigned>(result));
                throw std::runtime_error(message);
            }
        }

        std::string toUtf8(const wchar_t* wide)
        {
            const int size = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
            if (size <= 1)
            {
                return {};
            }
            std::string result(static_cast<size_t>(size - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wide, -1, result.data(), size, nullptr, nullptr);
            return result;
        }

        bool sameLuid(const LUID& a, const LUID& b)
        {
            return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
        }

        void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, const D3D12_RESOURCE_STATES before,
                        const D3D12_RESOURCE_STATES after)
        {
            const CD3DX12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource, before, after);
            list->ResourceBarrier(1, &barrier);
        }

        ComPtr<ID3D12Resource> createTexture(ID3D12Device* device, const uint32_t width, const uint32_t height,
                                             const D3D12_RESOURCE_FLAGS flags, const wchar_t* name)
        {
            const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
            const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Tex2D(kLayerFormat, width, height, 1, 1, 1, 0, flags);
            D3D12_CLEAR_VALUE clear = {};
            clear.Format = kLayerFormat; // transparent black, the colour the layer is cleared to every frame
            const bool renderTarget = (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
            ComPtr<ID3D12Resource> texture;
            check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                  renderTarget ? &clear : nullptr, IID_PPV_ARGS(&texture)),
                  "CreateCommittedResource");
            texture->SetName(name);
            return texture;
        }

        ComPtr<ID3DBlob> compile(const char* entry, const char* target)
        {
            ComPtr<ID3DBlob> code;
            ComPtr<ID3DBlob> errors;
            const HRESULT result = D3DCompile(kUiBlurShader, std::strlen(kUiBlurShader), "ui_blur", nullptr, nullptr, entry,
                                              target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
            if (FAILED(result))
            {
                const std::string details = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no details";
                throw std::runtime_error(std::string("shader ") + entry + " compilation failed: " + details);
            }
            return code;
        }

        // A command queue with its own fence. ExecuteCommandList() returns the fence value the work signals.
        struct Queue
        {
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<ID3D12Fence> fence;
            uint64_t signaled = 0;
            HANDLE event = nullptr;

            void create(ID3D12Device* device, const D3D12_COMMAND_LIST_TYPE type, const D3D12_COMMAND_QUEUE_PRIORITY priority,
                        const wchar_t* name)
            {
                D3D12_COMMAND_QUEUE_DESC desc = {};
                desc.Type = type;
                desc.Priority = priority;
                check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
                queue->SetName(name);
                check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
                event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (event == nullptr)
                {
                    throw std::runtime_error("CreateEvent failed");
                }
            }

            uint64_t ExecuteCommandList(ID3D12GraphicsCommandList* list)
            {
                ID3D12CommandList* lists[] = {list};
                queue->ExecuteCommandLists(1, lists);
                check(queue->Signal(fence.Get(), ++signaled), "Signal");
                return signaled;
            }

            bool IsFinish(const uint64_t value) const
            {
                return fence->GetCompletedValue() >= value;
            }

            void WaitForFenceValue(const uint64_t value)
            {
                if (IsFinish(value))
                {
                    return;
                }
                check(fence->SetEventOnCompletion(value, event), "SetEventOnCompletion");
                if (WaitForSingleObject(event, kWaitTimeoutMs) != WAIT_OBJECT_0)
                {
                    throw std::runtime_error("the GPU did not finish the work of the UI layer in time");
                }
            }

            void Flush()
            {
                if (queue)
                {
                    check(queue->Signal(fence.Get(), ++signaled), "Signal");
                    WaitForFenceValue(signaled);
                }
            }

            void Release()
            {
                try
                {
                    Flush();
                }
                catch (...)
                {
                    // Release() must not throw: the device may have been removed.
                }
                if (event != nullptr)
                {
                    CloseHandle(event);
                    event = nullptr;
                }
                fence.Reset();
                queue.Reset();
                signaled = 0;
            }
        };

        // A command allocator with its list. One per slot and queue: a slot is reused only when its previous work has
        // finished on the GPU, so its allocator can be reset then.
        struct Commands
        {
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList> list;

            ID3D12GraphicsCommandList* Begin(ID3D12Device* device, const D3D12_COMMAND_LIST_TYPE type)
            {
                if (!allocator)
                {
                    check(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
                    check(device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
                    return list.Get(); // a new list is open
                }
                check(allocator->Reset(), "ID3D12CommandAllocator::Reset");
                check(list->Reset(allocator.Get(), nullptr), "ID3D12GraphicsCommandList::Reset");
                return list.Get();
            }
        };

        // A texture in a cross-adapter heap: the placed textures of the two adapters address the same bytes.
        struct SharedTexture
        {
            ComPtr<ID3D12Heap> heap0;
            ComPtr<ID3D12Heap> heap1;
            ComPtr<ID3D12Resource> texture0; // on GPU0, read by its copy queue
            ComPtr<ID3D12Resource> texture1; // on GPU1, written by its graphics queue

            void create(ID3D12Device* device0, ID3D12Device* device1, const uint32_t width, const uint32_t height,
                        const wchar_t* name)
            {
                CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Tex2D(kLayerFormat, width, height, 1, 1);
                desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
                const D3D12_RESOURCE_ALLOCATION_INFO info0 = device0->GetResourceAllocationInfo(0, 1, &desc);
                const D3D12_RESOURCE_ALLOCATION_INFO info1 = device1->GetResourceAllocationInfo(0, 1, &desc);
                if (info0.SizeInBytes == UINT64_MAX || info1.SizeInBytes == UINT64_MAX)
                {
                    throw std::runtime_error("one of the adapters rejected the cross-adapter texture of the UI layer");
                }
                const CD3DX12_HEAP_DESC heapDesc(std::max(info0.SizeInBytes, info1.SizeInBytes), D3D12_HEAP_TYPE_DEFAULT, 0,
                                                 D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER);
                check(device0->CreateHeap(&heapDesc, IID_PPV_ARGS(&heap0)), "CreateHeap (cross-adapter)");

                HANDLE handle = nullptr;
                check(device0->CreateSharedHandle(heap0.Get(), nullptr, GENERIC_ALL, nullptr, &handle), "CreateSharedHandle");
                const HRESULT opened = device1->OpenSharedHandle(handle, IID_PPV_ARGS(&heap1));
                CloseHandle(handle);
                check(opened, "OpenSharedHandle");

                check(device0->CreatePlacedResource(heap0.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                    IID_PPV_ARGS(&texture0)),
                      "CreatePlacedResource (GPU0)");
                check(device1->CreatePlacedResource(heap1.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                    IID_PPV_ARGS(&texture1)),
                      "CreatePlacedResource (GPU1)");
                texture0->SetName(name);
                texture1->SetName(name);
            }
        };
    }  // namespace

    void setEnabled(const bool enabled)
    {
        g_enabled.store(enabled);
    }

    bool isEnabled()
    {
        return g_enabled.load();
    }

    namespace
    {
        std::mutex g_statusMutex;
        Status g_status;
    }  // namespace

    void publishStatus(const Status& status)
    {
        std::lock_guard lock(g_statusMutex);
        g_status = status;
    }

    Status getStatus()
    {
        std::lock_guard lock(g_statusMutex);
        return g_status;
    }

    namespace
    {
        class CocosReplay
        {
            using Batch = nau::ui::DrawBatch;
            using Shader = std::shared_ptr<const nau::ui::DrawBytes>;
            using Texture = std::shared_ptr<const nau::ui::DrawTexture>;
            using Key = std::tuple<Shader, Shader, std::array<int, 3>, unsigned, bool, bool>;
            ComPtr<ID3D12RootSignature> root;
            std::map<Key, ComPtr<ID3D12PipelineState>> pipelines;
            std::map<Texture, ComPtr<ID3D12Resource>> textures;
            ComPtr<ID3D12DescriptorHeap> heap;
            ComPtr<ID3D12Resource> arena;
            std::vector<ComPtr<ID3D12Resource>> staging;
            UINT64 arenaCapacity{};
            UINT heapCapacity{};

            static ComPtr<ID3D12Resource> upload(ID3D12Device* device, UINT64 bytes)
            {
                auto props = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
                auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
                ComPtr<ID3D12Resource> resource;
                check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&resource)),
                      "Cocos upload buffer");
                return resource;
            }

            void signature(ID3D12Device* device)
            {
                if (root)
                    return;
                CD3DX12_DESCRIPTOR_RANGE range;
                range.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
                CD3DX12_ROOT_PARAMETER params[2];
                params[0].InitAsConstantBufferView(1);
                params[1].InitAsDescriptorTable(1, &range);
                CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
                                                    D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
                CD3DX12_ROOT_SIGNATURE_DESC desc(2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
                ComPtr<ID3DBlob> blob;
                check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "Cocos root signature");
                check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "Cocos root signature");
            }

            ID3D12PipelineState* pipeline(ID3D12Device* device, const Batch& b)
            {
                auto& pso = pipelines[{b.vs, b.ps, b.offsets, b.positionFloats, b.blend, b.premultiplied}];
                if (pso)
                    return pso.Get();
                D3D12_INPUT_ELEMENT_DESC attributes[3]{};
                UINT count = 0;
                const char* names[] = {"POSITION", "COLOR", "TEXCOORD"};
                const DXGI_FORMAT formats[] = {b.positionFloats == 2 ? DXGI_FORMAT_R32G32_FLOAT : b.positionFloats == 3 ? DXGI_FORMAT_R32G32B32_FLOAT
                                                                                                                        : DXGI_FORMAT_R32G32B32A32_FLOAT,
                                               DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R32G32_FLOAT};
                for (int i = 0; i < 3; ++i)
                    if (b.offsets[i] >= 0)
                        attributes[count++] = {names[i], 0, formats[i], 0, UINT(b.offsets[i]), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
                D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
                desc.pRootSignature = root.Get();
                desc.VS = {b.vs->data(), b.vs->size()};
                desc.PS = {b.ps->data(), b.ps->size()};
                desc.InputLayout = {attributes, count};
                desc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
                desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                desc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
                auto& blend = desc.BlendState.RenderTarget[0];
                blend.BlendEnable = b.blend;
                blend.SrcBlend = b.premultiplied ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA;
                blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                blend.SrcBlendAlpha = D3D12_BLEND_ONE;
                desc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
                desc.DepthStencilState.DepthEnable = FALSE;
                desc.DepthStencilState.StencilEnable = FALSE;
                desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                desc.SampleMask = UINT_MAX;
                desc.SampleDesc.Count = 1;
                desc.NumRenderTargets = 1;
                desc.RTVFormats[0] = kLayerFormat;
                check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)), "Cocos pipeline");
                return pso.Get();
            }

            ID3D12Resource* texture(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Texture& pixels)
            {
                if (!pixels)
                    return nullptr;
                auto& tex = textures[pixels];
                if (tex)
                    return tex.Get();
                tex = createTexture(device, pixels->width, pixels->height, D3D12_RESOURCE_FLAG_NONE, L"Cocos UI texture");
                auto desc = tex->GetDesc();
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
                UINT64 bytes{};
                device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &bytes);
                auto buffer = upload(device, bytes);
                uint8_t* mapped = nullptr;
                check(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Cocos texture Map");
                for (unsigned y = 0; y < pixels->height; ++y)
                    memcpy(mapped + size_t(y) * layout.Footprint.RowPitch, pixels->rgba.data() + size_t(y) * pixels->width * 4, pixels->width * 4);
                buffer->Unmap(0, nullptr);
                CD3DX12_TEXTURE_COPY_LOCATION src(buffer.Get(), layout), dst(tex.Get(), 0);
                transition(list, tex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                transition(list, tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                staging.push_back(std::move(buffer));
                return tex.Get();
            }

        public:
            void draw(ID3D12Device* device, ID3D12GraphicsCommandList* list, const nau::ui::DrawFrame& frame)
            {
                // Submit only starts a new graphics list after the preceding GPU1 draw fence completes.
                staging.clear();
                for (auto it = textures.begin(); it != textures.end();)
                    if (it->first.use_count() == 1)
                        it = textures.erase(it);
                    else
                        ++it;
                if (frame.batches.empty())
                    return;
                signature(device);
                const UINT count = UINT(frame.batches.size());
                if (count > heapCapacity)
                {
                    D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
                    heap.Reset();
                    check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "Cocos SRV heap");
                    heapCapacity = count;
                }
                auto aligned = [](UINT64 n)
                {
                    return (n + 255) & ~UINT64(255);
                };
                UINT64 required = 0;
                for (const auto& b : frame.batches)
                    required += aligned(b.vertices.size()) + aligned(b.indices.size()) + aligned(std::max<size_t>(1, b.uniforms.size()));
                if (required > arenaCapacity)
                {
                    arena = upload(device, required);
                    arenaCapacity = required;
                }
                uint8_t* mapped = nullptr;
                check(arena->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Cocos geometry Map");
                UINT64 offset = 0;
                auto write = [&](const auto& data)
                {
                    auto address = arena->GetGPUVirtualAddress() + offset;
                    if (!data.empty())
                        memcpy(mapped + offset, data.data(), data.size());
                    offset += aligned(std::max<size_t>(1, data.size()));
                    return address;
                };
                ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                list->SetDescriptorHeaps(1, heaps);
                list->SetGraphicsRootSignature(root.Get());
                const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                for (UINT i = 0; i < count; ++i)
                {
                    const auto& b = frame.batches[i];
                    list->SetPipelineState(pipeline(device, b));
                    auto tex = texture(device, list, b.texture);
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                    srv.Format = kLayerFormat;
                    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    srv.Texture2D.MipLevels = 1;
                    device->CreateShaderResourceView(tex, &srv, CD3DX12_CPU_DESCRIPTOR_HANDLE(heap->GetCPUDescriptorHandleForHeapStart(), i, step));
                    list->SetGraphicsRootDescriptorTable(1, CD3DX12_GPU_DESCRIPTOR_HANDLE(heap->GetGPUDescriptorHandleForHeapStart(), i, step));
                    list->SetGraphicsRootConstantBufferView(0, write(b.uniforms));
                    D3D12_VERTEX_BUFFER_VIEW vb{write(b.vertices), UINT(b.vertices.size()), b.stride};
                    list->IASetVertexBuffers(0, 1, &vb);
                    CD3DX12_VIEWPORT vp{float(b.viewport[0]), float(b.viewport[1]), float(b.viewport[2]), float(b.viewport[3])};
                    list->RSSetViewports(1, &vp);
                    D3D12_RECT rect{b.scissor[0], b.scissor[1], b.scissor[2], b.scissor[3]};
                    list->RSSetScissorRects(1, &rect);
                    list->IASetPrimitiveTopology(b.strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    if (b.indices.empty())
                        list->DrawInstanced(b.count, 1, 0, 0);
                    else
                    {
                        D3D12_INDEX_BUFFER_VIEW ib{write(b.indices), UINT(b.indices.size()), DXGI_FORMAT_R16_UINT};
                        list->IASetIndexBuffer(&ib);
                        list->DrawIndexedInstanced(b.count, 1, 0, 0, 0);
                    }
                }
                arena->Unmap(0, nullptr);
            }
        };
    }  // namespace

    struct LayerRenderer::Impl
    {
        using Clock = std::chrono::steady_clock;

        enum class SlotState
        {
            Free,
            Rendering, // submitted to GPU1
            Drawn, // finished on GPU1, in the shared heap
            Transferring, // shared heap -> local memory of GPU0, on its copy queue
            Ready, // in local memory of GPU0, not handed out yet
            Handed // given to Nau, waits for release()
        };

        struct Slot
        {
            SlotState state = SlotState::Free;
            SharedTexture shared;
            ComPtr<ID3D12Resource> local; // copy in local memory of GPU0, handed to Nau
            Commands draw; // graphics queue of GPU1
            Commands copy; // copy queue of GPU0
            uint32_t width = 0;
            uint32_t height = 0;
            uint64_t fenceValue = 0; // graphics queue of GPU1
            uint64_t transferFenceValue = 0; // copy queue of GPU0
            uint64_t sequence = 0;
            uint64_t userToken = 0;
            bool blurred = false;
            bool cocosDrawn = false;
            bool imguiDrawn = false;
            Clock::time_point submitted;
            Clock::time_point drawn;
            float latencyMs = 0;
        };

        CocosReplay cocos;
        bool ready = false;
        std::string error;
        std::string primaryName;
        std::string secondaryName;

        ComPtr<ID3D12Device> primaryDevice; // GPU0, Nau's device
        ComPtr<ID3D12Device> secondaryDevice; // GPU1, created by the bridge

        QueueMode queueMode = QueueMode::Shared;
        Queue graphics1; // graphics queue of GPU1
        Queue copy0; // copy queue of GPU0

        ComPtr<ID3D12DescriptorHeap> rtvHeap; // GPU1: kRtvCount render target views
        ComPtr<ID3D12DescriptorHeap> srvHeap; // GPU1: kSrvCount shader-visible views
        UINT rtvSize = 0;
        UINT srvSize = 0;

        // The layer on GPU1. One is enough: the work of all slots is ordered on one queue. Between submits it is in
        // D3D12_RESOURCE_STATE_COMMON, as the blurred copy and the shared textures.
        ComPtr<ID3D12Resource> layer;
        uint32_t layerWidth = 0;
        uint32_t layerHeight = 0;

        ComPtr<ID3D12Resource> blurredLayer;
        ComPtr<ID3D12RootSignature> blurSignature;
        ComPtr<ID3D12PipelineState> blurPipeline;
        gpu_profiler::D3D12TimestampSource blurTimestamps;

        std::array<Slot, kSlotCount> slots;
        uint64_t nextSequence = 0;
        RendererStats stats;

        // Dear ImGui's D3D12 backend on GPU1 (one Dear ImGui context, one backend: Nau draws the same frame on GPU0
        // with its own renderer when the layer is off).
        bool imguiReady = false;
        ImTextureID gpu1FontTexId = nullptr; // what the backend expects in ImDrawCmd::TextureId
        std::vector<ImTextureID> savedTexIds; // Nau's texture ids while GPU1 draws the frame

        D3D12_CPU_DESCRIPTOR_HANDLE Rtv(const UINT index) const
        {
            return CD3DX12_CPU_DESCRIPTOR_HANDLE(rtvHeap->GetCPUDescriptorHandleForHeapStart(), static_cast<INT>(index), rtvSize);
        }

        D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(const UINT index) const
        {
            return CD3DX12_CPU_DESCRIPTOR_HANDLE(srvHeap->GetCPUDescriptorHandleForHeapStart(), static_cast<INT>(index), srvSize);
        }

        D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(const UINT index) const
        {
            return CD3DX12_GPU_DESCRIPTOR_HANDLE(srvHeap->GetGPUDescriptorHandleForHeapStart(), static_cast<INT>(index), srvSize);
        }

        // GPU0 is Nau's device; GPU1 is the first other hardware adapter, high performance first.
        void SelectDevices(ID3D12Device* nauDevice)
        {
            if (nauDevice == nullptr)
            {
                throw std::runtime_error("Nau's D3D12 device is not available");
            }
            primaryDevice = nauDevice;

            ComPtr<IDXGIFactory4> factory;
            check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
            ComPtr<IDXGIFactory6> preferenceFactory;
            factory.As(&preferenceFactory);

            const LUID primaryLuid = primaryDevice->GetAdapterLuid();
            ComPtr<IDXGIAdapter1> primaryAdapter;
            check(factory->EnumAdapterByLuid(primaryLuid, IID_PPV_ARGS(&primaryAdapter)), "EnumAdapterByLuid");
            DXGI_ADAPTER_DESC1 primaryDesc = {};
            check(primaryAdapter->GetDesc1(&primaryDesc), "IDXGIAdapter1::GetDesc1");
            primaryName = toUtf8(primaryDesc.Description);

            const char* warp = std::getenv("NAU_UI_GPU1_WARP");
            if (warp && std::strcmp(warp, "1") == 0)
            {
                ComPtr<IDXGIAdapter1> adapter;
                check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
                check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&secondaryDevice)),
                      "D3D12CreateDevice (WARP UI)");
                secondaryName = "Microsoft WARP (CPU)";
                secondaryDevice->SetName(L"MgpuUiLayer Device (WARP)");
                return;
            }

            for (UINT index = 0;; ++index)
            {
                ComPtr<IDXGIAdapter1> adapter;
                const HRESULT enumerated = preferenceFactory
                                               ? preferenceFactory->EnumAdapterByGpuPreference(
                                                     index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))
                                               : factory->EnumAdapters1(index, &adapter);
                if (enumerated == DXGI_ERROR_NOT_FOUND)
                {
                    break;
                }
                check(enumerated, "EnumAdapters1");

                DXGI_ADAPTER_DESC1 desc = {};
                check(adapter->GetDesc1(&desc), "IDXGIAdapter1::GetDesc1");
                if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || sameLuid(desc.AdapterLuid, primaryLuid))
                {
                    continue;
                }
                if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&secondaryDevice))))
                {
                    secondaryName = toUtf8(desc.Description);
                    secondaryDevice->SetName(L"MgpuUiLayer Device (GPU1)");
                    return;
                }
            }
            throw std::runtime_error("need a second DX12 hardware adapter besides Nau's");
        }

        bool Initialize(ID3D12Device* nauDevice, const QueueMode mode)
        {
            try
            {
                SelectDevices(nauDevice);

                queueMode = mode;
                const D3D12_COMMAND_QUEUE_PRIORITY priority =
                    mode == QueueMode::OwnHigh ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
                graphics1.create(secondaryDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, priority,
                                 L"MgpuUiLayer Graphics Queue (GPU1)");
                copy0.create(primaryDevice.Get(), D3D12_COMMAND_LIST_TYPE_COPY, priority, L"MgpuUiLayer Copy Queue (GPU0)");

                D3D12_DESCRIPTOR_HEAP_DESC rtvDesc = {};
                rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
                rtvDesc.NumDescriptors = kRtvCount;
                check(secondaryDevice->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)), "CreateDescriptorHeap (RTV)");
                D3D12_DESCRIPTOR_HEAP_DESC srvDesc = {};
                srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                srvDesc.NumDescriptors = kSrvCount;
                srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                check(secondaryDevice->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&srvHeap)), "CreateDescriptorHeap (SRV)");
                rtvSize = secondaryDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                srvSize = secondaryDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                gpu_profiler::GpuProfiler::instance().setGpuName(gpu_profiler::SecondaryGpu, secondaryName.c_str());
                blurTimestamps.init(secondaryDevice.Get(), graphics1.queue.Get(), gpu_profiler::SecondaryGpu, "gfx1.ui");

                stats = {};
                ready = true;
                error.clear();
                return true;
            }
            catch (const std::exception& e)
            {
                error = std::string("exception during initialize: ") + e.what();
            }
            catch (...)
            {
                error = "unknown exception during initialize (see the D3D12 debug output)";
            }

            Release();
            return false;
        }

        // The render target on GPU1; recreated when the window size changes (waits for GPU1: the previous layer may
        // still be in use).
        void EnsureLayer(const uint32_t width, const uint32_t height)
        {
            if (layer && layerWidth == width && layerHeight == height)
            {
                return;
            }

            if (layer)
            {
                graphics1.Flush();
            }

            blurredLayer.Reset();
            layer = createTexture(secondaryDevice.Get(), width, height, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                  L"MgpuUiLayer Layer");
            secondaryDevice->CreateRenderTargetView(layer.Get(), nullptr, Rtv(kRtvLayer));

            layerWidth = width;
            layerHeight = height;
        }

        void EnsureBlurResources()
        {
            if (!blurPipeline)
            {
                CD3DX12_DESCRIPTOR_RANGE range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
                CD3DX12_ROOT_PARAMETER parameter;
                parameter.InitAsDescriptorTable(1, &range, D3D12_SHADER_VISIBILITY_PIXEL);
                const CD3DX12_ROOT_SIGNATURE_DESC signature(1, &parameter);
                ComPtr<ID3DBlob> serialized;
                check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr),
                      "D3D12SerializeRootSignature");
                check(secondaryDevice->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                                           IID_PPV_ARGS(&blurSignature)),
                      "CreateRootSignature");

                const ComPtr<ID3DBlob> vs = compile("VSMain", "vs_5_1");
                const ComPtr<ID3DBlob> ps = compile("PSMain", "ps_5_1");

                D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
                desc.pRootSignature = blurSignature.Get();
                desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
                desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
                desc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
                desc.SampleMask = UINT_MAX;
                desc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
                desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                desc.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
                desc.DepthStencilState.DepthEnable = FALSE;
                desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                desc.NumRenderTargets = 1;
                desc.RTVFormats[0] = kLayerFormat;
                desc.SampleDesc.Count = 1;
                check(secondaryDevice->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&blurPipeline)),
                      "CreateGraphicsPipelineState (UI blur)");
            }

            if (!blurredLayer)
            {
                blurredLayer = createTexture(secondaryDevice.Get(), layerWidth, layerHeight,
                                             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, L"MgpuUiLayer Blurred Layer");
                secondaryDevice->CreateShaderResourceView(layer.Get(), nullptr, SrvCpu(kSrvLayer));
                secondaryDevice->CreateRenderTargetView(blurredLayer.Get(), nullptr, Rtv(kRtvBlurred));
            }
        }

        // The layer is a render target here; leaves it a shader resource and the blurred layer a render target.
        void DrawBlur(ID3D12GraphicsCommandList* list)
        {
            NAU_GPU_TIMER_SRC(blurTimestamps.id(), "ui_blur_gpu1");
            const CD3DX12_RESOURCE_BARRIER barriers[] = {
                CD3DX12_RESOURCE_BARRIER::Transition(layer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                CD3DX12_RESOURCE_BARRIER::Transition(blurredLayer.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                     D3D12_RESOURCE_STATE_RENDER_TARGET)};
            list->ResourceBarrier(2, barriers);

            const D3D12_CPU_DESCRIPTOR_HANDLE target = Rtv(kRtvBlurred);
            list->OMSetRenderTargets(1, &target, FALSE, nullptr);
            list->SetGraphicsRootSignature(blurSignature.Get());
            list->SetPipelineState(blurPipeline.Get());
            list->SetGraphicsRootDescriptorTable(0, SrvGpu(kSrvLayer));
            const CD3DX12_VIEWPORT viewport(0.0f, 0.0f, static_cast<float>(layerWidth), static_cast<float>(layerHeight));
            const CD3DX12_RECT scissor(0, 0, static_cast<LONG>(layerWidth), static_cast<LONG>(layerHeight));
            list->RSSetViewports(1, &viewport);
            list->RSSetScissorRects(1, &scissor);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->DrawInstanced(3, 1, 0, 0);
        }

        void EnsureSlot(Slot& slot, const uint32_t width, const uint32_t height)
        {
            if (slot.local && slot.width == width && slot.height == height)
            {
                return;
            }

            const auto index = std::to_wstring(&slot - slots.data());
            slot.shared = SharedTexture();
            slot.shared.create(primaryDevice.Get(), secondaryDevice.Get(), width, height,
                               (L"MgpuUiLayer Shared " + index).c_str());
            // Nau copies from local memory: reading the shared heap (system memory) is left to the copy queue of GPU0,
            // so it does not take time from Nau's graphics queue.
            slot.local = createTexture(primaryDevice.Get(), width, height, D3D12_RESOURCE_FLAG_NONE,
                                       (L"MgpuUiLayer Local " + index).c_str());
            slot.width = width;
            slot.height = height;
        }

        // Dear ImGui's backend keeps one device in static state and takes over io.Fonts->TexID when it uploads its own
        // font atlas. Nau's renderer uses that field for its own texture on GPU0, so it is given back right away and
        // the id of GPU1 is kept here; the frame's draw commands get it in DrawImGui().
        bool EnsureImGui()
        {
            if (imguiReady)
            {
                return true;
            }
            if (ImGui::GetCurrentContext() == nullptr)
            {
                return false; // Nau has not initialized Dear ImGui yet
            }

            ImGuiIO& io = ImGui::GetIO();
            const ImTextureID nauFontTexId = io.Fonts->TexID;
            if (!ImGui_ImplDX12_Init(secondaryDevice.Get(), kImGuiFramesInFlight, kLayerFormat, srvHeap.Get(),
                                     SrvCpu(kSrvFont), SrvGpu(kSrvFont)))
            {
                error = "ImGui_ImplDX12_Init failed on GPU1";
                return false;
            }
            // Uploads the font atlas to GPU1 (blocking, once) and sets io.Fonts->TexID to its descriptor.
            if (!ImGui_ImplDX12_CreateDeviceObjects())
            {
                error = "ImGui_ImplDX12_CreateDeviceObjects failed on GPU1";
                ImGui_ImplDX12_Shutdown();
                io.Fonts->SetTexID(nauFontTexId);
                return false;
            }
            gpu1FontTexId = io.Fonts->TexID;
            io.Fonts->SetTexID(nauFontTexId);

            imguiReady = true;
            return true;
        }

        void ShutdownImGui()
        {
            if (!imguiReady)
            {
                return;
            }
            imguiReady = false;
            gpu1FontTexId = nullptr;

            // Shutdown clears io.Fonts->TexID, which belongs to Nau's renderer here.
            if (ImGui::GetCurrentContext() != nullptr)
            {
                ImGuiIO& io = ImGui::GetIO();
                const ImTextureID nauFontTexId = io.Fonts->TexID;
                ImGui_ImplDX12_Shutdown();
                io.Fonts->SetTexID(nauFontTexId);
            }
            else
            {
                ImGui_ImplDX12_Shutdown();
            }
        }

        // Every draw command of the frame is drawn with the font atlas of GPU1: the sample's windows use no other
        // texture. The ids of Nau are put back after the frame is recorded.
        void ReplaceTextureIds(ImDrawData* drawData)
        {
            savedTexIds.clear();
            for (int list = 0; list < drawData->CmdListsCount; ++list)
            {
                ImVector<ImDrawCmd>& commands = drawData->CmdLists[list]->CmdBuffer;
                for (int command = 0; command < commands.Size; ++command)
                {
                    savedTexIds.push_back(commands[command].TextureId);
                    commands[command].TextureId = gpu1FontTexId;
                }
            }
        }

        void RestoreTextureIds(ImDrawData* drawData)
        {
            size_t index = 0;
            for (int list = 0; list < drawData->CmdListsCount; ++list)
            {
                ImVector<ImDrawCmd>& commands = drawData->CmdLists[list]->CmdBuffer;
                for (int command = 0; command < commands.Size && index < savedTexIds.size(); ++command)
                {
                    commands[command].TextureId = savedTexIds[index++];
                }
            }
        }

        // The render target is already set and cleared by Submit(); the backend sets the viewport, the scissor of
        // every command, the pipeline and the buffers of this frame itself.
        void DrawImGui(ID3D12GraphicsCommandList* list, ImDrawData* drawData)
        {
            ReplaceTextureIds(drawData);
            ImGui_ImplDX12_NewFrame();
            ImGui_ImplDX12_RenderDrawData(drawData, list);
            RestoreTextureIds(drawData);
        }

        Slot* FreeSlot()
        {
            for (Slot& slot : slots)
            {
                if (slot.state == SlotState::Free)
                {
                    return &slot;
                }
            }
            return nullptr;
        }

        bool Submit(const FrameDesc& frame)
        {
            if (!ready || frame.width == 0 || frame.height == 0)
            {
                return false;
            }

            // GPU1 starts a new layer only when it has finished the previous one.
            CollectFinished();
            const bool rendering = std::any_of(slots.begin(), slots.end(), [](const Slot& item)
            {
                return item.state == SlotState::Rendering;
            });
            Slot* slot = rendering ? nullptr : FreeSlot();
            if (slot == nullptr)
            {
                ++stats.skippedBusy;
                return false;
            }

            try
            {
                EnsureLayer(frame.width, frame.height);
                EnsureSlot(*slot, frame.width, frame.height);
                if (frame.blur)
                {
                    EnsureBlurResources();
                }

                ID3D12GraphicsCommandList* list = slot->draw.Begin(secondaryDevice.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT);
                ID3D12DescriptorHeap* heaps[] = {srvHeap.Get()};
                list->SetDescriptorHeaps(1, heaps);

                transition(list, layer.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
                const D3D12_CPU_DESCRIPTOR_HANDLE layerRtv = Rtv(kRtvLayer);
                list->OMSetRenderTargets(1, &layerRtv, FALSE, nullptr);
                const FLOAT transparent[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                list->ClearRenderTargetView(layerRtv, transparent, 0, nullptr);

                auto* drawData = static_cast<ImDrawData*>(const_cast<void*>(frame.imguiDrawData));
                const bool hasImGui = drawData != nullptr && drawData->CmdListsCount > 0;
                if (hasImGui)
                {
                    if (!EnsureImGui())
                        throw std::runtime_error("GPU1 ImGui initialization failed");
                    DrawImGui(list, drawData);
                }
                else if (!frame.cocos && frame.fillRect[2] && frame.fillRect[3])
                {
                    // Test content: one rectangle, when the caller passes no ImGui frame.
                    const uint32_t x = std::min(frame.fillRect[0], frame.width);
                    const uint32_t y = std::min(frame.fillRect[1], frame.height);
                    const uint32_t right = std::min(frame.fillRect[0] + frame.fillRect[2], frame.width);
                    const uint32_t bottom = std::min(frame.fillRect[1] + frame.fillRect[3], frame.height);
                    if (right > x && bottom > y)
                    {
                        const D3D12_RECT rect = {static_cast<LONG>(x), static_cast<LONG>(y), static_cast<LONG>(right),
                                                 static_cast<LONG>(bottom)};
                        list->ClearRenderTargetView(layerRtv, frame.fillColor, 1, &rect);
                    }
                }

                if (frame.cocos)
                {
                    cocos.draw(secondaryDevice.Get(), list, *frame.cocos);
                    list->SetDescriptorHeaps(1, heaps);
                }
                ID3D12Resource* output = layer.Get();
                if (frame.blur)
                {
                    blurTimestamps.setCommandList(list);
                    DrawBlur(list);
                    blurTimestamps.resolve();
                    blurTimestamps.setCommandList(nullptr);
                    output = blurredLayer.Get();
                }

                // The output (the layer or its blurred copy) into the shared heap; everything back to COMMON.
                ID3D12Resource* shared = slot->shared.texture1.Get();
                const CD3DX12_RESOURCE_BARRIER toCopy[] = {
                    CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                         D3D12_RESOURCE_STATE_COPY_SOURCE),
                    CD3DX12_RESOURCE_BARRIER::Transition(shared, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
                list->ResourceBarrier(2, toCopy);
                list->CopyResource(shared, output);
                const CD3DX12_RESOURCE_BARRIER toCommon[] = {
                    CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                    CD3DX12_RESOURCE_BARRIER::Transition(shared, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON),
                    CD3DX12_RESOURCE_BARRIER::Transition(layer.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                         D3D12_RESOURCE_STATE_COMMON)};
                list->ResourceBarrier(frame.blur ? 3 : 2, toCommon);
                check(list->Close(), "ID3D12GraphicsCommandList::Close");

                slot->fenceValue = graphics1.ExecuteCommandList(list);
                if (frame.blur)
                {
                    blurTimestamps.submitted();
                }
                slot->state = SlotState::Rendering;
                slot->sequence = ++nextSequence;
                slot->userToken = frame.userToken;
                slot->blurred = frame.blur;
                slot->cocosDrawn = frame.cocos && !frame.cocos->batches.empty();
                slot->imguiDrawn = hasImGui;
                slot->submitted = Clock::now();
                ++stats.submitted;

                if (frame.waitForResult)
                {
                    // Synchronous mode: GPU1 draws, then the copy queue of GPU0 moves the layer, both waited for here.
                    graphics1.WaitForFenceValue(slot->fenceValue);
                    slot->state = SlotState::Drawn;
                    StartTransfer(*slot);
                    if (slot->state == SlotState::Transferring)
                    {
                        copy0.WaitForFenceValue(slot->transferFenceValue);
                        CollectFinished();
                    }
                }
                return true;
            }
            catch (const std::exception& e)
            {
                error = std::string("exception during submit: ") + e.what();
            }
            catch (...)
            {
                error = "unknown exception during submit (see the D3D12 debug output)";
            }

            blurTimestamps.setCommandList(nullptr);
            // A failed recording may contain pending uploads or an unclosed command list.
            // Never show a stale layer or submit that list again. GPU0 resumes local rendering.
            ready = false;
            ++stats.failed;
            return false;
        }

        // GPU0 copies the newest layer of GPU1 when its copy queue is free.
        void StartTransfer(Slot& slot)
        {
            try
            {
                ID3D12GraphicsCommandList* list = slot.copy.Begin(primaryDevice.Get(), D3D12_COMMAND_LIST_TYPE_COPY);
                ID3D12Resource* shared = slot.shared.texture0.Get();
                const CD3DX12_RESOURCE_BARRIER toCopy[] = {
                    CD3DX12_RESOURCE_BARRIER::Transition(shared, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                    CD3DX12_RESOURCE_BARRIER::Transition(slot.local.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                         D3D12_RESOURCE_STATE_COPY_DEST)};
                list->ResourceBarrier(2, toCopy);
                list->CopyResource(slot.local.Get(), shared);
                const CD3DX12_RESOURCE_BARRIER toCommon[] = {
                    CD3DX12_RESOURCE_BARRIER::Transition(shared, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                    CD3DX12_RESOURCE_BARRIER::Transition(slot.local.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                         D3D12_RESOURCE_STATE_COMMON)};
                list->ResourceBarrier(2, toCommon);
                check(list->Close(), "ID3D12GraphicsCommandList::Close");

                slot.transferFenceValue = copy0.ExecuteCommandList(list);
                slot.state = SlotState::Transferring;
                slot.drawn = Clock::now();
            }
            catch (const std::exception& e)
            {
                error = std::string("exception during the transfer to GPU0: ") + e.what();
                slot.state = SlotState::Free;
                ++stats.failed;
            }
        }

        void CollectFinished()
        {
            bool transferring = false;
            for (Slot& slot : slots)
            {
                if (slot.state == SlotState::Rendering && graphics1.IsFinish(slot.fenceValue))
                {
                    slot.state = SlotState::Drawn;
                }
                else if (slot.state == SlotState::Transferring)
                {
                    if (copy0.IsFinish(slot.transferFenceValue))
                    {
                        const Clock::time_point now = Clock::now();
                        slot.state = SlotState::Ready;
                        slot.latencyMs = std::chrono::duration<float, std::milli>(now - slot.submitted).count();
                        stats.lastLatencyMs = slot.latencyMs;
                        stats.lastTransferMs = std::chrono::duration<float, std::milli>(now - slot.drawn).count();
                        ++stats.completed;
                    }
                    else
                    {
                        transferring = true;
                    }
                }
            }

            if (transferring)
            {
                return;
            }

            // Only the newest drawn layer is worth the transfer; older ones are superseded.
            Slot* newest = nullptr;
            for (Slot& slot : slots)
            {
                if (slot.state == SlotState::Drawn && (newest == nullptr || slot.sequence > newest->sequence))
                {
                    newest = &slot;
                }
            }
            if (newest == nullptr)
            {
                return;
            }
            for (Slot& slot : slots)
            {
                if (slot.state == SlotState::Drawn && &slot != newest)
                {
                    slot.state = SlotState::Free;
                }
            }
            StartTransfer(*newest);
        }

        bool TakeReady(ReadyLayer& out)
        {
            if (!ready)
            {
                return false;
            }

            CollectFinished();

            Slot* newest = nullptr;
            for (Slot& slot : slots)
            {
                if (slot.state == SlotState::Ready && (newest == nullptr || slot.sequence > newest->sequence))
                {
                    newest = &slot;
                }
            }
            if (newest == nullptr)
            {
                return false;
            }

            // Older finished layers are superseded by the newest one.
            for (Slot& slot : slots)
            {
                if (slot.state == SlotState::Ready && &slot != newest)
                {
                    slot.state = SlotState::Free;
                }
            }

            newest->state = SlotState::Handed;
            out.slot = static_cast<uint32_t>(newest - slots.data());
            out.resource = newest->local.Get();
            out.width = newest->width;
            out.height = newest->height;
            out.userToken = newest->userToken;
            out.latencyMs = newest->latencyMs;
            out.blurred = newest->blurred;
            out.cocosDrawn = newest->cocosDrawn;
            out.imguiDrawn = newest->imguiDrawn;
            return true;
        }

        void ReleaseSlot(const uint32_t index)
        {
            if (index < kSlotCount && slots[index].state == SlotState::Handed)
            {
                slots[index].state = SlotState::Free;
            }
        }

        void Release()
        {
            ready = false;
            ShutdownImGui();

            // Waits for all work in flight on both GPUs.
            graphics1.Release();
            copy0.Release();

            for (Slot& slot : slots)
            {
                slot = Slot();
            }
            blurTimestamps.shutdown();
            queueMode = QueueMode::Shared;
            savedTexIds.clear();
            layer.Reset();
            blurredLayer.Reset();
            blurPipeline.Reset();
            blurSignature.Reset();
            rtvHeap.Reset();
            cocos = {};
            srvHeap.Reset();
            layerWidth = 0;
            layerHeight = 0;
            primaryDevice.Reset();
            secondaryDevice.Reset();
        }
    };

    LayerRenderer::LayerRenderer() : m_impl(std::make_unique<Impl>())
    {
    }

    LayerRenderer::~LayerRenderer()
    {
        shutdown();
    }

    bool LayerRenderer::initialize(ID3D12Device* nauDevice, const QueueMode queueMode)
    {
        if (m_impl->ready)
        {
            return true;
        }
        return m_impl->Initialize(nauDevice, queueMode);
    }

    bool LayerRenderer::isReady() const
    {
        return m_impl->ready;
    }

    void LayerRenderer::shutdown()
    {
        if (m_impl)
        {
            m_impl->Release();
        }
    }

    bool LayerRenderer::submit(const FrameDesc& frame)
    {
        return m_impl->Submit(frame);
    }

    bool LayerRenderer::takeReady(ReadyLayer& out)
    {
        return m_impl->TakeReady(out);
    }

    void LayerRenderer::release(const uint32_t slot)
    {
        m_impl->ReleaseSlot(slot);
    }

    const char* LayerRenderer::lastError() const
    {
        return m_impl->error.c_str();
    }

    const char* LayerRenderer::primaryAdapterName() const
    {
        return m_impl->primaryName.c_str();
    }

    const char* LayerRenderer::secondaryAdapterName() const
    {
        return m_impl->secondaryName.c_str();
    }

    const RendererStats& LayerRenderer::stats() const
    {
        return m_impl->stats;
    }
}  // namespace nau::mgpu::ui_layer
