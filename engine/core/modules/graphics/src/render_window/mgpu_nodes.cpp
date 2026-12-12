// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#include <imgui.h>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "nau/3d/dag_drv3d.h"
#include "nau/3d/dag_drv3dCmd.h"
#include "nau/diag/logging.h"
#include "nau/gpu_profiler/gpu_profiler.h"
#include "nau/gui/dag_imgui.h"
#include "nau/service/service_provider.h"
#include "nau/ui.h"
#include "render/daBfg/bfg.h"
#include "render_window_impl.h"

namespace nau::render
{
#if defined(NAU_ENABLE_MGPU)
    namespace
    {
        void copyText(char* destination, const size_t capacity, const char* source)
        {
            std::strncpy(destination, source != nullptr ? source : "", capacity - 1);
            destination[capacity - 1] = '\0';
        }
    }  // namespace
#endif

    void RenderWindowImpl::createMgpuNodes()
    {
#if defined(NAU_ENABLE_MGPU)
        // The node has its own handle and does not belong to a render stage, so disabling a stage does not remove it.
        // While the Mgpu path is switched off the node returns at once.
        m_mgpuNode = dabfg::register_node(nau::utils::format("{}_{}", "mgpu_transfer", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            registry.orderMeAfter(nau::utils::format("{}_{}", "post_fx_nodes", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            return [this]()
            {
                updateMgpuTransfer();
            };
        });
#endif
    }

#if defined(NAU_ENABLE_MGPU)

    void RenderWindowImpl::releaseMgpuTransfer()
    {
        m_mgpuTransfer.bridge.shutdown();
        m_mgpuTransfer.targetTexture.close();
        m_mgpuTransfer.stagingTexture.close();
        m_mgpuTransfer.initAttempted = false;
        m_mgpuTransfer.hasImage = false;
        m_mgpuTransfer.frameCounter = 0;
        m_mgpuTransfer.reportedFailures = 0;
        m_mgpuTransfer.imagesSinceReport = 0;
        m_mgpuTransfer.imagesPerSecond = 0;
    }

    void RenderWindowImpl::publishMgpuStatus() const
    {
        const MgpuTransferState& state = m_mgpuTransfer;
        const nau::mgpu::bridge::TransferStats& stats = state.bridge.stats();

        nau::mgpu::bridge::Status status;
        status.ready = state.bridge.isReady();
        copyText(status.primaryAdapter, sizeof(status.primaryAdapter), state.bridge.primaryAdapterName());
        copyText(status.secondaryAdapter, sizeof(status.secondaryAdapter), state.bridge.secondaryAdapterName());
        copyText(status.lastError, sizeof(status.lastError), state.bridge.lastError());
        status.imagesPerSecond = state.imagesPerSecond;
        status.latencyMs = stats.lastLatencyMs;
        status.imagesOk = stats.imagesOk;
        status.imagesFailed = stats.imagesFailed;
        nau::mgpu::bridge::publishStatus(status);
    }

    void RenderWindowImpl::uploadMgpuImage()
    {
        MgpuTransferState& state = m_mgpuTransfer;
        const nau::mgpu::bridge::TransferInfo& info = state.bridge.info();

        if (!state.stagingTexture)
        {
            state.stagingTexture = dag::create_tex(nullptr, static_cast<int>(info.width), static_cast<int>(info.height), TEXFMT_R8G8B8A8 | TEXCF_SYSMEM | TEXCF_DYNAMIC | TEXCF_READABLE | TEXCF_LINEAR_LAYOUT, 1, "mgpu_transfer_staging");
        }
        if (!state.targetTexture)
        {
            state.targetTexture = dag::create_tex(nullptr, static_cast<int>(info.width), static_cast<int>(info.height), TEXFMT_R8G8B8A8 | TEXCF_UPDATE_DESTINATION, 1, "mgpu_transfer_tex");
        }

        if (!state.stagingTexture || !state.targetTexture)
        {
            NAU_LOG_ERROR("mgpu transfer: could not create the textures of the engine");
            return;
        }

        void* locked = nullptr;
        int stride = 0;
        if (!state.stagingTexture.get()->lockimg(&locked, stride, 0, TEXLOCK_WRITE | TEXLOCK_RAWDATA))
        {
            NAU_LOG_ERROR("mgpu transfer: could not lock the staging texture");
            return;
        }

        const uint8_t* source = static_cast<const uint8_t*>(state.bridge.pixels());
        uint8_t* destination = static_cast<uint8_t*>(locked);
        for (uint32_t y = 0; y < info.height; ++y)
        {
            std::memcpy(destination + static_cast<size_t>(y) * stride, source + static_cast<size_t>(y) * info.rowPitch, info.rowPitch);
        }
        state.stagingTexture.get()->unlockimg();

        if (!state.targetTexture.get()->update(state.stagingTexture.get()))
        {
            NAU_LOG_ERROR("mgpu transfer: could not update the display texture");
            return;
        }
        state.hasImage = true;
    }

    void RenderWindowImpl::updateMgpuTransfer()
    {
        MgpuTransferState& state = m_mgpuTransfer;

        if (!nau::mgpu::bridge::isEnabled())
        {
            if (state.initAttempted)
            {
                releaseMgpuTransfer();
                publishMgpuStatus();
                NAU_LOG_INFO("mgpu transfer: switched off, only the scene is shown");
            }
            return;
        }

        if (!state.initAttempted)
        {
            state.initAttempted = true;
            state.lastReport = std::chrono::steady_clock::now();

            if (state.bridge.initialize(static_cast<ID3D12Device*>(d3d::get_device())))
            {
                NAU_LOG_INFO("mgpu transfer: ready, primary adapter '{}', secondary adapter '{}'", state.bridge.primaryAdapterName(), state.bridge.secondaryAdapterName());
            }
            else
            {
                NAU_LOG_WARNING("mgpu transfer: not available, only the scene is shown: {}", state.bridge.lastError());
            }
            publishMgpuStatus();
        }

        if (!state.bridge.isReady())
        {
            return;
        }

        const uint32_t frame = state.frameCounter++;
        if (state.bridge.pump(frame))
        {
            uploadMgpuImage();
            ++state.imagesSinceReport;
        }

        const nau::mgpu::bridge::TransferStats& stats = state.bridge.stats();
        if (stats.imagesFailed != state.reportedFailures)
        {
            NAU_LOG_ERROR("mgpu transfer: {} image(s) failed: {} (received {:016x}, produced {:016x})", stats.imagesFailed - state.reportedFailures, state.bridge.lastError(), state.bridge.info().checksum, state.bridge.info().expectedChecksum);
            state.reportedFailures = stats.imagesFailed;
        }
        if (!state.bridge.isReady())
        {
            state.hasImage = false;
            publishMgpuStatus();
            return;
        }

        // The scene and the image of the secondary adapter take turns on screen. A scene frame leaves the back buffer
        // as it is, an image frame covers it with the newest image.
        const bool imageFrame = (frame / MGPU_ALTERNATE_PERIOD_FRAMES) % 2 == 1;
        if (imageFrame && state.hasImage)
        {
            if (!d3d::stretch_rect(state.targetTexture.get(), d3d::get_back_buffer_rt(m_swapchain)))
            {
                NAU_LOG_ERROR("mgpu transfer: could not copy the image to the back buffer");
            }
        }

        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        const float elapsed = std::chrono::duration<float>(now - state.lastReport).count();
        if (elapsed >= MGPU_REPORT_PERIOD_SECONDS)
        {
            state.imagesPerSecond = static_cast<float>(state.imagesSinceReport) / elapsed;
            state.imagesSinceReport = 0;
            state.lastReport = now;
            publishMgpuStatus();

            NAU_LOG_INFO("mgpu transfer: {:.1f} images per second from '{}', latency {:.1f} ms, {} ok, {} failed", state.imagesPerSecond, state.bridge.secondaryAdapterName(), stats.lastLatencyMs, stats.imagesOk, stats.imagesFailed);
        }
    }


    namespace
    {
        // 64-bit hash of what GPU1 would draw: eight bytes per step, so even a heavy ImGui frame (a few MB of
        // vertices) costs a fraction of a millisecond.
        struct UiFrameHash
        {
            uint64_t value = 1469598103934665603ull;

            void add(const void* data, const size_t size)
            {
                const auto* bytes = static_cast<const uint8_t*>(data);
                size_t i = 0;
                for (; i + sizeof(uint64_t) <= size; i += sizeof(uint64_t))
                {
                    uint64_t word = 0;
                    std::memcpy(&word, bytes + i, sizeof(word));
                    value = (value ^ word) * 1099511628211ull;
                    value ^= value >> 29;
                }
                for (; i < size; ++i)
                {
                    value = (value ^ bytes[i]) * 1099511628211ull;
                }
            }

            template <class T>
            void add(const T& item)
            {
                add(&item, sizeof(T));
            }
        };

        // Everything of a cocos frame that decides what GPU1 draws: the commands with their parameters and the bytes
        // they use (vertices, indices, constants, texture contents sent with the frame).
        void hashDrawFrame(UiFrameHash& hash, const nau::ui::DrawFrame& frame)
        {
            hash.add(frame.data.data(), frame.data.size());
            for (const auto& command : frame.commands)
            {
                hash.add(command.type);
                hash.add(command.index);
            }
            for (const auto& texture : frame.textures)
            {
                hash.add(texture.id);
                hash.add(texture.format);
                hash.add(texture.width);
                hash.add(texture.height);
                hash.add(texture.mipLevels);
                hash.add(texture.renderTarget);
            }
            for (const auto& upload : frame.uploads)
            {
                hash.add(upload.texture);
                hash.add(upload.level);
                hash.add(upload.x);
                hash.add(upload.y);
                hash.add(upload.width);
                hash.add(upload.height);
            }
            hash.add(frame.mipGenerations.data(), frame.mipGenerations.size() * sizeof(uint32_t));
            for (const auto& target : frame.targets)
            {
                hash.add(target.color);
                hash.add(target.depth);
                hash.add(target.internalDepth);
            }
            for (const auto& clear : frame.clears)
            {
                hash.add(clear.mask);
                hash.add(clear.color);
                hash.add(clear.depth);
                hash.add(clear.stencil);
            }
            for (const auto& draw : frame.draws)
            {
                hash.add(draw.program);
                hash.add(draw.state); // shaders::RenderState: packed fields
                for (uint32_t i = 0; i < draw.elementCount; ++i)
                {
                    hash.add(draw.elements[i].semantic); // static strings of the shader header compiler
                    hash.add(draw.elements[i].semanticIndex);
                    hash.add(draw.elements[i].vsdt);
                    hash.add(draw.elements[i].offset);
                }
                hash.add(draw.stride);
                hash.add(draw.primitive);
                hash.add(draw.count);
                hash.add(draw.first);
                hash.add(draw.indexSize);
                hash.add(draw.vertices);
                hash.add(draw.indices);
                hash.add(draw.uniforms);
                for (const auto& binding : draw.textures)
                {
                    hash.add(binding.texture);
                    hash.add(binding.sampler);
                }
                hash.add(draw.viewport);
                hash.add(draw.scissor);
            }
        }

        // The layer GPU1 draws for this frame is the same as the last one when the layer size, the cocos frame and the
        // ImGui draw data (vertices, indices, clip rectangles, textures) are the same; without them, the test rectangle.
        uint64_t hashUiFrame(const ImDrawData* drawData, const nau::mgpu::ui_layer::FrameDesc& frame)
        {
            UiFrameHash hash;
            hash.add(frame.width);
            hash.add(frame.height);
            hash.add(frame.blur);
            hash.add(frame.cocos != nullptr);
            if (frame.cocos)
            {
                hashDrawFrame(hash, *frame.cocos);
            }
            if (drawData == nullptr)
            {
                hash.add(frame.fillColor);
                hash.add(frame.fillRect);
                return hash.value;
            }

            hash.add(drawData->DisplayPos);
            hash.add(drawData->DisplaySize);
            hash.add(drawData->CmdListsCount);
            for (int list = 0; list < drawData->CmdListsCount; ++list)
            {
                const ImDrawList* drawList = drawData->CmdLists[list];
                hash.add(drawList->VtxBuffer.Data, static_cast<size_t>(drawList->VtxBuffer.Size) * sizeof(ImDrawVert));
                hash.add(drawList->IdxBuffer.Data, static_cast<size_t>(drawList->IdxBuffer.Size) * sizeof(ImDrawIdx));
                for (const ImDrawCmd& command : drawList->CmdBuffer)
                {
                    hash.add(command.ClipRect);
                    hash.add(command.TextureId);
                    hash.add(command.VtxOffset);
                    hash.add(command.IdxOffset);
                    hash.add(command.ElemCount);
                    hash.add(command.UserCallback != nullptr);
                }
            }
            return hash.value;
        }
    }  // namespace

    RenderWindowImpl::MgpuUiLayerState::~MgpuUiLayerState()
    {
        if (!releaseEventsCreated)
        {
            return;
        }

        for (size_t slot = 0; slot < releaseEvents.size(); ++slot)
        {
            // The driver signals the event when the frame with the copy has finished; it must not be closed earlier.
            if (releasePending[slot])
            {
                os_event_wait(&releaseEvents[slot], 1000);
            }
            os_event_destroy(&releaseEvents[slot]);
        }
        // The renderer is destroyed after this and waits for GPU1.
    }

    bool RenderWindowImpl::releaseMgpuUiLayerSlots()
    {
        auto& state = m_mgpuUiLayer;

        bool waiting = false;
        for (uint32_t slot = 0; slot < nau::mgpu::ui_layer::SLOT_COUNT; ++slot)
        {
            if (!state.releasePending[slot])
            {
                continue;
            }

            if (os_event_wait(&state.releaseEvents[slot], 0) == OS_WAIT_OK)
            {
                state.releasePending[slot] = false;
                state.renderer.release(slot);
            }
            else
            {
                waiting = true;
            }
        }
        return !waiting;
    }

    void RenderWindowImpl::updateMgpuUiLayer()
    {
        namespace ui_layer = nau::mgpu::ui_layer;
        auto& state = m_mgpuUiLayer;

        state.hasLayer = false;
        state.drawsImGui = false;
        state.drawsCocos = false;
        if (m_swapchain != DEFAULT_SWAPID)
        {
            return;
        }

        // On every return below: what the layer of GPU1 does this frame, for the Settings window of the sample.
        const auto publish = [&state]()
        {
            const auto copyName = [](char (&target)[128], const char* source)
            {
                std::snprintf(target, sizeof(target), "%s", source != nullptr ? source : "");
            };
            ui_layer::Status status;
            status.requested = state.requested;
            status.attempted = state.initAttempted;
            status.ready = state.renderer.isReady();
            status.drawsImGui = state.drawsImGui;
            status.drawsCocos = state.drawsCocos;
            status.blurred = (state.drawsImGui || state.drawsCocos) && state.textureBlurred;
            if (status.ready)
            {
                copyName(status.primaryAdapter, state.renderer.primaryAdapterName());
                copyName(status.secondaryAdapter, state.renderer.secondaryAdapterName());
            }
            if (status.attempted && !status.ready)
            {
                std::snprintf(status.lastError, sizeof(status.lastError), "%s", state.renderer.lastError());
            }
            status.layersPerSecond = state.layersPerSecond;
            status.framesPerSecond = state.framesPerSecond;
            const ui_layer::RendererStats& stats = state.renderer.stats();
            status.latencyMs = stats.lastLatencyMs;
            status.transferMs = stats.lastTransferMs;
            status.layerAgeFrames = state.lastAge;
            status.completed = stats.completed;
            status.skippedBusy = stats.skippedBusy;
            status.failed = stats.failed + state.copyFailures;
            copyName(status.cocosRejection, state.reportedCocosRejection);
            ui_layer::publishStatus(status);
        };
        struct PublishOnReturn
        {
            const decltype(publish)& function;
            ~PublishOnReturn()
            {
                function();
            }
        } publishOnReturn{publish};

        if (!state.requested)
        {
            state.wasRequested = false;
            state.textureHasLayer = false;
            state.hasSubmittedHash = false;
            return;
        }
        if (!state.wasRequested)
        {
            state.wasRequested = true;
            state.firstFrameOfRequest = state.frame + 1;
        }
        ++state.frame;

        const auto now = std::chrono::steady_clock::now();
        if (state.wasReady && !state.renderer.isReady() && state.initAttempted)
        {
            // GPU1 was lost: once Nau's copies from its shared textures have executed, the bridge starts again.
            if (now >= state.nextInitAttempt && releaseMgpuUiLayerSlots())
            {
                state.initAttempted = false;
            }
        }
        if (!state.initAttempted)
        {
            state.initAttempted = true;
            state.nextInitAttempt = now + std::chrono::seconds(3);
            state.lastReport = now;

            if (!state.releaseEventsCreated)
            {
                for (os_event_t& event : state.releaseEvents)
                {
                    os_event_create(&event);
                }
                state.releaseEventsCreated = true;
            }

            if (state.renderer.initialize(static_cast<ID3D12Device*>(d3d::get_device()), state.queueMode))
            {
                state.wasReady = true;
                NAU_LOG_INFO("mgpu UI layer: the UI layer is drawn by '{}', the scene by '{}' ({}, queues: {})",
                             state.renderer.secondaryAdapterName(), state.renderer.primaryAdapterName(),
                             state.synchronous ? "synchronous, NAU_UI_GPU1_SYNC=1" : "asynchronous",
                             ui_layer::toString(state.queueMode));
            }
            else
            {
                NAU_LOG_WARNING("mgpu UI layer: second GPU not available, the layer of GPU1 is not drawn: {}",
                                state.renderer.lastError());
            }
        }

        if (!state.renderer.isReady())
        {
            return;
        }

        releaseMgpuUiLayerSlots();
        ++state.framesSinceReport;

        BaseTexture* backBuffer = d3d::get_back_buffer_rt(m_swapchain);
        TextureInfo info;
        if (backBuffer == nullptr || backBuffer->getinfo(info) == 0 || info.w <= 0 || info.h <= 0)
        {
            return;
        }
        const auto width = static_cast<uint32_t>(info.w);
        const auto height = static_cast<uint32_t>(info.h);

        // Nau's ImGui frame of this update (the snapshot the debug_gui node would draw on GPU0). GPU1 draws it with
        // Dear ImGui's own D3D12 backend; without it the stage A test rectangle below is drawn instead.
        ImDrawData* imguiDrawData = imgui_get_copied_data();

        ui_layer::FrameDesc frame;

        // The cocos frame of this update, recorded for GPU1 instead of being drawn by the nau_gui node (capture_nau.h).
        // Every recorded frame goes to GPU1: drawn into the layer, or only its texture work (uploads, passes into cocos
        // textures) when the layer is not drawn, so GPU1's copies of the cocos textures stay those of GPU0. A frame
        // GPU1 cannot draw (rejection) is drawn by GPU0 itself.
        nau::ui::DrawFrame& cocosFrame = state.cocosFrame;
        bool cocosRecorded = false;
        if (m_uiCompositeRenderer && nau::getServiceProvider().has<nau::ui::UiManager>())
        {
            cocosFrame.session = state.renderer.cocosSession();
            cocosFrame.width = width;
            cocosFrame.height = height;
            cocosRecorded = nau::getServiceProvider().get<nau::ui::UiManager>().captureDrawFrame(cocosFrame);
        }
        const char* cocosRejection = cocosRecorded ? cocosFrame.rejection : nullptr;
        if (cocosRecorded && cocosRejection == nullptr)
        {
            frame.cocos = &cocosFrame;
        }
        else if (cocosRecorded)
        {
            state.renderer.submitCocosTextures(cocosFrame);
        }
        if (cocosRejection != state.reportedCocosRejection)
        {
            if (cocosRejection != nullptr)
            {
                NAU_LOG_WARNING("mgpu UI layer: GPU0 draws cocos, GPU1 cannot draw this frame: {}", cocosRejection);
            }
            state.reportedCocosRejection = cocosRejection;
        }
        frame.imguiDrawData = imguiDrawData;
        frame.width = width;
        frame.height = height;
        // Stage A test content: a translucent cyan rectangle that moves left and right across the middle of the
        // window, so it is visible that GPU1 draws a new layer every frame.
        constexpr float Alpha = 0.5f;
        frame.fillColor[0] = 0.0f * Alpha; // premultiplied
        frame.fillColor[1] = 0.6f * Alpha;
        frame.fillColor[2] = 0.8f * Alpha;
        frame.fillColor[3] = Alpha;
        const auto rectWidth = static_cast<uint32_t>(width * 0.4f);
        const auto rectHeight = static_cast<uint32_t>(height * 0.25f);
        const float phase = 0.5f + 0.5f * std::sin(static_cast<float>(state.frame) * 0.02f);
        frame.fillRect[0] = static_cast<uint32_t>(static_cast<float>(width - rectWidth) * phase);
        frame.fillRect[1] = (height - rectHeight) / 2;
        frame.fillRect[2] = rectWidth;
        frame.fillRect[3] = rectHeight;
        if (m_uiCompositeRenderer) frame.fillRect[2] = 0; // keep empty real UI transparent
        frame.userToken = state.frame;
        frame.blur = m_uiBlurEnabled;
        frame.waitForResult = state.synchronous;

        // The newest layer that has arrived goes into Nau's texture. A layer drawn for another window size is
        // dropped; until one of the new size arrives the texture keeps the old layer.
        const auto takeNewestLayer = [&]()
        {
            ui_layer::ReadyLayer ready;
            if (!state.renderer.takeReady(ready))
            {
                return;
            }
            if (ready.userToken < state.firstFrameOfRequest)
            {
                // Drawn before the layer was switched off: it shows the UI of that moment.
                state.renderer.release(ready.slot);
                return;
            }

            bool copied = false;
            if (ready.width == width && ready.height == height)
            {
                if (state.texture.getBaseTex() == nullptr || state.textureWidth != width || state.textureHeight != height)
                {
                    // TEXCF_RTARGET, as Nau's ui_layer: without initial data and without it drv3d_DX12 gives the
                    // texture a stub image (texture.cpp), which the external copy cannot write into.
                    state.texture.close();
                    state.texture = dag::create_tex(nullptr, static_cast<int>(width), static_cast<int>(height),
                                                    TEXFMT_R8G8B8A8 | TEXCF_RTARGET, 1, "ui_layer_gpu1");
                    state.textureWidth = width;
                    state.textureHeight = height;
                    state.textureHasLayer = false;
                }

                BaseTexture* target = state.texture.getBaseTex();
                if (target != nullptr)
                {
                    // GPU0: the layer from local memory of GPU0 into Nau's texture, on Nau's queue.
                    copied = d3d::driver_command(DRV3D_COMMAND_D3D12_COPY_FROM_EXTERNAL_RESOURCE, ready.resource, target, nullptr) != 0;
                }
                if (copied)
                {
                    d3d::resource_barrier({target, RB_RO_SRV | RB_STAGE_PIXEL, 0, 0});
                    d3d::driver_command(DRV3D_COMMAND_REGISTER_FRAME_COMPLETION_EVENT, &state.releaseEvents[ready.slot], nullptr, nullptr);
                    state.releasePending[ready.slot] = true;
                    state.textureHasLayer = true;
                    state.textureBlurred = ready.blurred;
                    state.textureHasCocos = ready.cocosDrawn;
                    state.textureHasImGui = ready.imguiDrawn;
                    // Age: Nau frames between the frame the layer was drawn for and the frame that shows it.
                    state.lastAge = static_cast<uint32_t>(state.frame - ready.userToken);
                    state.ageSumSinceReport += state.lastAge;
                    ++state.layersSinceReport;
                }
                else if (state.copyFailures++ == 0)
                {
                    NAU_LOG_ERROR("mgpu UI layer: the driver did not copy the layer of GPU1");
                }
            }

            if (!copied)
            {
                // Drawn for another window size, or refused by the driver: the slot is free right away. The cache must
                // not keep a layer that never reached the texture.
                state.renderer.release(ready.slot);
                state.hasSubmittedHash = false;
            }
        };

        // NAU_UI_GPU1_CACHE=1: the same UI as the last frame handed to GPU1 is neither drawn nor transferred; the
        // texture keeps that layer (or gets it when it arrives). Until the texture holds a layer, GPU1 always draws.
        bool submitThisFrame = true;
        uint64_t frameHash = 0;
        if (state.cacheUnchanged)
        {
            frameHash = hashUiFrame(imguiDrawData, frame);
            submitThisFrame = !(state.textureHasLayer && state.hasSubmittedHash && frameHash == state.lastSubmittedHash);
            if (!submitThisFrame)
            {
                ++state.reusedSinceReport;
            }
        }
        const auto submitFrame = [&]()
        {
            if (!submitThisFrame)
            {
                // The layer is kept; the texture work of the cocos frame still reaches GPU1.
                if (frame.cocos)
                {
                    state.renderer.submitCocosTextures(*frame.cocos);
                }
                return;
            }
            // A frame GPU1 is too busy for goes to GPU1 for its texture work inside submit().
            if (state.renderer.submit(frame))
            {
                state.lastSubmittedHash = frameHash;
                state.hasSubmittedHash = state.cacheUnchanged;
            }
        };

        if (state.synchronous)
        {
            // GPU0 waits until GPU1 has drawn this frame's layer and it is in local memory of GPU0: age 0.
            submitFrame();
            takeNewestLayer();
        }
        else
        {
            // Take the newest finished layer, then hand this frame to GPU1 if it is free. Nothing
            // waits; a frame without a new layer shows the previous one.
            takeNewestLayer();
            submitFrame();
        }

        state.hasLayer = state.renderer.stats().failed == state.reportedFailures && state.textureHasLayer && state.texture.getBaseTex() != nullptr &&
                         state.textureWidth == width && state.textureHeight == height && state.textureHasCocos == (frame.cocos != nullptr) &&
                         state.textureHasImGui == (imguiDrawData && imguiDrawData->CmdListsCount > 0);
        state.drawsCocos = state.hasLayer && state.textureHasCocos;
        if (state.drawsCocos)
        {
            // "features" column of the GPU profiler: the blur of the cocos part of the UI comes from GPU1.
            nau::gpu_profiler::GpuProfiler::instance().setPlacement(
                "ui_blur", state.textureBlurred ? nau::gpu_profiler::Placement::Gpu1 : nau::gpu_profiler::Placement::Off);
        }
        // While the layer holds the UI, the debug_gui node of GPU0 draws nothing. Until the first layer arrives (and
        // whenever a copy fails) Nau keeps drawing ImGui itself, so the UI never disappears.
        state.drawsImGui = state.hasLayer && state.textureHasImGui;
        // "features" column of the GPU profiler: ImGui of this frame comes from GPU1 (ui_layer=gpu1); it overrides the
        // ui_layer label set by updateUiLayerSwitch earlier in the same node.
        nau::gpu_profiler::GpuProfiler::instance().setPlacement(
            "ui_layer", state.drawsImGui ? nau::gpu_profiler::Placement::Gpu1
                                         : (m_uiLayerActive ? nau::gpu_profiler::Placement::Gpu0 : nau::gpu_profiler::Placement::Off));

        if (state.drawsImGui)
        {
            // The displayed layer can predate an F6 toggle while GPU1 renders the next one. ui_blur (the blur of the
            // locally rendered layers) is tracked independently of ImGui placement.
            const auto placement = state.textureBlurred ? nau::gpu_profiler::Placement::Gpu1
                                                        : nau::gpu_profiler::Placement::Off;
            nau::gpu_profiler::GpuProfiler::instance().setPlacement("imgui_blur", placement);
        }

        const ui_layer::RendererStats& stats = state.renderer.stats();
        if (stats.failed != state.reportedFailures)
        {
            NAU_LOG_ERROR("mgpu UI layer: {} layer(s) FAILED on GPU1: {}", stats.failed - state.reportedFailures,
                          state.renderer.lastError());
            state.reportedFailures = stats.failed;
            state.textureHasLayer = false;
            state.hasSubmittedHash = false;
        }

        const float elapsed = std::chrono::duration<float>(now - state.lastReport).count();
        if (elapsed >= MGPU_REPORT_PERIOD_SECONDS)
        {
            const float averageAge = state.layersSinceReport != 0
                                         ? static_cast<float>(state.ageSumSinceReport) / static_cast<float>(state.layersSinceReport)
                                         : 0.0f;
            NAU_LOG_INFO("mgpu UI layer ({}, {}, {} queues, cache {}): {:.1f} reused/s (unchanged UI), {:.1f} layers/s from '{}' "
                         "for {:.1f} frames/s, {}x{}, layer age {:.2f} frames "
                         "(last {}), latency {:.2f} ms (transfer {:.2f} ms), {} completed, {} skipped (busy), {} failed",
                         state.drawsCocos ? (state.drawsImGui ? "ImGui + Cocos" : "Cocos") : (state.drawsImGui ? "ImGui" : "no UI"),
                         state.synchronous ? "sync" : "async", ui_layer::toString(state.queueMode),
                         state.cacheUnchanged ? "on" : "off", static_cast<float>(state.reusedSinceReport) / elapsed,
                         static_cast<float>(state.layersSinceReport) / elapsed,
                         state.renderer.secondaryAdapterName(), static_cast<float>(state.framesSinceReport) / elapsed, width,
                         height, averageAge, state.lastAge, stats.lastLatencyMs, stats.lastTransferMs, stats.completed,
                         stats.skippedBusy, stats.failed + state.copyFailures);
            state.layersPerSecond = static_cast<float>(state.layersSinceReport) / elapsed;
            state.framesPerSecond = static_cast<float>(state.framesSinceReport) / elapsed;
            state.layersSinceReport = 0;
            state.ageSumSinceReport = 0;
            state.reusedSinceReport = 0;
            state.framesSinceReport = 0;
            state.lastReport = now;
        }
    }

#endif
}  // namespace nau::render
