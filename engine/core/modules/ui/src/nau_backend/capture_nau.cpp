// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#include "capture_nau.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "buffer_nau.h"
#include "program_nau.h"
#include "texture_nau.h"

DAGOR_CC_BACKEND_BEGIN

namespace
{
    thread_local FrameRecorder* g_currentRecorder = nullptr;
    std::atomic<uint64_t> g_frameCounter{0};
    std::atomic<uint32_t> g_textureIds{0};

    // Textures destroyed since the last recorded frame that GPU1 may hold. Guarded by mirrorMutex().
    std::vector<uint32_t>& releasedTextures()
    {
        static std::vector<uint32_t> ids;
        return ids;
    }

    constexpr size_t alignUp(size_t value, size_t alignment)
    {
        return (value + alignment - 1) / alignment * alignment;
    }

    // D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT: a view of a constant buffer starts and ends on it.
    constexpr size_t ConstantsAlignment = 256;
    constexpr size_t DataAlignment = 16;
}  // namespace

std::mutex& mirrorMutex()
{
    static std::mutex mutex;
    return mutex;
}

uint32_t newMirrorTextureId()
{
    return g_textureIds.fetch_add(1, std::memory_order_relaxed) + 1;
}

void releaseMirror(TextureMirror& mirror)
{
    if (mirror.session != 0)
    {
        releasedTextures().push_back(mirror.id);
    }
    mirror.session = 0;
    mirror.pending.clear();
    mirror.pendingBytes = 0;
}

FrameRecorder::FrameRecorder(nau::ui::DrawFrame& frame) :
    m_frame(frame),
    m_previous(g_currentRecorder),
    m_frameId(g_frameCounter.fetch_add(1, std::memory_order_relaxed) + 1)
{
    m_frame.reset();
    {
        std::lock_guard lock{mirrorMutex()};
        m_frame.releasedTextures.swap(releasedTextures());
    }
    g_currentRecorder = this;
}

FrameRecorder::~FrameRecorder()
{
    g_currentRecorder = m_previous;
}

FrameRecorder* FrameRecorder::current()
{
    return g_currentRecorder;
}

nau::ui::DrawData FrameRecorder::addData(const void* data, size_t size, bool constants)
{
    auto& bytes = m_frame.data;
    const size_t offset = alignUp(bytes.size(), constants ? ConstantsAlignment : DataAlignment);
    bytes.resize(offset);
    const auto* begin = static_cast<const uint8_t*>(data);
    bytes.insert(bytes.end(), begin, begin + size);
    if (constants)
    {
        bytes.resize(offset + alignUp(size, ConstantsAlignment));
    }
    return {uint32_t(offset), uint32_t(size)};
}

nau::ui::DrawData FrameRecorder::addBuffer(BufferNau& buffer)
{
    if (buffer.recordedFrame != m_frameId || buffer.recordedVersion != buffer.version())
    {
        const auto& contents = buffer.contents();
        buffer.recordedData = addData(contents.data(), contents.size());
        buffer.recordedFrame = m_frameId;
        buffer.recordedVersion = buffer.version();
    }
    return buffer.recordedData;
}

uint32_t FrameRecorder::addProgram(ProgramNau& program)
{
    if (program.recordedFrame != m_frameId)
    {
        program.recordedFrame = m_frameId;
        m_frame.programs.push_back(program.drawProgram());
    }
    return program.drawProgram().id;
}

uint32_t FrameRecorder::useTexture(Texture2DNau& texture)
{
    if (!texture.getHandler())
    {
        return 0;
    }

    std::lock_guard lock{mirrorMutex()};
    auto& mirror = texture.mirror();
    const uint64_t session = m_frame.session;
    if (mirror.syncedFrame == m_frameId && mirror.session == session)
    {
        return mirror.id;
    }

    bool whole = mirror.resend;
    if (mirror.session != session)
    {
        // GPU1 has not got the texture in this session (first use, or GPU1 dropped what it had).
        mirror.session = session;
        m_frame.textures.push_back(texture.mirrorDesc());
        push(nau::ui::DrawCommandType::CreateTexture, m_frame.textures.size() - 1);
        whole = true;
    }
    else if (mirror.gpu0Draws != mirror.mirroredGpu0Draws)
    {
        // GPU0 drew into the render target while cocos was not recorded.
        whole = true;
    }

    mirror.syncedFrame = m_frameId;
    mirror.mirroredGpu0Draws = mirror.gpu0Draws;
    if (whole)
    {
        mirror.pending.clear();
        mirror.pendingBytes = 0;
        mirror.resend = false;
        if (!sendContents(texture, mirror))
        {
            // Tried again by the next frame that uses the texture; until then cocos stays on GPU0.
            mirror.resend = true;
            reject("GPU0 did not give the content of a texture");
        }
    }
    else
    {
        for (const auto& write : mirror.pending)
        {
            pushWrite(mirror.id, write);
        }
        mirror.pending.clear();
        mirror.pendingBytes = 0;
    }
    return mirror.id;
}

bool FrameRecorder::sendContents(Texture2DNau& texture, TextureMirror& mirror)
{
    if (texture.isDepth())
    {
        // Depth attachments are cleared by the passes that use them; Nau cannot read depth back.
        return true;
    }

    const auto desc = texture.mirrorDesc();
    const size_t bytesPerPixel = texture.bytesPerPixel();
    const auto sendLevel = [&](uint32_t level)
    {
        const uint32_t width = std::max(1u, desc.width >> level);
        const uint32_t height = std::max(1u, desc.height >> level);
        return texture.readLevel(level, [&](const uint8_t* rows, size_t rowPitch)
        {
            pushUpload(desc.id, level, 0, 0, width, height, rows, rowPitch, width * bytesPerPixel);
        });
    };

    if (texture.isRenderTarget())
    {
        // Never drawn: as created (cleared). Otherwise all levels, read back from GPU0.
        if (!mirror.drawnOnGpu0)
        {
            return true;
        }
        for (uint32_t level = 0; level < desc.mipLevels; ++level)
        {
            if (!sendLevel(level))
            {
                return false;
            }
        }
        return true;
    }

    // Uploaded levels from the copy Nau keeps; levels generated by GPU0 are generated by GPU1 as well.
    if ((mirror.writtenLevels & 1u) && !sendLevel(0))
    {
        return false;
    }
    if (mirror.mipsGenerated)
    {
        m_frame.mipGenerations.push_back(desc.id);
        push(nau::ui::DrawCommandType::GenerateMips, m_frame.mipGenerations.size() - 1);
    }
    for (uint32_t level = 1; level < desc.mipLevels; ++level)
    {
        if ((mirror.writtenLevels & (1u << level)) && !sendLevel(level))
        {
            return false;
        }
    }
    return true;
}

bool FrameRecorder::recordWrite(TextureMirror& mirror, TextureMirrorWrite&& write)
{
    if (mirror.syncedFrame != m_frameId || mirror.session != m_frame.session)
    {
        return false;
    }
    pushWrite(mirror.id, write);
    return true;
}

void FrameRecorder::pushWrite(uint32_t texture, const TextureMirrorWrite& write)
{
    if (write.generateMips)
    {
        m_frame.mipGenerations.push_back(texture);
        push(nau::ui::DrawCommandType::GenerateMips, m_frame.mipGenerations.size() - 1);
        return;
    }
    const size_t rowBytes = write.pixels.size() / write.height;
    pushUpload(texture, write.level, write.x, write.y, write.width, write.height, write.pixels.data(), rowBytes, rowBytes);
}

void FrameRecorder::pushUpload(uint32_t texture, uint32_t level, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                               const uint8_t* rows, size_t rowPitch, size_t rowBytes)
{
    nau::ui::DrawTextureUpload upload;
    upload.texture = texture;
    upload.level = level;
    upload.x = x;
    upload.y = y;
    upload.width = width;
    upload.height = height;
    upload.rowPitch = uint32_t(rowBytes);
    if (rowPitch == rowBytes)
    {
        upload.data = addData(rows, rowBytes * height);
    }
    else
    {
        upload.data = addData(rows, rowBytes);
        for (uint32_t row = 1; row < height; ++row)
        {
            m_frame.data.insert(m_frame.data.end(), rows + row * rowPitch, rows + row * rowPitch + rowBytes);
        }
        upload.data.size = uint32_t(rowBytes * height);
    }
    m_frame.uploads.push_back(upload);
    push(nau::ui::DrawCommandType::UploadTexture, m_frame.uploads.size() - 1);
}

void FrameRecorder::setTarget(const nau::ui::DrawTarget& target)
{
    if (m_hasTarget && m_target.color == target.color && m_target.depth == target.depth &&
        m_target.internalDepth == target.internalDepth)
    {
        return;
    }
    m_hasTarget = true;
    m_target = target;
    m_frame.targets.push_back(target);
    push(nau::ui::DrawCommandType::Target, m_frame.targets.size() - 1);
}

void FrameRecorder::clear(const nau::ui::DrawClear& clear)
{
    m_frame.clears.push_back(clear);
    push(nau::ui::DrawCommandType::Clear, m_frame.clears.size() - 1);
}

nau::ui::DrawCall& FrameRecorder::addDraw()
{
    push(nau::ui::DrawCommandType::Draw, m_frame.draws.size());
    return m_frame.draws.emplace_back();
}

void FrameRecorder::reject(const char* reason)
{
    if (!m_frame.rejection)
    {
        m_frame.rejection = reason;
    }
}

void FrameRecorder::push(nau::ui::DrawCommandType type, size_t index)
{
    m_frame.commands.push_back({type, uint32_t(index)});
}

DAGOR_CC_BACKEND_END
