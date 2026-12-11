#pragma once

#include <cstdint>
#include <memory>

namespace nau::mgpu::bridge
{
    struct DofParameters
    {
        float focusDistance = 25.0f;
        float focusRange = 6.0f;
        float farZ = 1000.0f;
        float maxCoC = 3.4f;
        float filterRadius = 3.0f;
        float taps = 32.0f;
    };

    enum class DofResult { Completed, WarmingUp, Fallback, PrimaryFailure };

    // Record operations into Nau's deferred driver stream, in order with scene rendering.
    // textureIndex is color/depth/filled/filtered (0..3); format is a DXGI_FORMAT value.
    struct DofHostCommands
    {
        void* user = nullptr;
        bool (*copy)(void* user, uint32_t textureIndex, void* sharedBuffer, bool toBuffer, uint32_t format) = nullptr;
        bool (*fence)(void* user, void* fence, uint64_t value, bool wait) = nullptr;
    };

    // Plain facade: no Mgpu/D3D headers leak into Graphics.
    // Called on the render thread. Host callbacks preserve Nau's state tracking/worker ordering.
    // Inputs: current HDR RGBA16F + normalized linear R32F depth.
    // Completed: outputs contain the previous submitted frame's ColorFilled/WFiltered.
    // WarmingUp: current input submitted, no previous result; caller copies current color (no Gather).
    // CPU waits only for slot retirement/resize/shutdown, not the current secondary computation.
    // Fallback is latched; a new DofBridge is required to retry initialization.
    class DofBridge
    {
    public:
        DofBridge();
        ~DofBridge();
        DofBridge(const DofBridge&) = delete;
        DofBridge& operator=(const DofBridge&) = delete;

        bool prepare(void* primaryDevice, void* primaryQueue, uint32_t width, uint32_t height);
        DofResult execute(void* color, void* linearDepth, void* colorFilled, void* filtered,
                          const DofParameters& parameters, const DofHostCommands& host);
        // Drop temporal history on disable/camera change. Resources retire before reuse.
        void invalidateHistory();
        uint64_t submittedFrame() const;
        uint64_t resultFrame() const;
        const char* lastError() const;
        const char* secondaryAdapterName() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
