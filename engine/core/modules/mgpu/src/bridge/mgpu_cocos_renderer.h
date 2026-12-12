// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

// cocos2d-x frames (nau/3d/ui_draw_frame.h) drawn on GPU1, for the UI layer (mgpu_ui_layer.cpp).
//
// The frame carries what the Nau backend of cocos hands to Nau's driver on GPU0. This renderer translates it the way
// drv3d_DX12 does (render states, samplers, formats, input layouts, primitive counts), so both GPUs draw the same
// pixels. One deliberate difference: drv3d_DX12 writes all color channels whatever the render state says (TODO NAU-1797
// in its render_state.h); here the color write mask of the state is applied.
//
// The renderer keeps GPU1's copies of the textures and programs cocos uses. They belong to a mirror session: a new one
// (reset(), or a new renderer) makes the backend send every texture again. A failed recording therefore only needs a
// reset; nothing of a frame is applied twice or skipped silently.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace nau::ui
{
    struct DrawFrame;
}

namespace nau::mgpu::ui_layer
{
    class CocosRenderer
    {
    public:
        /// The render target the frame is drawn into: in D3D12_RESOURCE_STATE_RENDER_TARGET, R8G8B8A8_UNORM.
        struct Layer
        {
            ID3D12Resource* resource = nullptr;
            size_t rtv = 0; // D3D12_CPU_DESCRIPTOR_HANDLE::ptr
            uint32_t width = 0;
            uint32_t height = 0;
        };

        CocosRenderer();
        ~CocosRenderer();
        CocosRenderer(const CocosRenderer&) = delete;
        CocosRenderer& operator=(const CocosRenderer&) = delete;

        /// Creates the root signature and the shared objects on `device`. Throws on failure.
        void initialize(ID3D12Device* device);
        /// Drops everything; the GPU must be done with the submitted work.
        void release();

        /// The mirror session the next frame has to be recorded for (DrawFrame::session).
        uint64_t session() const;
        /// Drops GPU1's copies (once the GPU is done with them) and starts a new session.
        void reset();

        /// Records the whole frame into `list`, the draws into the layer included. Returns false, recording nothing,
        /// for a frame of another session (recorded for textures GPU1 has dropped). Throws on failure; reset() then.
        bool record(ID3D12GraphicsCommandList* list, const nau::ui::DrawFrame& frame, const Layer& layer);
        /// GPU1 does not draw a layer for this frame: records what keeps the textures in step (uploads, passes into
        /// textures) into a list of the renderer. Returns the closed list, or nullptr when the frame has nothing of it.
        ID3D12GraphicsCommandList* recordTextures(const nau::ui::DrawFrame& frame);

        /// The list of the last record call was executed; it signals `fenceValue` on the queue of GPU1.
        void submitted(uint64_t fenceValue);
        /// The queue has passed `completedValue`: frees what waited for it.
        void collect(uint64_t completedValue);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}  // namespace nau::mgpu::ui_layer
