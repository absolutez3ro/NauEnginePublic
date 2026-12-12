// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

// A cocos2d-x UI frame recorded for another device: the UI layer of GPU1 (mgpu/src/bridge/mgpu_ui_layer.cpp).
//
// The Nau backend of cocos (ui/src/nau_backend) records the frame while cocos renders it, from the same code that
// drives Nau's driver on GPU0: the render state it hands to d3d::create_render_state, the sampler of d3d::create_sampler,
// the TEXFMT of d3d::create_tex, the vertex declaration of d3d::create_vdecl, the primitive counts of d3d::draw. The
// replaying device translates them the way drv3d_DX12 does, so both GPUs draw the same pixels.
//
// Commands keep the order cocos issued them in: texture uploads made while cocos renders land between the draws that
// see the old and the new content. Textures and programs have ids that live as long as the cocos objects; the replaying
// device keeps its copies until releasedTextures names them. Everything else (vertices, indices, uniforms, pixels) is
// in `data`, one block per frame.
//
// Mirror session: the replaying device names the set of textures it holds (DrawFrame::session). A new session (first
// frame, or the device has dropped its textures after a failure) makes the backend send every texture again, in full,
// the first time a frame uses it; within a session only what changed is sent.

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "nau/3d/dag_renderStates.h"
#include "nau/3d/dag_sampler.h"

namespace nau::ui
{
    using DrawBytes = std::vector<uint8_t>;

    /// Texture slots of the cocos shaders (t0..t3 with s0..s3; the constant buffer is b1, cocos_in_out.hlsli).
    constexpr uint32_t DrawMaxTextures = 4;
    /// Vertex attributes of a cocos program (position, color, texcoord and a few spare).
    constexpr uint32_t DrawMaxVertexElements = 8;

    /// Bytes in DrawFrame::data.
    struct DrawData
    {
        uint32_t offset = 0;
        uint32_t size = 0;
    };

    struct DrawProgram
    {
        uint32_t id = 0;
        std::shared_ptr<const DrawBytes> vs; // DXIL of the cocos shader cache, as Nau creates the program from
        std::shared_ptr<const DrawBytes> ps;
    };

    struct DrawTextureDesc
    {
        uint32_t id = 0;
        uint32_t format = 0; // TEXFMT_* (TEXFMT_MASK part) GPU0 created the texture with
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t mipLevels = 1;
        bool renderTarget = false; // drawn into by cocos passes (RenderTexture); a depth format is a depth attachment
    };

    struct DrawTextureUpload
    {
        uint32_t texture = 0;
        uint32_t level = 0;
        uint32_t x = 0;
        uint32_t y = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t rowPitch = 0; // bytes between the rows in data
        DrawData data;
    };

    struct DrawVertexElement
    {
        const char* semantic = nullptr; // static string of Nau's table for the VSDR_* register (dxil::getSemanticInfoFromIndex)
        uint32_t semanticIndex = 0;
        uint32_t vsdt = 0;   // VSDT_*
        uint32_t offset = 0; // bytes, as drv3d_DX12 packs the declaration
    };

    struct DrawTextureBinding
    {
        uint32_t texture = 0; // 0: nothing bound in this slot
        d3d::SamplerInfo sampler;
    };

    /// d3d::set_render_target / d3d::set_depth of a cocos pass.
    struct DrawTarget
    {
        uint32_t color = 0; // texture id; 0 = the target cocos renders the frame into (the UI layer)
        uint32_t depth = 0; // depth texture id; 0 with internalDepth = none
        bool internalDepth = false; // the backend's own depth-stencil buffer, of the size of the frame's target
    };

    /// d3d::clearview of the bound targets.
    struct DrawClear
    {
        uint32_t mask = 0;  // CLEAR_TARGET | CLEAR_ZBUFFER | CLEAR_STENCIL
        uint32_t color = 0; // E3DCOLOR
        float depth = 1.0f;
        uint32_t stencil = 0;
    };

    struct DrawCall
    {
        uint32_t program = 0;
        shaders::RenderState state; // as handed to d3d::create_render_state (stencilRef and scissorEnabled included)
        DrawVertexElement elements[DrawMaxVertexElements];
        uint32_t elementCount = 0;
        uint32_t stride = 0;
        uint32_t primitive = 0; // PRIM_*
        uint32_t count = 0;     // vertices (or indices) the primitive count of d3d::draw/drawind amounts to
        uint32_t first = 0;     // first vertex, or first index
        uint32_t indexSize = 0; // 0: not indexed; 2 or 4 bytes
        DrawData vertices;      // the whole vertex buffer as it is at the draw
        DrawData indices;
        DrawData uniforms;      // constant buffer b1 of both stages
        DrawTextureBinding textures[DrawMaxTextures];
        int viewport[4] = {}; // x, y, width, height (d3d::setview, depth 0..1)
        int scissor[4] = {};  // x, y, width, height (d3d::setscissor), used when state.scissorEnabled
    };

    enum class DrawCommandType : uint8_t
    {
        CreateTexture,
        UploadTexture,
        GenerateMips,
        Target,
        Clear,
        Draw
    };

    struct DrawCommand
    {
        DrawCommandType type = DrawCommandType::Draw;
        uint32_t index = 0; // into the array of its type (textures, uploads, mipGenerations, targets, clears, draws)
    };

    struct DrawFrame
    {
        // Set by the caller before the frame is recorded.
        uint64_t session = 0; // mirror session of the replaying device
        uint32_t width = 0;   // size of the target cocos draws the frame into (the UI layer)
        uint32_t height = 0;

        std::vector<uint32_t> releasedTextures; // GPU0 destroyed them since the last frame; applied first
        std::vector<DrawProgram> programs;      // every program the draws of this frame use
        std::vector<DrawCommand> commands;
        std::vector<DrawTextureDesc> textures;
        std::vector<DrawTextureUpload> uploads;
        std::vector<uint32_t> mipGenerations;
        std::vector<DrawTarget> targets;
        std::vector<DrawClear> clears;
        std::vector<DrawCall> draws;
        DrawBytes data;

        // Something only GPU0 can draw (a compressed texture, a screen capture command); the frame is incomplete and
        // cocos stays on GPU0 for it. Static string.
        const char* rejection = nullptr;

        /// Empties the frame and keeps the memory for the next one.
        void reset()
        {
            releasedTextures.clear();
            programs.clear();
            commands.clear();
            textures.clear();
            uploads.clear();
            mipGenerations.clear();
            targets.clear();
            clears.clear();
            draws.clear();
            data.clear();
            rejection = nullptr;
        }
    };
}  // namespace nau::ui
