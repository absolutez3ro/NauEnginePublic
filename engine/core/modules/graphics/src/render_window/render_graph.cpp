// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.


#include <nau/assets/asset_manager.h>
#include <atomic>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include "graphics_impl.h"
#include "nau/gui/dag_imgui.h"
#include "nau/gui/imguiInput.h"
#include "nau/ui.h"
#include "render_window_impl.h"
#include "nau/gpu_profiler/gpu_profiler.h"


namespace
{
    // Switches of the UI layer of the main window. F7 / F6 and the Settings window of the sample both change them
    // (dag_imgui.h); the render graph reads them every frame in updateUiLayerSwitch().
    std::atomic<bool> g_uiLayerEnabled{true}; // F7, NAU_UI_LAYER
    std::atomic<bool> g_uiBlurEnabled{false}; // F6, NAU_UI_BLUR
    std::atomic<bool> g_uiLayerAvailable{false}; // the ui_composite material is loaded

    // The keys are read with GetAsyncKeyState, which also sees them while another application is active.
    bool isOwnWindowActive()
    {
    #if defined(_WIN32)
        DWORD processId = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &processId);
        return processId == GetCurrentProcessId();
    #else
        return true;
    #endif
    }
}  // namespace

void imgui_set_ui_layer_enabled(bool enabled)
{
    g_uiLayerEnabled = enabled;
}

bool imgui_is_ui_layer_enabled()
{
    return g_uiLayerEnabled;
}

bool imgui_is_ui_layer_available()
{
    return g_uiLayerAvailable;
}

void imgui_set_ui_blur_enabled(bool enabled)
{
    g_uiBlurEnabled = enabled;
}

bool imgui_is_ui_blur_enabled()
{
    return g_uiBlurEnabled;
}

namespace nau::render
{

    async::Task<> RenderWindowImpl::createRenderGraph()
    {
        const auto openMaterialAsset = [](MaterialAssetRef ref, MaterialAssetView::Ptr& destination) -> async::Task<>
        {
            destination = co_await ref.getAssetViewTyped<MaterialAssetView>();
            co_return;
        };
        const auto openTextureAsset = [](eastl::string_view path, ReloadableAssetView::Ptr& destination) -> async::Task<>
        {
            IAssetDescriptor::Ptr asset = getServiceProvider().get<IAssetManager>().openAsset(path);
            destination = co_await asset->getReloadableAssetView(rtti::getTypeInfo<TextureAssetView>());
            co_return;
        };
        const auto openShaderAsset = [](eastl::string_view path, ShaderAssetView::Ptr& destination) -> async::Task<>
        {
            IAssetDescriptor::Ptr asset = getServiceProvider().get<IAssetManager>().openAsset(path);
            destination = co_await asset->getAssetView(rtti::getTypeInfo<ShaderAssetView>());
            co_return;
        };

        async::TaskCollection loadTasks;

        MaterialAssetView::Ptr matPPTonemap;
        loadTasks.push(openMaterialAsset({"file:/res/materials/pp_tonemap.nmat_json"}, matPPTonemap));

        loadTasks.push(openMaterialAsset({"file:/res/materials/grid.nmat_json"}, m_gridMaterial));

        ShaderAssetView::Ptr panoramaToCubemapComputeShader;
        loadTasks.push(openShaderAsset("file:/res/shaders/cache/shader_cache.nsbc+[cs_panorama_to_cubemap.cs.csmain]", panoramaToCubemapComputeShader));
        ShaderAssetView::Ptr genIrradianceMapComputeShader;
        loadTasks.push(openShaderAsset("file:/res/shaders/cache/shader_cache.nsbc+[cs_gen_irradiance_map.cs.csmain]", genIrradianceMapComputeShader));
        ShaderAssetView::Ptr genReflectionMapComputeShader;
        loadTasks.push(openShaderAsset("file:/res/shaders/cache/shader_cache.nsbc+[cs_gen_reflection_map.cs.csmain]", genReflectionMapComputeShader));
        ReloadableAssetView::Ptr hdrPanorama;
        loadTasks.push(openTextureAsset("file:/res/textures/hdri/default_cubemap_2k.hdr", hdrPanorama));

        loadTasks.push(openMaterialAsset({"file:/res/materials/pixel_data_extraction.nmat_json"}, m_pixelDataExtractionMaterial));

        MaterialAssetView::Ptr outlineTonemap;
        loadTasks.push(openMaterialAsset({"file:/res/materials/outline_calculation.nmat_json"}, outlineTonemap));

        MaterialAssetView::Ptr matSkybox;
        loadTasks.push(openMaterialAsset({"file:/res/materials/skybox.nmat_json"}, matSkybox));

        loadTasks.push(openMaterialAsset({"file:/res/materials/pp_deferred_resolve.nmat_json"}, m_resolveMaterial));

        MaterialAssetView::Ptr matUiComposite;
        loadTasks.push(openMaterialAsset({"file:/res/materials/ui_composite.nmat_json"}, matUiComposite));

        co_await loadTasks.awaitCompletion();

        m_resolveMaterial->enableAutoSetTextures(false);
        matPPTonemap->enableAutoSetTextures(false);

        m_environmentRenderer = eastl::make_unique<render::EnvironmentRenderer>(
            matSkybox, panoramaToCubemapComputeShader, genIrradianceMapComputeShader, genReflectionMapComputeShader);
        m_environmentRenderer->setPanoramaTexture(hdrPanorama);

        BufferDesc buffDesc;
        buffDesc.name = u8"pixel_data_extraction_result_buffer";
        buffDesc.elementSize = sizeof(PixelData);
        buffDesc.elementCount = 1;
        buffDesc.flags = 0;
        buffDesc.format = 0;

        m_pixelDataExtractionMaterial->createRwBuffer("default", "ResultBuffer", buffDesc);

        constexpr auto exposure = 0.4f;
        shader_globals::setVariable("exposure", &exposure);

        BaseTexture* backBuf = d3d::get_back_buffer_rt(m_swapchain);

        int32_t width, height;
        TextureInfo backInfo;
        backBuf->getinfo(backInfo, 0);
        width = backInfo.w;
        height = backInfo.h;

        m_mainPass.initialize(m_resolveMaterial, width, height);

        {
            lock_(m_resizeMutex);
            m_width = width;
            m_height = height;
            resizeResolutions();
        }

        m_postFXRenderer = eastl::make_unique<render::PostFxRenderer>(matPPTonemap);
        m_outlineRenderer = eastl::make_unique<render::PostFxRenderer>(outlineTonemap);

        // Without the material (a project without ui_composite.nmat_json) the UI is drawn straight into the back buffer.
        if (matUiComposite)
        {
            matUiComposite->enableAutoSetTextures(false); // the layer is bound with d3d::settex in ui_composite
            m_uiCompositeRenderer = eastl::make_unique<render::PostFxRenderer>(matUiComposite);
        }
        else
        {
            NAU_LOG_WARNING("UI layer: ui_composite.nmat_json not loaded, the UI is drawn straight into the back buffer");
        }

        createGBufferNodes(m_mainPass, m_gBufferNodes);
        createEnvironmentNode();
        createSkyboxNode(m_mainPass, m_environmentNodes);

        m_uidNodes.addNode(dabfg::register_node(nau::utils::format("{}_{}", "pixel_extraction", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            registry.orderMeAfter(nau::utils::format("{}_{}", "billboard_render", m_swapchain).c_str());
            registry.orderMeBefore(nau::utils::format("{}_{}", "grid_render", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            auto uidTex = registry.readTexture(nau::utils::format("{}_{}", "uid_texture", m_swapchain).c_str())
                              .atStage(dabfg::Stage::PS_OR_CS)
                              .useAs(dabfg::Usage::SHADER_RESOURCE)
                              .handle();

            return [this, uidTex]()
            {
                for (auto& request : m_viewportRequests)
                {
                    const auto viewportCoords = math::IVector2{request.viewportX, request.viewportY};
                    shader_globals::setVariable("viewportCoords", &viewportCoords);

                    m_pixelDataExtractionMaterial->setRoTexture("default", "UIDTexture", const_cast<BaseTexture*>(uidTex.get()));
                    m_pixelDataExtractionMaterial->setRoTexture("default", "DepthTexture", m_mainPass.gBuffer->getDepth());
                    m_pixelDataExtractionMaterial->bind();
                    m_pixelDataExtractionMaterial->dispatch(1, 1, 1);

                    PixelData data;
                    m_pixelDataExtractionMaterial->readRwBuffer("default", "ResultBuffer", &data, sizeof(PixelData));

                    request.promise.resolve(data.uid);
                }

                m_viewportRequests.clear();
            };
        }));

        m_postFxNodes.addNode(
            dabfg::register_node(nau::utils::format("{}_{}", "post_fx_nodes", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            auto resolveTexture = registry.readTexture(nau::utils::format("{}_{}", "resolve_texture", m_swapchain).c_str())
                                      .atStage(dabfg::Stage::PS_OR_CS)
                                      .useAs(dabfg::Usage::SHADER_RESOURCE)
                                      .handle();

            registry.orderMeAfter(nau::utils::format("{}_{}", "forward_translucent", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            return [=, this]()
            {
                setRenderTarget();
                d3d::clearview(CLEAR_TARGET, math::E3DCOLOR(0, 0, 0), 0, 0);
                if (m_graphicsScene && m_graphicsScene->hasMainCamera())
                {
                    tonemap(const_cast<BaseTexture*>(resolveTexture.get()));
                }
            };
        }));


        m_uidNodes.addNode(
            dabfg::register_node(nau::utils::format("{}_{}", "billboard_render", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            registry.orderMeAfter(nau::utils::format("{}_{}", "post_fx_nodes", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            auto uidTarget = registry.modifyTexture(nau::utils::format("{}_{}", "uid_texture", m_swapchain).c_str())
                  .atStage(dabfg::Stage::POST_RASTER)
                  .useAs(dabfg::Usage::COLOR_ATTACHMENT)
                  .handle();

            return [=, this]()
            {
                setRenderTarget();
                d3d::set_depth(m_mainPass.gBuffer->getDepth(), DepthAccess::RW);
                d3d::set_render_target(1, uidTarget.get(), 0);
                m_graphicsScene->renderBillboards(m_mainPass.view);
            };
        }));

        m_uidNodes.addNode(
            dabfg::register_node(nau::utils::format("{}_{}", "grid_render", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            registry.orderMeAfter(nau::utils::format("{}_{}", "billboard_render", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            return [=, this]()
            {
                if (m_drawViewportGrid && m_graphicsScene->hasMainCamera())
                {
                    setRenderTarget();
                    d3d::set_depth(m_mainPass.gBuffer->getDepth(), DepthAccess::RW);

                    const auto& activeCamera = m_mainPass.view.camera;
                    const nau::math::Matrix4 viewProjectionMatrix = activeCamera.getViewProjectionMatrix();
                    shader_globals::setVariable("worldViewPos", &activeCamera.worldPosition);
                    shader_globals::setVariable("vp", &viewProjectionMatrix);
                    m_gridMaterial->bind();
                    d3d::draw(PRIM_TRISTRIP, 0, 2);
                }
            };
        }));

        m_debugNodes.addNode(
            dabfg::register_node(nau::utils::format("{}_{}", "debug_render", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            registry.orderMeAfter(nau::utils::format("{}_{}", "grid_render", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            return [this]()
            {
                setRenderTarget();
                d3d::set_srgb_backbuffer_write(false);

                if (m_graphicsScene && m_graphicsScene->hasMainCamera())
                {
                    d3d::set_depth(m_mainPass.gBuffer->getDepth(), DepthAccess::RW);
                    m_graphicsScene->renderSceneDebug(m_mainPass.view);
                }
            };
        }));

        m_nauGuiNodes.addNode(
            dabfg::register_node(nau::utils::format("{}_{}", "nau_gui", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            registry.orderMeAfter(nau::utils::format("{}_{}", "ui_layer_begin", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            auto uiLayer = registry.modifyTexture(nau::utils::format("{}_{}", "ui_layer", m_swapchain).c_str())
                               .atStage(dabfg::Stage::POST_RASTER)
                               .useAs(dabfg::Usage::COLOR_ATTACHMENT)
                               .handle();

            return [uiLayer, this]()
            {
#if defined(NAU_ENABLE_MGPU)
                if (m_mgpuUiLayer.drawsCocos)
                    return;
#endif
                if (nau::getServiceProvider().has<nau::ui::UiManager>())
                {
                    // cocos draws into the texture it gets here (CommandBufferNau::beginFrame) and never clears its color.
                    BaseTexture* target = m_uiLayerActive ? const_cast<BaseTexture*>(uiLayer.get())
                                                          : d3d::get_back_buffer_rt(m_swapchain);
                    nau::getServiceProvider().get<nau::ui::UiManager>().render(target);
                }
            };
        }));

        if (m_swapchain == DEFAULT_SWAPID)
        {
            m_debugNodes.addNode(
                dabfg::register_node(nau::utils::format("{}_{}", "debug_gui", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
            {
                registry.orderMeAfter(nau::utils::format("{}_{}", "nau_gui", m_swapchain).c_str());
                registry.executionHas(dabfg::SideEffects::External);

                // ImGui gets its own texture so its blur leaves the Cocos layer sharp.
                auto imguiLayer = registry.createTexture2d(nau::utils::format("{}_{}", "imgui_layer", m_swapchain).c_str(),
                                                        dabfg::History::No,
                                                        dabfg::Texture2dCreateInfo{TEXFMT_R8G8B8A8 | TEXCF_RTARGET,
                                                                                   registry.getResolution(m_resolutionName.c_str())})
                                   .atStage(dabfg::Stage::POST_RASTER)
                                   .useAs(dabfg::Usage::COLOR_ATTACHMENT)
                                   .handle();

                imgui_switch_state();
                imgui_update();  // invoke init on demand
                imgui_endframe();
                return [imguiLayer, this]()
                {
#if defined(NAU_ENABLE_MGPU)
                    // GPU1 has drawn this ImGui frame into its own layer (mgpu_nodes.cpp, updateMgpuUiLayer) and
                    // ui_composite blends it over the frame.
                    if (m_mgpuUiLayer.drawsImGui)
                    {
                        return;
                    }
#endif
                    if (m_uiLayerActive)
                    {
                        d3d::set_render_target();
                        d3d::set_render_target(const_cast<BaseTexture*>(imguiLayer.get()), 0);
                        d3d::clearview(CLEAR_TARGET, nau::math::E3DCOLOR(0, 0, 0, 0), 0, 0);
                    }
                    else
                    {
                        setRenderTarget();
                    }
                    d3d::set_srgb_backbuffer_write(false);

                    imgui_render_copied_data();
                };
            }));
        }

        createUiLayerNodes();
        createOutlineNodes();
        createMgpuNodes();
    }

    void RenderWindowImpl::updateUiLayerSwitch()
    {
#if defined(_WIN32)
        if (m_swapchain == DEFAULT_SWAPID)
        {
            const bool active = isOwnWindowActive();
            const bool toggleDown = active && (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
            if (toggleDown && !m_uiLayerToggleWasDown)
            {
                g_uiLayerEnabled = !g_uiLayerEnabled;
            }
            m_uiLayerToggleWasDown = toggleDown;

            const bool blurDown = active && (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
            if (blurDown && !m_uiBlurKeyWasDown)
            {
                g_uiBlurEnabled = !g_uiBlurEnabled;
            }
            m_uiBlurKeyWasDown = blurDown;
        }
#endif

        if (m_swapchain == DEFAULT_SWAPID)
        {
            // The keys above or the Settings window.
            const bool layerEnabled = g_uiLayerEnabled;
            const bool blurEnabled = g_uiBlurEnabled;
            if (layerEnabled != m_uiLayerRequested)
            {
                NAU_LOG_INFO("UI layer: {}", layerEnabled ? "on" : "off");
            }
            if (blurEnabled != m_uiBlurEnabled)
            {
                NAU_LOG_INFO("UI blur: {}", blurEnabled ? "on" : "off");
            }
            m_uiLayerRequested = layerEnabled;
            m_uiBlurEnabled = blurEnabled;
            g_uiLayerAvailable = m_uiCompositeRenderer != nullptr;
        }

#if defined(NAU_ENABLE_MGPU)
        // M+U of the sample (ui_layer::setEnabled) switches the UI layer of GPU1 at run time.
        if (m_swapchain == DEFAULT_SWAPID)
        {
            m_mgpuUiLayer.requested = nau::mgpu::ui_layer::isEnabled();
        }
#endif

        m_uiLayerActive = m_uiLayerRequested && m_uiCompositeRenderer != nullptr;

        if (m_swapchain == DEFAULT_SWAPID)
        {
            // "features" column of the GPU profiler: ui_layer=off (straight into the back buffer), ui_layer=gpu0 (layer
            // drawn and composited on GPU 0). gpu1 is left for the second GPU.
            nau::gpu_profiler::GpuProfiler::instance().setPlacement(
                "ui_layer", m_uiLayerActive ? nau::gpu_profiler::Placement::Gpu0 : nau::gpu_profiler::Placement::Off);
            const auto localBlur = m_uiBlurEnabled && m_uiLayerActive ? nau::gpu_profiler::Placement::Gpu0
                                                                     : nau::gpu_profiler::Placement::Off;
            nau::gpu_profiler::GpuProfiler::instance().setPlacement("ui_blur", localBlur);
            nau::gpu_profiler::GpuProfiler::instance().setPlacement("imgui_blur", localBlur);
        }
    }

    void RenderWindowImpl::createUiLayerNodes()
    {
        // NAU_UI_LAYER=0 starts with the UI drawn straight into the back buffer (1 GPU comparisons, like NAU_VSYNC).
        // Set the initial F6 state for repeatable captures. Read once: a later window must not reset what the keys or
        // the Settings window have switched since.
        static bool s_switchesInitialized = false;
        const bool initializeSwitches = !s_switchesInitialized && m_swapchain == DEFAULT_SWAPID;
        if (initializeSwitches)
        {
            s_switchesInitialized = true;
            if (const char* blurVariable = std::getenv("NAU_UI_BLUR"); blurVariable != nullptr)
            {
                g_uiBlurEnabled = std::strcmp(blurVariable, "1") == 0;
            }
            const char* variable = std::getenv("NAU_UI_LAYER");
            g_uiLayerEnabled = !(variable != nullptr && variable[0] == '0' && variable[1] == '\0');
            NAU_LOG_INFO("UI layer: {} at start{}, blur {}", g_uiLayerEnabled ? "on" : "off",
                         variable != nullptr ? " (NAU_UI_LAYER)" : "", g_uiBlurEnabled ? "on" : "off");
        }
        m_uiLayerRequested = g_uiLayerEnabled;
        m_uiBlurEnabled = g_uiBlurEnabled;

#if defined(NAU_ENABLE_MGPU)
        // NAU_UI_GPU1=1: GPU1 draws a UI layer as well (stage A: a test rectangle), composited before Nau's ui_layer.
        const char* gpu1Variable = std::getenv("NAU_UI_GPU1");
        if (initializeSwitches)
        {
            nau::mgpu::ui_layer::setEnabled(gpu1Variable != nullptr && gpu1Variable[0] == '1' && gpu1Variable[1] == '\0');
        }
        m_mgpuUiLayer.requested = nau::mgpu::ui_layer::isEnabled();
        // NAU_UI_GPU1_SYNC=1: GPU0 waits for the layer of each frame (debugging); asynchronous otherwise.
        const char* syncVariable = std::getenv("NAU_UI_GPU1_SYNC");
        m_mgpuUiLayer.synchronous = syncVariable != nullptr && syncVariable[0] == '1' && syncVariable[1] == '\0';
        // NAU_UI_GPU1_CACHE=1: an unchanged UI is not drawn and transferred again (off by default).
        const char* cacheVariable = std::getenv("NAU_UI_GPU1_CACHE");
        m_mgpuUiLayer.cacheUnchanged = cacheVariable != nullptr && cacheVariable[0] == '1' && cacheVariable[1] == '\0';
        // NAU_UI_GPU1_QUEUE=shared / own / high: queues shared with other users of the devices (default), own queues,
        // own queues with high priority.
        const char* queueVariable = std::getenv("NAU_UI_GPU1_QUEUE");
        if (queueVariable != nullptr && std::strcmp(queueVariable, "own") == 0)
        {
            m_mgpuUiLayer.queueMode = nau::mgpu::ui_layer::QueueMode::Own;
        }
        else if (queueVariable != nullptr && std::strcmp(queueVariable, "high") == 0)
        {
            m_mgpuUiLayer.queueMode = nau::mgpu::ui_layer::QueueMode::OwnHigh;
        }
        else
        {
            if (queueVariable != nullptr && std::strcmp(queueVariable, "shared") != 0)
            {
                NAU_LOG_WARNING("UI layer: NAU_UI_GPU1_QUEUE='{}' is not shared / own / high, shared queues are used", queueVariable);
            }
            m_mgpuUiLayer.queueMode = nau::mgpu::ui_layer::QueueMode::Shared;
        }
        if (m_mgpuUiLayer.requested && m_swapchain == DEFAULT_SWAPID)
        {
            NAU_LOG_INFO("UI layer: GPU1 layer requested (NAU_UI_GPU1=1, {}, queues: {}, cache of unchanged UI: {})",
                         m_mgpuUiLayer.synchronous ? "synchronous, NAU_UI_GPU1_SYNC=1" : "asynchronous",
                         nau::mgpu::ui_layer::toString(m_mgpuUiLayer.queueMode),
                         m_mgpuUiLayer.cacheUnchanged ? "on, NAU_UI_GPU1_CACHE=1" : "off");
        }
#endif

        // 1. Decides the mode of this frame and clears the layer. The layer has the size of the back buffer
        //    (m_resolutionName follows the window, resizeResolutions) and is premultiplied RGBA8, not sRGB: the UI is
        //    drawn with set_srgb_backbuffer_write(false), as before.
        m_uiLayerNodes.addNode(
            dabfg::register_node(nau::utils::format("{}_{}", "ui_layer_begin", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            registry.orderMeAfter(nau::utils::format("{}_{}", "debug_render", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            auto uiLayer = registry
                               .createTexture2d(nau::utils::format("{}_{}", "ui_layer", m_swapchain).c_str(), dabfg::History::No,
                                                dabfg::Texture2dCreateInfo{TEXFMT_R8G8B8A8 | TEXCF_RTARGET,
                                                                           registry.getResolution(m_resolutionName.c_str())})
                               .atStage(dabfg::Stage::POST_RASTER)
                               .useAs(dabfg::Usage::COLOR_ATTACHMENT)
                               .handle();

            return [uiLayer, this]()
            {
                updateUiLayerSwitch();
#if defined(NAU_ENABLE_MGPU)
                // GPU1 draws its layer for this frame; Nau copies it into m_mgpuUiLayer.texture (ui_composite).
                updateMgpuUiLayer();
#endif
                if (!m_uiLayerActive)
                {
                    return;
                }
                d3d::set_render_target();
                d3d::set_render_target(const_cast<BaseTexture*>(uiLayer.get()), 0);
                d3d::clearview(CLEAR_TARGET, nau::math::E3DCOLOR(0, 0, 0, 0), 0, 0);
            };
        }));

        // Composite the UI layers over the back buffer after their producers have finished.
        m_uiLayerNodes.addNode(
            dabfg::register_node(nau::utils::format("{}_{}", "ui_composite", m_swapchain).c_str(), DABFG_PP_NODE_SRC, [this](dabfg::Registry registry)
        {
            registry.orderMeAfter(nau::utils::format("{}_{}", "nau_gui", m_swapchain).c_str());
            registry.executionHas(dabfg::SideEffects::External);

            auto uiLayer = registry.readTexture(nau::utils::format("{}_{}", "ui_layer", m_swapchain).c_str())
                               .atStage(dabfg::Stage::PS_OR_CS)
                               .useAs(dabfg::Usage::SHADER_RESOURCE)
                               .handle();

            auto imguiLayer = registry.readTexture(nau::utils::format("{}_{}", "imgui_layer", m_swapchain).c_str())
                                  .optional()
                                  .atStage(dabfg::Stage::PS_OR_CS)
                                  .useAs(dabfg::Usage::SHADER_RESOURCE)
                                  .handle();
            return [=, this]()
            {
                BaseTexture* gpu1Layer = nullptr;
                bool drawsImGuiOnGpu1 = false;
#if defined(NAU_ENABLE_MGPU)
                if (m_mgpuUiLayer.hasLayer)
                {
                    gpu1Layer = m_mgpuUiLayer.texture.getBaseTex();
                    drawsImGuiOnGpu1 = m_mgpuUiLayer.drawsImGui;
                }
#endif
                if (m_uiCompositeRenderer == nullptr || (!m_uiLayerActive && gpu1Layer == nullptr))
                {
                    return;
                }
                setRenderTarget();
                d3d::set_srgb_backbuffer_write(false);
                // F6 blurs the whole UI. GPU1's layer arrives already blurred; the layers drawn by GPU0 (ImGui while it is
                // not on GPU1, and cocos) are blurred here.
                if (gpu1Layer != nullptr)
                {
                    d3d::settex(0, gpu1Layer);
                    m_uiCompositeRenderer->render("Regular");
                }
                if (m_uiLayerActive && !drawsImGuiOnGpu1)
                {
                    if (const auto* layer = imguiLayer.get())
                    {
                        d3d::settex(0, const_cast<BaseTexture*>(layer));
                        m_uiCompositeRenderer->render(m_uiBlurEnabled ? "Blur" : "Regular");
                    }
                }
                if (m_uiLayerActive
#if defined(NAU_ENABLE_MGPU)
                    && !m_mgpuUiLayer.drawsCocos
#endif
                )
                {
                    d3d::settex(0, const_cast<BaseTexture*>(uiLayer.get()));
                    m_uiCompositeRenderer->render(m_uiBlurEnabled ? "Blur" : "Regular");
                }
                d3d::settex(0, nullptr);
            };
        }));
    }

    void RenderWindowImpl::createSkyboxNode(ScenePass& pass, GraphNodes& nodes)
    {
        nodes.addNode(
            dabfg::register_node(pass.name("render_envi").c_str(), DABFG_PP_NODE_SRC, [this, &pass](dabfg::Registry registry)
        {
            registry.orderMeAfter(pass.name("gbuffer_resolve").c_str());

            auto resolveTarget = registry.modifyTexture(pass.name("resolve_texture").c_str())
                                     .atStage(dabfg::Stage::POST_RASTER)
                                     .useAs(dabfg::Usage::COLOR_ATTACHMENT)
                                     .handle();

            return [resolveTarget, this, &pass]()
            {
                const CameraNode& camera = pass.view.camera;
                m_environmentRenderer->renderSkybox(const_cast<BaseTexture*>(resolveTarget.get()), pass.gBuffer->getDepth(),
                    camera.getViewMatrix(), camera.getProjMatrix());
            };
        }));
    }

    void RenderWindowImpl::tonemap(BaseTexture* source)
    {
        d3d::set_srgb_backbuffer_write(true);
        d3d::settex(0, source);
        m_postFXRenderer->render("Regular");
        d3d::settex(0, nullptr);
        d3d::set_srgb_backbuffer_write(false);
    }

    void RenderWindowImpl::createPreviewGraph(int width, int height)
    {
        m_previewPass.suffix = m_mainPass.name("preview");
        m_previewPass.resolution = m_previewPass.name("display");
        dabfg::set_resolution(m_previewPass.resolution.c_str(), {width, height});
        m_previewPass.initialize(m_resolveMaterial, width, height);
        createGBufferNodes(m_previewPass, m_previewNodes);
        createSkyboxNode(m_previewPass, m_previewNodes);

        TextureInfo backInfo;
        d3d::get_back_buffer_rt(m_swapchain)->getinfo(backInfo);
        const auto format = backInfo.cflg & TEXFMT_MASK;
        m_previewNodes.addNode(dabfg::register_node(m_previewPass.name("tonemap").c_str(), DABFG_PP_NODE_SRC,
            [this, format](dabfg::Registry registry)
        {
            auto hdr = registry.readTexture(m_previewPass.name("resolve_texture").c_str())
                .atStage(dabfg::Stage::PS_OR_CS).useAs(dabfg::Usage::SHADER_RESOURCE).handle();
            const bool srgb = format == TEXFMT_A8R8G8B8 || format == TEXFMT_R8G8B8A8;
            auto color = registry.createTexture2d(m_previewPass.name("tonemapped").c_str(), dabfg::History::No,
                {format | TEXCF_RTARGET | (srgb ? TEXCF_SRGBWRITE : 0u), registry.getResolution(m_previewPass.resolution.c_str())})
                .atStage(dabfg::Stage::POST_RASTER).useAs(dabfg::Usage::COLOR_ATTACHMENT).handle();
            return [this, hdr, color]
            {
                d3d::set_render_target();
                d3d::set_render_target(color.get(), 0);
                d3d::clearview(CLEAR_TARGET, math::E3DCOLOR(0, 0, 0), 0, 0);
                tonemap(const_cast<BaseTexture*>(hdr.get()));
            };
        }));

        m_previewNodes.addNode(dabfg::register_node(m_previewPass.name("display_color").c_str(), DABFG_PP_NODE_SRC,
            [this, format](dabfg::Registry registry)
        {
            auto tonemapped = registry.readTexture(m_previewPass.name("tonemapped").c_str())
                .atStage(dabfg::Stage::TRANSFER).useAs(dabfg::Usage::COPY).handle();
            auto display = registry.createTexture2d(m_previewPass.name("display_texture").c_str(), dabfg::History::No,
                {format | TEXCF_RTARGET, registry.getResolution(m_previewPass.resolution.c_str())})
                .atStage(dabfg::Stage::TRANSFER).useAs(dabfg::Usage::COPY).handle();
            return [tonemapped, display]
            {
                // Preserve the display-encoded bytes for billboard rendering with sRGB writes disabled.
                display.get()->update(const_cast<BaseTexture*>(tonemapped.get()));
            };
        }));

        m_previewNodes.addNode(dabfg::register_node(m_previewPass.name("billboards").c_str(), DABFG_PP_NODE_SRC,
            [this](dabfg::Registry registry)
        {
            auto display = registry.modifyTexture(m_previewPass.name("display_texture").c_str())
                .atStage(dabfg::Stage::POST_RASTER).useAs(dabfg::Usage::COLOR_ATTACHMENT).handle();
            return [this, display]
            {
                d3d::set_render_target();
                d3d::set_render_target(display.get(), 0);
                d3d::set_depth(m_previewPass.gBuffer->getDepth(), DepthAccess::RW);
                m_previewPass.scene->renderBillboards(m_previewPass.view, m_previewPass.excludedComponents);
            };
        }));

        m_previewNodes.addNode(dabfg::register_node(m_previewPass.name("composite").c_str(), DABFG_PP_NODE_SRC,
            [this](dabfg::Registry registry)
        {
            registry.executionHas(dabfg::SideEffects::External);
            registry.orderMeBefore(m_mainPass.name("nau_gui").c_str());
            auto color = registry.readTexture(m_previewPass.name("display_texture").c_str())
                .atStage(dabfg::Stage::TRANSFER).useAs(dabfg::Usage::BLIT).handle();
            return [this, color]
            {
                BaseTexture* backBuffer = d3d::get_back_buffer_rt(m_swapchain);
                setRenderTarget();
                const auto& preview = *m_framePreview;
                math::RectInt dst{preview.x, preview.y, preview.x + preview.width, preview.y + preview.height};
                d3d::stretch_rect(const_cast<BaseTexture*>(color.get()), backBuffer, nullptr, &dst);
            };
        }));
    }
}  // namespace nau::render
