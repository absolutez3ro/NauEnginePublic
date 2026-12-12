// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

// Recording of a cocos frame for the UI layer of GPU1 (nau/3d/ui_draw_frame.h).
//
// UiManagerImpl::captureDrawFrame makes a FrameRecorder current on the render thread and lets cocos render the frame.
// The backend then records what it would hand to Nau's driver instead of drawing the UI layer on GPU0:
//
// - draws, clears and target changes into the UI layer are recorded only;
// - passes into cocos textures (RenderTexture) are recorded and drawn on GPU0 as well, so the textures stay valid on
//   GPU0 whichever GPU draws the next frames;
// - texture uploads reach GPU0 as always; GPU1 gets the content of a texture the first time a frame uses it in the
//   mirror session of the frame, and then only the uploads made since its last frame (TextureMirror).
//
// Buffers record their contents once per change (BufferNau::version), programs once per frame.
#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

#include "nau/3d/ui_draw_frame.h"
#include "renderer/backend/Macros.h"

DAGOR_CC_BACKEND_BEGIN

class BufferNau;
class ProgramNau;
class Texture2DNau;

/// One write into a texture GPU1 has not received yet.
struct TextureMirrorWrite
{
    bool generateMips = false;
    uint32_t level = 0;
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    nau::ui::DrawBytes pixels; // rows of the GPU0 format, tightly packed
};

/// What GPU1 holds of a texture. Guarded by mirrorMutex().
struct TextureMirror
{
    uint32_t id = 0;
    uint64_t session = 0;     // mirror session GPU1 has the texture in; 0: never sent
    uint64_t syncedFrame = 0; // recorder frame the texture was last brought up to date in

    std::vector<TextureMirrorWrite> pending; // made since syncedFrame, in order
    size_t pendingBytes = 0;
    bool resend = false; // pending grew past the size of the texture: send it whole

    uint32_t writtenLevels = 0; // levels with content uploaded by cocos (after the last mip generation for levels > 0)
    bool mipsGenerated = false;

    bool drawnOnGpu0 = false; // render target: GPU0 has drawn into it
    uint64_t gpu0Draws = 0;   // render target: passes GPU0 drew into it while no frame was recorded
    uint64_t mirroredGpu0Draws = 0;
};

std::mutex& mirrorMutex();

/// A new id for a texture (or a texture recreated with another size or format).
uint32_t newMirrorTextureId();
/// The texture of `mirror` is destroyed: GPU1 drops its copy with the next frame. Called with mirrorMutex() held.
void releaseMirror(TextureMirror& mirror);

class FrameRecorder
{
public:
    /// Makes the recorder current on this thread. `frame` keeps session, width and height.
    explicit FrameRecorder(nau::ui::DrawFrame& frame);
    ~FrameRecorder();

    FrameRecorder(const FrameRecorder&) = delete;
    FrameRecorder& operator=(const FrameRecorder&) = delete;

    /// The recorder of this thread, if a frame is being recorded.
    static FrameRecorder* current();

    nau::ui::DrawFrame& frame()
    {
        return m_frame;
    }
    uint64_t frameId() const
    {
        return m_frameId;
    }

    /// Copies bytes into the frame. Uniform blocks are aligned and padded for a constant buffer view.
    nau::ui::DrawData addData(const void* data, size_t size, bool constants = false);
    /// The contents of the buffer, copied once per version and frame.
    nau::ui::DrawData addBuffer(BufferNau& buffer);
    uint32_t addProgram(ProgramNau& program);
    /// Brings GPU1's copy of the texture up to date before the next command and returns its id.
    uint32_t useTexture(Texture2DNau& texture);

    /// A write cocos made into a texture while this frame is recorded. Returns false if GPU1 does not hold the texture
    /// in this frame yet (the write is then kept in the mirror). Called with mirrorMutex() held.
    bool recordWrite(TextureMirror& mirror, TextureMirrorWrite&& write);

    void setTarget(const nau::ui::DrawTarget& target);
    const nau::ui::DrawTarget& target() const
    {
        return m_target;
    }
    void clear(const nau::ui::DrawClear& clear);
    nau::ui::DrawCall& addDraw();

    /// The frame cannot be drawn on GPU1. Static string; the first reason is kept.
    void reject(const char* reason);

private:
    void push(nau::ui::DrawCommandType type, size_t index);
    void pushWrite(uint32_t texture, const TextureMirrorWrite& write);
    void pushUpload(uint32_t texture, uint32_t level, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                    const uint8_t* rows, size_t rowPitch, size_t rowBytes);
    bool sendContents(Texture2DNau& texture, TextureMirror& mirror);

    nau::ui::DrawFrame& m_frame;
    FrameRecorder* m_previous = nullptr;
    uint64_t m_frameId = 0;
    nau::ui::DrawTarget m_target;
    bool m_hasTarget = false;
};

DAGOR_CC_BACKEND_END
