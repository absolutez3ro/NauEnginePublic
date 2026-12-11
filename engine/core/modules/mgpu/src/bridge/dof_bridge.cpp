#include "nau/mgpu/bridge/dof_bridge.h"
#include "nau/mgpu/bridge/dof_frame_history.h"

#include <array>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <d3dcompiler.h>

#include "nau/mgpu/graphics/g_device.h"
#include "nau/mgpu/graphics/g_device_factory.h"
#include "nau/mgpu/utils/directx_headers.h"

namespace nau::mgpu::bridge
{
    using Microsoft::WRL::ComPtr;

    namespace
    {
        void check(HRESULT hr)
        {
            if (FAILED(hr))
                throw std::runtime_error("D3D12 HRESULT " + std::to_string(static_cast<uint32_t>(hr)));
        }

        struct Handle
        {
            HANDLE value = nullptr;
            ~Handle() { if (value) CloseHandle(value); }
        };

        void wait(ID3D12Fence* fence, UINT64 value, ID3D12Device* device)
        {
            Handle event;
            event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event.value) throw std::runtime_error("CreateEvent failed");
            check(fence->SetEventOnCompletion(value, event.value));
            while (fence->GetCompletedValue() < value)
            {
                const DWORD result = WaitForSingleObject(event.value, 250);
                if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT)
                    throw std::runtime_error("GPU fence wait failed");
                check(device->GetDeviceRemovedReason());
            }
            check(device->GetDeviceRemovedReason());
        }

        void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            if (before == after) return;
            auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource, before, after);
            list->ResourceBarrier(1, &barrier);
        }

        // Shared BUFFER transport also works when row-major texture sharing is unavailable.
        // Only local textures are sampled or used as UAVs, as in the reference copy path.
        struct Channel
        {
            ComPtr<ID3D12Heap> heaps[2];
            ComPtr<ID3D12Resource> buffers[2];
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};

            void create(ID3D12Device* primary, ID3D12Device* secondary,
                        DXGI_FORMAT format, UINT width, UINT height)
            {
                const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(format, width, height, 1, 1);
                UINT64 bytes = 0;
                primary->GetCopyableFootprints(&texture, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
                const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(bytes, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
                const auto allocation = primary->GetResourceAllocationInfo(0, 1, &buffer);
                if (allocation.SizeInBytes == UINT64_MAX) throw std::runtime_error("Invalid shared allocation");
                D3D12_HEAP_DESC heap = {};
                heap.SizeInBytes = allocation.SizeInBytes;
                heap.Alignment = allocation.Alignment;
                heap.Properties = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
                heap.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
                check(primary->CreateHeap(&heap, IID_PPV_ARGS(&heaps[0])));
                Handle handle;
                check(primary->CreateSharedHandle(heaps[0].Get(), nullptr, GENERIC_ALL, nullptr, &handle.value));
                check(secondary->OpenSharedHandle(handle.value, IID_PPV_ARGS(&heaps[1])));
                ID3D12Device* devices[] = {primary, secondary};
                for (UINT side = 0; side != 2; ++side)
                    check(devices[side]->CreatePlacedResource(heaps[side].Get(), 0, &buffer,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffers[side])));
            }

            void copy(ID3D12GraphicsCommandList* list, UINT side, ID3D12Resource* texture, bool toShared)
            {
                const auto state = toShared ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
                transition(list, buffers[side].Get(), D3D12_RESOURCE_STATE_COMMON, state);
                CD3DX12_TEXTURE_COPY_LOCATION tex(texture, 0);
                CD3DX12_TEXTURE_COPY_LOCATION buf(buffers[side].Get(), footprint);
                if (toShared) list->CopyTextureRegion(&buf, 0, 0, 0, &tex, nullptr);
                else list->CopyTextureRegion(&tex, 0, 0, 0, &buf, nullptr);
                transition(list, buffers[side].Get(), state, D3D12_RESOURCE_STATE_COMMON);
            }
        };

        enum Image { Color, Depth, Coc, Mask, Pyramid1, Pyramid2, Filled, Wmax, Filtered, ImageCount };
        struct ImageData
        {
            ComPtr<ID3D12Resource> texture;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            UINT width = 0, height = 0;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        };
        struct Pass
        {
            const char* macro;
            std::array<int, 3> inputs;
            Image output;
        };
        constexpr Pass passes[] = {
            {"DOF_PASS_COC", {Depth, -1, -1}, Coc},
            {"DOF_PASS_HOLES", {Depth, -1, -1}, Mask},
            {"DOF_PASS_PYRAMID1", {Color, Mask, -1}, Pyramid1},
            {"DOF_PASS_PYRAMID2", {Pyramid1, -1, -1}, Pyramid2},
            {"DOF_PASS_PATCH2", {Color, Mask, -1}, Pyramid2},
            {"DOF_PASS_PATCH1", {Color, Pyramid2, Mask}, Pyramid1},
            {"DOF_PASS_PATCH0", {Color, Pyramid1, Mask}, Filled},
            {"DOF_PASS_WMAX", {Mask, Coc, -1}, Wmax},
            {"DOF_PASS_WFILTER", {Wmax, -1, -1}, Filtered}
        };
        constexpr UINT passCount = static_cast<UINT>(sizeof(passes) / sizeof(passes[0]));
    }

    struct DofBridge::Impl
    {
        ComPtr<ID3D12Device> primary;
        ComPtr<ID3D12CommandQueue> primaryQueue;
        std::shared_ptr<GDevice> secondary;
        ComPtr<ID3D12RootSignature> root;
        std::array<ComPtr<ID3D12PipelineState>, passCount> pipelines;
        // Separate timelines: only GPU0 signals inputReady/released; only GPU1 signals outputReady.
        // A single fence with alternating signals could let input N bypass output N-1.
        ComPtr<ID3D12Fence> inputReady, inputReadyOnSecondary;
        ComPtr<ID3D12Fence> outputReady, outputReadyOnPrimary, released;
        ComPtr<ID3D12CommandQueue> secondaryQueue;
        ComPtr<ID3D12Fence> secondaryDrain;
        UINT64 drainSerial = 0;
        struct Frame
        {
            std::array<ImageData, ImageCount> images;
            std::array<Channel, 4> channels;
            ComPtr<ID3D12DescriptorHeap> descriptors;
            ComPtr<ID3D12CommandAllocator> allocator;
            ComPtr<ID3D12GraphicsCommandList> list;
            std::array<ComPtr<ID3D12Resource>, 4> retainedNauResources;
            UINT64 secondaryValue = 0, releaseValue = 0;
        };
        std::array<Frame, DofFrameHistory::SlotCount> frames;
        DofFrameHistory history;
        UINT64 lastResultValue = 0;
        UINT width = 0, height = 0, descriptorSize = 0;
        bool failed = false;
        std::string error, adapterName;

        void retire(Frame& frame)
        {
            if (frame.secondaryValue) wait(outputReadyOnPrimary.Get(), frame.secondaryValue, secondary->getDxDevice().Get());
            if (frame.releaseValue) wait(released.Get(), frame.releaseValue, primary.Get());
        }

        void drain()
        {
            if (!primary || !secondary) return;
            // Independent retirement timeline; never advance outputReady beyond submitted frames.
            if (secondaryQueue && secondaryDrain)
            {
                check(secondaryQueue->Signal(secondaryDrain.Get(), ++drainSerial));
                wait(secondaryDrain.Get(), drainSerial, secondary->getDxDevice().Get());
            }
            for (auto& frame : frames)
                if (frame.releaseValue) wait(released.Get(), frame.releaseValue, primary.Get());
        }

        void protectRecordedWork(const DofHostCommands& host) noexcept
        {
            // A failed partial recording still owns buffers until Nau reaches this trailing signal.
            try
            {
                if (host.fence && host.fence(host.user, released.Get(), history.nextValue(), false))
                    for (auto& frame : frames) frame.releaseValue = history.nextValue();
            }
            catch (...) {}
        }

        ~Impl()
        {
            try { drain(); }
            catch (...) { /* Lost devices are handled by the caller/driver; destructors must not throw. */ }
        }

        void createPipelines()
        {
            CD3DX12_DESCRIPTOR_RANGE srv, uav;
            srv.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0);
            uav.Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
            CD3DX12_ROOT_PARAMETER parameters[3];
            parameters[0].InitAsConstants(8, 0);
            parameters[1].InitAsDescriptorTable(1, &srv);
            parameters[2].InitAsDescriptorTable(1, &uav);
            CD3DX12_ROOT_SIGNATURE_DESC desc(3, parameters);
            ComPtr<ID3DBlob> blob, errors;
            check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors));
            auto device = secondary->getDxDevice();
            check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));

            wchar_t executable[32768];
            const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
            if (!length || length >= 32768) throw std::runtime_error("Executable path unavailable");
            std::wstring path(executable, length);
            path.resize(path.find_last_of(L"\\/") + 1);
            path += L"Shaders/DOF/dof_pipeline.hlsl";
            for (UINT i = 0; i < passCount; ++i)
            {
                const D3D_SHADER_MACRO macros[] = {{passes[i].macro, "1"}, {nullptr, nullptr}};
                const HRESULT hr = D3DCompileFromFile(path.c_str(), macros, D3D_COMPILE_STANDARD_FILE_INCLUDE,
                    "CSMain", "cs_5_1", D3DCOMPILE_ENABLE_STRICTNESS, 0, &blob, &errors);
                if (FAILED(hr))
                    throw std::runtime_error(errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()),
                        errors->GetBufferSize()) : "DOF shader missing or failed to compile");
                D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
                pso.pRootSignature = root.Get();
                pso.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
                check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipelines[i])));
                blob.Reset();
                errors.Reset();
            }
        }

        void initialize(ID3D12Device* device, ID3D12CommandQueue* queue)
        {
            primary = device;
            primaryQueue = queue;
            const LUID luid = primary->GetAdapterLuid();
            // Do not initialize the module factory on a one-adapter machine: its
            // enumeration creates devices/queues before the transfer test rejects it.
            ComPtr<IDXGIFactory1> factory;
            check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
            bool hasSecondary = false;
            for (UINT i = 0; ; ++i)
            {
                ComPtr<IDXGIAdapter1> adapter;
                const HRESULT hr = factory->EnumAdapters1(i, &adapter);
                if (hr == DXGI_ERROR_NOT_FOUND) break;
                check(hr);
                DXGI_ADAPTER_DESC1 desc = {};
                check(adapter->GetDesc1(&desc));
                if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
                if (desc.AdapterLuid.HighPart == luid.HighPart && desc.AdapterLuid.LowPart == luid.LowPart) continue;
                if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr)))
                {
                    hasSecondary = true;
                    break;
                }
            }
            if (!hasSecondary) throw std::runtime_error("no suitable secondary hardware GPU (preflight)");
            GDeviceFactory::setDebugLayerEnabled(false);
            for (const auto& candidate : GDeviceFactory::getAllDevices(false))
            {
                const LUID other = candidate->getDxDevice()->GetAdapterLuid();
                if (other.HighPart != luid.HighPart || other.LowPart != luid.LowPart)
                {
                    secondary = candidate;
                    break;
                }
            }
            if (!secondary) throw std::runtime_error("no suitable secondary hardware GPU");
            const auto name = secondary->getName();
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0, nullptr, nullptr);
            adapterName.resize(bytes);
            WideCharToMultiByte(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), adapterName.data(), bytes, nullptr, nullptr);
            auto shareFence = [](ID3D12Device* owner, ID3D12Device* other,
                                 ComPtr<ID3D12Fence>& local, ComPtr<ID3D12Fence>& remote)
            {
                check(owner->CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER,
                    IID_PPV_ARGS(&local)));
                Handle handle;
                check(owner->CreateSharedHandle(local.Get(), nullptr, GENERIC_ALL, nullptr, &handle.value));
                check(other->OpenSharedHandle(handle.value, IID_PPV_ARGS(&remote)));
            };
            auto second = secondary->getDxDevice();
            shareFence(primary.Get(), second.Get(), inputReady, inputReadyOnSecondary);
            shareFence(second.Get(), primary.Get(), outputReady, outputReadyOnPrimary);
            check(primary->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&released)));
            // Own queue/allocators: DOF must not enqueue waits into the shadows module's pooled queue.
            D3D12_COMMAND_QUEUE_DESC queueDesc = {};
            queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            check(second->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&secondaryQueue)));
            check(second->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&secondaryDrain)));
            createPipelines();
        }

        void createFrame(Frame& frame, UINT w, UINT h)
        {
            auto device = secondary->getDxDevice();
            auto& images = frame.images;
            auto& channels = frame.channels;
            auto& descriptors = frame.descriptors;
            const UINT halfW = (w / 2) ? w / 2 : 1, halfH = (h / 2) ? h / 2 : 1;
            const UINT quarterW = (w / 4) ? w / 4 : 1, quarterH = (h / 4) ? h / 4 : 1;
            const DXGI_FORMAT formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT,
                DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT};
            images = {};
            channels = {};
            for (int i = 0; i < ImageCount; ++i)
            {
                auto& image = images[i];
                image.format = formats[i];
                image.width = i == Pyramid1 ? halfW : i == Pyramid2 ? quarterW : w;
                image.height = i == Pyramid1 ? halfH : i == Pyramid2 ? quarterH : h;
                const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(image.format, image.width, image.height, 1, 1,
                    1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
                check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&image.texture)));
            }
            channels[0].create(primary.Get(), device.Get(), formats[Color], w, h);
            channels[1].create(primary.Get(), device.Get(), formats[Depth], w, h);
            channels[2].create(primary.Get(), device.Get(), formats[Filled], w, h);
            channels[3].create(primary.Get(), device.Get(), formats[Filtered], w, h);

            D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
            heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heapDesc.NumDescriptors = passCount * 4;
            heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            descriptors.Reset();
            check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&descriptors)));
            descriptorSize = device->GetDescriptorHandleIncrementSize(heapDesc.Type);
            for (UINT pass = 0; pass < passCount; ++pass)
            {
                for (UINT slot = 0; slot < 3; ++slot)
                {
                    const int input = passes[pass].inputs[slot];
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
                    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    srv.Texture2D.MipLevels = 1;
                    srv.Format = input < 0 ? DXGI_FORMAT_R32_FLOAT : images[input].format;
                    device->CreateShaderResourceView(input < 0 ? nullptr : images[input].texture.Get(), &srv,
                        CD3DX12_CPU_DESCRIPTOR_HANDLE(descriptors->GetCPUDescriptorHandleForHeapStart(),
                            pass * 4 + slot, descriptorSize));
                }
                const auto& output = images[passes[pass].output];
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
                uav.Format = output.format;
                uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(output.texture.Get(), nullptr, &uav,
                    CD3DX12_CPU_DESCRIPTOR_HANDLE(descriptors->GetCPUDescriptorHandleForHeapStart(),
                        pass * 4 + 3, descriptorSize));
            }
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator)));
            check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frame.allocator.Get(), nullptr,
                IID_PPV_ARGS(&frame.list)));
            check(frame.list->Close());
        }

        void resize(UINT w, UINT h)
        {
            drain();
            frames = {};
            history.invalidate();
            lastResultValue = 0;
            width = height = 0; // partial allocation failure must not look ready
            for (auto& frame : frames) createFrame(frame, w, h);
            width = w;
            height = h;
        }

        void imageState(Frame& frame, ID3D12GraphicsCommandList* list, Image index, D3D12_RESOURCE_STATES state)
        {
            auto& image = frame.images[index];
            transition(list, image.texture.Get(), image.state, state);
            image.state = state;
        }

        DofResult execute(ID3D12Resource* color, ID3D12Resource* depth,
                          ID3D12Resource* filled, ID3D12Resource* filtered, const DofParameters& params,
                          const DofHostCommands& host)
        {
            bool primaryCommandsRecorded = false;
            try
            {
                check(primary->GetDeviceRemovedReason());
                check(secondary->getDxDevice()->GetDeviceRemovedReason());
                if (!host.copy || !host.fence) throw std::runtime_error("DOF host command recorder unavailable");
                auto& frame = frames[history.currentSlot()];
                retire(frame); // bounded ring: CPU waits only when reusing a still-busy slot
                auto& images = frame.images;
                auto& channels = frame.channels;
                auto& descriptors = frame.descriptors;
                const std::array<ID3D12Resource*, 4> resources = {color, depth, filled, filtered};
                const Image indices[] = {Color, Depth, Filled, Filtered};
                for (UINT i = 0; i < 4; ++i)
                {
                    if (!resources[i]) throw std::runtime_error("null DOF resource");
                    const auto desc = resources[i]->GetDesc();
                    const DXGI_FORMAT format = images[indices[i]].format;
                    const bool compatible = desc.Format == format ||
                        (format == DXGI_FORMAT_R16G16B16A16_FLOAT && desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) ||
                        (format == DXGI_FORMAT_R32_FLOAT && desc.Format == DXGI_FORMAT_R32_TYPELESS) ||
                        (format == DXGI_FORMAT_R16_FLOAT && desc.Format == DXGI_FORMAT_R16_TYPELESS);
                    if (!compatible || desc.Width != width || desc.Height != height || desc.SampleDesc.Count != 1 ||
                        desc.MipLevels != 1 || desc.DepthOrArraySize != 1)
                        throw std::runtime_error("unsupported DOF resource format, dimensions or sample count");
                    ComPtr<ID3D12Device> owner;
                    check(resources[i]->GetDevice(IID_PPV_ARGS(&owner)));
                    if (owner.Get() != primary.Get()) throw std::runtime_error("DOF resource belongs to another device");
                    frame.retainedNauResources[i] = resources[i];
                }

                check(frame.allocator->Reset());
                check(frame.list->Reset(frame.allocator.Get(), nullptr));
                auto list = frame.list;
                imageState(frame, list.Get(), Color, D3D12_RESOURCE_STATE_COPY_DEST);
                imageState(frame, list.Get(), Depth, D3D12_RESOURCE_STATE_COPY_DEST);
                channels[0].copy(list.Get(), 1, images[Color].texture.Get(), false);
                channels[1].copy(list.Get(), 1, images[Depth].texture.Get(), false);
                ID3D12DescriptorHeap* heaps[] = {descriptors.Get()};
                list->SetDescriptorHeaps(1, heaps);
                list->SetComputeRootSignature(root.Get());
                for (UINT i = 0; i < passCount; ++i)
                {
                    const auto& pass = passes[i];
                    for (int input : pass.inputs)
                        if (input >= 0) imageState(frame, list.Get(), static_cast<Image>(input), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    imageState(frame, list.Get(), pass.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    float constants[8] = {};
                    if (i < 2)
                    {
                        constants[0] = params.focusDistance; constants[1] = params.focusRange;
                        constants[2] = params.farZ; constants[3] = 0; constants[4] = params.maxCoC;
                    }
                    else if (pass.output == Wmax)
                    {
                        constants[0] = params.maxCoC; constants[1] = params.taps;
                    }
                    else if (pass.output == Filtered) constants[0] = params.filterRadius;
                    list->SetComputeRoot32BitConstants(0, 8, constants, 0);
                    list->SetComputeRootDescriptorTable(1, CD3DX12_GPU_DESCRIPTOR_HANDLE(
                        descriptors->GetGPUDescriptorHandleForHeapStart(), i * 4, descriptorSize));
                    list->SetComputeRootDescriptorTable(2, CD3DX12_GPU_DESCRIPTOR_HANDLE(
                        descriptors->GetGPUDescriptorHandleForHeapStart(), i * 4 + 3, descriptorSize));
                    list->SetPipelineState(pipelines[i].Get());
                    const auto& output = images[pass.output];
                    list->Dispatch((output.width + 7) / 8, (output.height + 7) / 8, 1);
                    auto barrier = CD3DX12_RESOURCE_BARRIER::UAV(output.texture.Get());
                    list->ResourceBarrier(1, &barrier);
                }
                imageState(frame, list.Get(), Filled, D3D12_RESOURCE_STATE_COPY_SOURCE);
                imageState(frame, list.Get(), Filtered, D3D12_RESOURCE_STATE_COPY_SOURCE);
                channels[2].copy(list.Get(), 1, images[Filled].texture.Get(), true);
                channels[3].copy(list.Get(), 1, images[Filtered].texture.Get(), true);
                check(list->Close());

                const UINT64 value = history.nextValue();
                auto require = [](bool ok) { if (!ok) throw std::runtime_error("Nau rejected DOF transfer command"); };
                primaryCommandsRecorded = true;
                // These callbacks enqueue tracked copies and signals into Nau's worker stream.
                // No raw GPU0 submission, finish_render_commands(), or CPU wait for current GPU1 work.
                require(host.copy(host.user, 0, channels[0].buffers[0].Get(), true, images[Color].format));
                require(host.copy(host.user, 1, channels[1].buffers[0].Get(), true, images[Depth].format));
                require(host.fence(host.user, inputReady.Get(), value, false));

                check(secondaryQueue->Wait(inputReadyOnSecondary.Get(), value));
                ID3D12CommandList* lists[] = {list.Get()};
                secondaryQueue->ExecuteCommandLists(1, lists);
                check(secondaryQueue->Signal(outputReady.Get(), value));
                frame.secondaryValue = value;
                frame.releaseValue = 0;

                const bool havePrevious = history.hasPrevious();
                lastResultValue = havePrevious ? history.previousValue() : 0;
                if (havePrevious)
                {
                    auto& previous = frames[history.previousSlot()];
                    const UINT64 previousValue = history.previousValue();
                    // Wait for N-1 on GPU0 only. GPU1 is free to continue computing N.
                    require(host.fence(host.user, outputReadyOnPrimary.Get(), previousValue, true));
                    require(host.copy(host.user, 2, previous.channels[2].buffers[0].Get(), false, images[Filled].format));
                    require(host.copy(host.user, 3, previous.channels[3].buffers[0].Get(), false, images[Filtered].format));
                    require(host.fence(host.user, released.Get(), previousValue, false));
                    previous.releaseValue = previousValue;
                }
                history.commit();
                primaryCommandsRecorded = false;
                return havePrevious ? DofResult::Completed : DofResult::WarmingUp;
            }
            catch (const std::exception& exception)
            {
                failed = true;
                error = exception.what();
                // A previously queued GPU0 wait must not remain stuck on a removed GPU1.
                // This is error retirement, not publication of a valid DOF result.
                const bool secondaryLost = FAILED(secondary->getDxDevice()->GetDeviceRemovedReason());
                if (secondaryLost)
                    outputReadyOnPrimary->Signal(history.nextValue());
                if (primaryCommandsRecorded) protectRecordedWork(host);
                return primaryCommandsRecorded || secondaryLost || FAILED(primary->GetDeviceRemovedReason())
                    ? DofResult::PrimaryFailure : DofResult::Fallback;
            }
            catch (...)
            {
                // The team's DxException does not derive from std::exception.
                failed = true;
                error = "Mgpu command submission failed (see D3D12 diagnostics)";
                const bool secondaryLost = FAILED(secondary->getDxDevice()->GetDeviceRemovedReason());
                if (secondaryLost)
                    outputReadyOnPrimary->Signal(history.nextValue());
                if (primaryCommandsRecorded) protectRecordedWork(host);
                return primaryCommandsRecorded || secondaryLost || FAILED(primary->GetDeviceRemovedReason())
                    ? DofResult::PrimaryFailure : DofResult::Fallback;
            }
        }
    };

    DofBridge::DofBridge() : m_impl(std::make_unique<Impl>()) {}
    DofBridge::~DofBridge() = default;

    bool DofBridge::prepare(void* device, void* queue, uint32_t width, uint32_t height)
    {
        if (m_impl->failed) return false;
        try
        {
            if (!device || !queue || !width || !height || width > 16384 || height > 16384)
                throw std::runtime_error("invalid DOF device, queue or dimensions");
            if (!m_impl->primary) m_impl->initialize(static_cast<ID3D12Device*>(device), static_cast<ID3D12CommandQueue*>(queue));
            if (m_impl->primary.Get() != device) throw std::runtime_error("primary device changed; recreate DOF bridge");
            if (width != m_impl->width || height != m_impl->height) m_impl->resize(width, height);
            return true;
        }
        catch (const std::exception& error)
        {
            m_impl->failed = true;
            m_impl->error = error.what();
            return false;
        }
        catch (...)
        {
            m_impl->failed = true;
            m_impl->error = "Mgpu device initialization failed (see D3D12 diagnostics)";
            return false;
        }
    }

    DofResult DofBridge::execute(void* color, void* depth, void* filled, void* filtered,
                                 const DofParameters& params, const DofHostCommands& host)
    {
        if (m_impl->failed || !m_impl->width) return DofResult::Fallback;
        return m_impl->execute(static_cast<ID3D12Resource*>(color), static_cast<ID3D12Resource*>(depth),
            static_cast<ID3D12Resource*>(filled), static_cast<ID3D12Resource*>(filtered), params, host);
    }

    void DofBridge::invalidateHistory()
    {
        m_impl->history.invalidate();
        m_impl->lastResultValue = 0;
    }

    uint64_t DofBridge::submittedFrame() const { return m_impl->history.nextValue() - 1; }
    uint64_t DofBridge::resultFrame() const { return m_impl->lastResultValue; }

    const char* DofBridge::lastError() const { return m_impl->error.c_str(); }
    const char* DofBridge::secondaryAdapterName() const { return m_impl->adapterName.c_str(); }
}
