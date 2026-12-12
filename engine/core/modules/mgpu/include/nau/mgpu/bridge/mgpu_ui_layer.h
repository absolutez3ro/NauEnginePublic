#pragma once
namespace nau::ui
{
    struct DrawFrame;
}

// Second-GPU renderer of the UI layer (ui_layer in graphics/src/render_window/render_graph.cpp).
//
// GPU1 draws the UI into a premultiplied RGBA8 texture of the window size and copies it into a cross-adapter shared
// heap; the copy queue of GPU0 then moves it into local memory, and takeReady() returns that texture, which Nau copies
// into its own texture and composites over the frame (ui_composite).
//
// GPU1 draws Nau's ImGui frame with Dear ImGui's own D3D12 backend (imgui_impl_dx12). Without an ImGui frame it
// clears the layer to transparent and fills one rectangle with a test colour, to check the path GPU1 -> GPU0 -> screen.
//
// The bridge creates its own device on the second adapter and its own queues on both adapters; GPU0 is Nau's device.
//
// Asynchronous by default: submit() and takeReady() never wait; the caller takes the newest layer
// that has arrived (a few frames old) before handing the next frame to GPU1.
// FrameDesc::waitForResult = true makes submit() synchronous: it returns after the layer of this frame is in local
// memory of GPU0, so takeReady() gives the layer of the same frame (age 0). Slower; for debugging what GPU1 draws.
//
// Only plain C++ types here. Without NAU_ENABLE_MGPU this header provides inline stubs.

#include <cstdint>
#include <memory>

struct ID3D12Device;

namespace nau::mgpu::ui_layer
{
    /// Layers in flight: drawn on GPU1, moved to GPU0, ready, or handed to Nau (ReadyLayer::slot < SLOT_COUNT).
    /// Four: a handed slot waits until Nau's frame with the copy has finished on the GPU, so in
    /// the asynchronous mode up to two slots may be handed while one is drawn and one is ready.
    constexpr uint32_t SLOT_COUNT = 4;

    /// Which queues the layer uses (chosen once, in initialize()).
    enum class QueueMode : uint32_t
    {
        // The bridge has its own device on GPU1, so its queues are its own in every mode: a graphics queue on GPU1
        // and a copy queue on GPU0, normal priority. Shared and Own are the same; both names are kept for
        // NAU_UI_GPU1_QUEUE.
        Shared,
        Own,
        // Own queues with D3D12_COMMAND_QUEUE_PRIORITY_HIGH: the scheduler may prefer the layer over other work on
        // the same GPU (the driver decides; on some GPUs it changes nothing).
        OwnHigh
    };

    inline const char* toString(const QueueMode mode)
    {
        switch (mode)
        {
            case QueueMode::Own:
                return "own";
            case QueueMode::OwnHigh:
                return "own, high priority";
            default:
                return "shared";
        }
    }

    struct FrameDesc
    {
        const nau::ui::DrawFrame* cocos = nullptr;  // consumed while recording submit()
        uint32_t width = 0; // layer size in pixels, the size of Nau's window
        uint32_t height = 0;

        // ImDrawData* of Nau's ImGui frame (imgui_get_copied_data()), drawn into the layer by Dear ImGui's own D3D12
        // backend on GPU1. The layer is cleared to transparent first. While it is set, the test rectangle below is not
        // drawn; the caller keeps the snapshot alive until submit() returns.
        const void* imguiDrawData = nullptr;

        // Stage A test content, used when imguiDrawData is null: the whole layer is cleared to transparent, then this
        // rectangle is filled with this colour. Premultiplied alpha (rgb already multiplied by a), as ui_composite expects.
        float fillColor[4] = {};
        uint32_t fillRect[4] = {}; // x, y, width, height in layer pixels (y from the top); width 0 = no rectangle

        uint64_t userToken = 0; // returned with the layer, e.g. Nau's frame number
        bool waitForResult = false; // synchronous submit(), see above
        bool blur = false; // apply the UI blur on GPU1 before transferring the layer
    };

    struct ReadyLayer
    {
        bool cocosDrawn = false;
        bool imguiDrawn = false;
        uint32_t slot = 0;
        // ID3D12Resource* in local memory of Nau's adapter (on its device), D3D12_RESOURCE_STATE_COMMON,
        // DXGI_FORMAT_R8G8B8A8_UNORM (the format drv3d_DX12 creates TEXFMT_R8G8B8A8 | TEXCF_RTARGET textures with).
        // Stays valid until release(slot).
        void* resource = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        uint64_t userToken = 0;
        float latencyMs = 0; // submit() -> in local memory of GPU0, observed on the CPU
        bool blurred = false;
    };

    struct RendererStats
    {
        uint64_t submitted = 0;
        uint64_t completed = 0;
        uint64_t skippedBusy = 0; // submit() calls while GPU1 was still drawing, or every slot was in use
        uint64_t failed = 0;
        float lastLatencyMs = 0;
        float lastTransferMs = 0; // shared heap -> local memory of GPU0 (its copy queue)
    };

    /// What the UI layer of GPU1 does now, for a status display (SceneBaseSample: the Settings window). The render
    /// graph publishes it every frame.
    struct Status
    {
        bool requested = false; // the switch below (M+U, NAU_UI_GPU1)
        bool attempted = false; // GPU1 was tried (when the layer is first requested, again after GPU1 was lost)
        bool ready = false; // GPU1 has its device, queues and shared textures
        bool drawsCocos = false;  // displayed layer contains the Cocos draw commands
        bool drawsImGui = false; // this frame Nau shows the ImGui frame drawn by GPU1, GPU0 does not draw ImGui
        bool blurred = false; // the shown layer was blurred by GPU1
        char primaryAdapter[128] = {};
        char secondaryAdapter[128] = {};
        char lastError[256] = {};
        char cocosRejection[128] = {}; // why GPU0 draws cocos of this frame itself (empty: GPU1 can draw it)
        float layersPerSecond = 0; // layers of GPU1 shown per second (last report period)
        float framesPerSecond = 0; // Nau frames per second over the same period
        float latencyMs = 0; // submit on GPU1 -> layer in local memory of GPU0
        float transferMs = 0; // of it: the copy between the GPUs
        uint32_t layerAgeFrames = 0; // Nau frames between drawing the shown layer and showing it
        uint64_t completed = 0;
        uint64_t skippedBusy = 0; // frames GPU1 was still busy with the previous layer: the old layer is shown again
        uint64_t failed = 0;
    };

#if defined(NAU_ENABLE_MGPU)

    void publishStatus(const Status& status);
    Status getStatus();

    /// Manual switch of the UI layer drawn by GPU1. The render graph reads it every frame; it starts from NAU_UI_GPU1
    /// (SceneBaseSample: M+U). Off by default.
    void setEnabled(bool enabled);
    bool isEnabled();

    class LayerRenderer
    {
    public:
        LayerRenderer();
        ~LayerRenderer();

        LayerRenderer(const LayerRenderer&) = delete;
        LayerRenderer& operator=(const LayerRenderer&) = delete;

        /// nauDevice: Nau's device (d3d::get_device()), the layer is handed out on it. Needs a second hardware adapter.
        bool initialize(ID3D12Device* nauDevice, QueueMode queueMode = QueueMode::Shared);
        bool isReady() const;
        /// Waits for the work in flight on both GPUs and releases everything.
        void shutdown();

        /// Starts drawing the layer on GPU1 if it has finished the previous one and a slot is free; returns false
        /// (nothing submitted) otherwise. With FrameDesc::waitForResult it also waits until the layer is in local
        /// memory of GPU0.
        bool submit(const FrameDesc& frame);
        /// A cocos frame GPU1 does not draw into the layer (submit() returned false, or the frame was not shown): GPU1
        /// still applies its texture work, so its copies of the cocos textures stay those of GPU0.
        bool submitCocosTextures(const nau::ui::DrawFrame& frame);
        /// Session of GPU1's copies of the cocos textures: a frame recorded for another session is not drawn. Changes
        /// whenever GPU1 has dropped them (initialization, a failed frame); 0 while the renderer is not ready.
        uint64_t cocosSession() const;

        /// Non-blocking. The newest layer that has arrived in local memory of GPU0 and was not handed out yet; older
        /// ones are dropped. The slot stays reserved until release(): the caller's copy must have executed by then.
        bool takeReady(ReadyLayer& out);
        void release(uint32_t slot);

        const char* lastError() const;
        const char* primaryAdapterName() const;
        const char* secondaryAdapterName() const;
        const RendererStats& stats() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };

#else

    inline void setEnabled(bool) {}
    inline bool isEnabled() { return false; }
    inline void publishStatus(const Status&) {}
    inline Status getStatus() { return {}; }

    class LayerRenderer
    {
    public:
        bool initialize(ID3D12Device*, QueueMode = QueueMode::Shared) { return false; }
        bool isReady() const { return false; }
        void shutdown() {}
        bool submit(const FrameDesc&) { return false; }
        bool submitCocosTextures(const nau::ui::DrawFrame&) { return false; }
        uint64_t cocosSession() const { return 0; }
        bool takeReady(ReadyLayer&) { return false; }
        void release(uint32_t) {}
        const char* lastError() const { return "Mgpu is not linked (NAU_ENABLE_MGPU is off)"; }
        const char* primaryAdapterName() const { return ""; }
        const char* secondaryAdapterName() const { return ""; }
        const RendererStats& stats() const { return m_stats; }

    private:
        RendererStats m_stats;
    };

#endif
}
