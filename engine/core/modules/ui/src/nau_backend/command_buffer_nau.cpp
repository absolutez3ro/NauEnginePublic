// Copyright 2024 N-GINN LLC. All rights reserved.
/****************************************************************************
 Copyright (c) 2018-2019 Xiamen Yaji Software Co., Ltd.

 http://www.cocos2d-x.org

 Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights
 to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 copies of the Software, and to permit persons to whom the Software is
 furnished to do so, subject to the following conditions:

 The above copyright notice and this permission notice shall be included in
 all copies or substantial portions of the Software.

 THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 THE SOFTWARE.
 ****************************************************************************/


#include "command_buffer_nau.h"

#include <nau/math/dag_color.h>

#include <algorithm>

#include "base/CCDirector.h"
#include "base/CCEventDispatcher.h"
#include "base/CCEventType.h"
#include "base/ccMacros.h"
#include "buffer_nau.h"
#include "capture_nau.h"
#include "depth_stencil_state_nau.h"
#include "program_nau.h"
#include "render_pipeline_nau.h"
#include "texture_nau.h"
#include "utils_nau.h"

DAGOR_CC_BACKEND_BEGIN

namespace
{
    using namespace cocos2d::backend;

    Texture* getHandler(TextureBackend* texture)
    {
        if (!texture)
        {
            return nullptr;
        }
        switch (texture->getTextureType())
        {
            case TextureType::TEXTURE_2D:
                return static_cast<Texture2DNau*>(texture)->getHandler();
            case TextureType::TEXTURE_CUBE:
                return static_cast<TextureCubeNau*>(texture)->getHandler();
            default:
                NAU_FAILURE();
                return nullptr;
        }
    }

    Texture2DNau* asTexture2D(TextureBackend* texture)
    {
        return texture && texture->getTextureType() == TextureType::TEXTURE_2D ? static_cast<Texture2DNau*>(texture) : nullptr;
    }

    inline float fromOpenGLtoDx12Depth(float depth)
    {
        // OpenGL depth: [-1; 1]
        // DX depth: [0; 1]
        return (depth + 1) / 2;
    }

    // Vertices (or indices) Nau draws for a primitive count of d3d::draw / d3d::drawind.
    uint32_t vertexCount(PRIM primitive, int primitives)
    {
        switch (primitive)
        {
            case PRIM_POINTLIST:
                return uint32_t(primitives);
            case PRIM_LINELIST:
                return uint32_t(primitives) * 2;
            case PRIM_LINESTRIP:
                return uint32_t(primitives) + 1;
            case PRIM_TRISTRIP:
                return uint32_t(primitives) + 2;
            case PRIM_TRILIST:
            default:
                return uint32_t(primitives) * 3;
        }
    }
}  // namespace

CommandBufferNau::CommandBufferNau()
{
}

CommandBufferNau::~CommandBufferNau()
{
    CC_SAFE_RELEASE_NULL(_depthStencilStateGL);
    cleanResources();
}

void CommandBufferNau::beginFrame(BaseTexture* backBuffer)
{
    m_backBuffer = backBuffer;
    m_colorTarget = nullptr;
    m_depthTarget = DepthTarget::None;
    m_depthAttachment = nullptr;
}

void CommandBufferNau::beginRenderPass(const RenderPassDescriptor& descirptor)
{
    applyRenderPassDescriptor(descirptor);
}

bool CommandBufferNau::drawsOnGpu0() const
{
    // While a frame is recorded for GPU1, GPU0 draws only the passes into cocos textures (capture_nau.h).
    return !FrameRecorder::current() || m_colorTarget != nullptr;
}

void CommandBufferNau::applyRenderPassDescriptor(const RenderPassDescriptor& descirptor)
{
    // The targets the calls below leave set on GPU0: setting color target 0 drops the depth target, a descriptor with
    // a color texture it does not need keeps the targets of the previous pass.
    const bool useColorAttachmentExternal = descirptor.needColorAttachment && descirptor.colorAttachmentsTexture[0];
    const bool useDepthAttachmentExternal = descirptor.depthTestEnabled && descirptor.depthAttachmentTexture;
    const bool useStencilAttachmentExternal = descirptor.stencilTestEnabled && descirptor.stencilAttachmentTexture;
    const bool useInternalDepth = (descirptor.depthTestEnabled || descirptor.stencilTestEnabled) && descirptor.depthAttachmentTexture == nullptr;

    const bool setsColor = useColorAttachmentExternal || descirptor.colorAttachmentsTexture[0] == nullptr;
    if (setsColor)
    {
        m_colorTarget = useColorAttachmentExternal ? asTexture2D(descirptor.colorAttachmentsTexture[0]) : nullptr;
        m_depthTarget = DepthTarget::None;
        m_depthAttachment = nullptr;
    }
    if (useInternalDepth)
    {
        m_depthTarget = DepthTarget::Internal;
        m_depthAttachment = nullptr;
    }
    if (useDepthAttachmentExternal || useStencilAttachmentExternal)
    {
        m_depthAttachment = asTexture2D(descirptor.depthAttachmentTexture);
        m_depthTarget = m_depthAttachment ? DepthTarget::Attachment : DepthTarget::None;
    }

    // Color is cleared in cocos textures only: in the target of the frame the UI is drawn over what it holds (the
    // scene, or the cleared UI layer).
    int clearMask = 0;
    if (descirptor.needClearColor && m_colorTarget)
    {
        clearMask |= CLEAR_TARGET;
    }
    if (descirptor.needClearDepth)
    {
        clearMask |= CLEAR_ZBUFFER;
    }
    if (descirptor.needClearStencil)
    {
        clearMask |= CLEAR_STENCIL;
    }
    const auto clearColor = e3dcolor(nau::math::Color4(descirptor.clearColorValue.data()));
    const float clearDepth = fromOpenGLtoDx12Depth(descirptor.clearDepthValue);

    if (auto* recorder = FrameRecorder::current())
    {
        nau::ui::DrawTarget target;
        target.color = m_colorTarget ? recorder->useTexture(*m_colorTarget) : 0;
        target.depth = m_depthTarget == DepthTarget::Attachment ? recorder->useTexture(*m_depthAttachment) : 0;
        target.internalDepth = m_depthTarget == DepthTarget::Internal;
        recorder->setTarget(target);
        if (clearMask)
        {
            nau::ui::DrawClear clear;
            clear.mask = uint32_t(clearMask);
            clear.color = clearColor.u;
            clear.depth = clearDepth;
            clear.stencil = descirptor.clearStencilValue;
            recorder->clear(clear);
        }
    }

    if (!drawsOnGpu0())
    {
        return;
    }

    if (useColorAttachmentExternal)
    {
        for (int i = 0; i < MAX_COLOR_ATTCHMENT; ++i)
        {
            d3d::set_render_target(i, getHandler(descirptor.colorAttachmentsTexture[i]), 0);
        }
    }
    else if (descirptor.colorAttachmentsTexture[0] == nullptr)
    {
        d3d::set_render_target(m_backBuffer, 0);
    }

    if (useInternalDepth)
    {
        updateDepthTexture();
        d3d::set_depth(_depthTarget, 0, DepthAccess::RW);
    }
    if (useDepthAttachmentExternal || useStencilAttachmentExternal)
    {
        d3d::set_depth(getHandler(descirptor.depthAttachmentTexture), 0, DepthAccess::RW);
    }

    if (clearMask)
    {
        d3d::clearview(clearMask, clearColor, clearDepth, descirptor.clearStencilValue);
        if ((clearMask & CLEAR_TARGET) && m_colorTarget)
        {
            m_colorTarget->noteGpu0Pass(FrameRecorder::current() != nullptr);
        }
    }
}

void CommandBufferNau::setRenderPipeline(RenderPipeline* renderPipeline)
{
    NAU_ASSERT(renderPipeline != nullptr);
    if (renderPipeline == nullptr)
        return;

    RenderPipelineNau* rp = static_cast<RenderPipelineNau*>(renderPipeline);
    rp->retain();
    CC_SAFE_RELEASE(_renderPipeline);
    _renderPipeline = rp;
}

void CommandBufferNau::setViewport(int x, int y, unsigned int w, unsigned int h)
{
    _viewPort.x = x;
    _viewPort.y = y;
    _viewPort.w = w;
    _viewPort.h = h;
}

void CommandBufferNau::setCullMode(CullMode mode)
{
    _cullMode = mode;
}

void CommandBufferNau::setWinding(Winding winding)
{
    _winding = winding;
}

void CommandBufferNau::setIndexBuffer(Buffer* buffer)
{
    NAU_ASSERT(buffer != nullptr);
    if (buffer == nullptr)
        return;

    buffer->retain();
    CC_SAFE_RELEASE(_indexBuffer);
    _indexBuffer = static_cast<BufferNau*>(buffer);
}

void CommandBufferNau::setVertexBuffer(Buffer* buffer)
{
    assert(buffer != nullptr);
    if (buffer == nullptr || _vertexBuffer == buffer)
        return;

    buffer->retain();
    _vertexBuffer = static_cast<BufferNau*>(buffer);
}

void CommandBufferNau::setProgramState(ProgramState* programState)
{
    CC_SAFE_RETAIN(programState);
    CC_SAFE_RELEASE(_programState);
    _programState = programState;
}

void CommandBufferNau::drawArrays(PrimitiveType primitiveType, std::size_t start, std::size_t count)
{
    draw(primitiveType, start, count, false);
}

void CommandBufferNau::drawElements(PrimitiveType primitiveType, IndexFormat indexType, std::size_t count, std::size_t offset)
{
    NAU_ASSERT(indexType != IndexFormat::U_INT, "int32 indexes are unsupported. It should be part of buffers description.");
    draw(primitiveType, offset / sizeof(uint16_t), count, true);
}

void CommandBufferNau::draw(PrimitiveType primitiveType, std::size_t first, std::size_t count, bool indexed)
{
    const int primitives = cocos_utils::toNauPrimitiveCountFromVertexCount(count, primitiveType);
    if (primitives > 0 && _renderPipeline && _programState && _vertexBuffer && (!indexed || _indexBuffer))
    {
        // The pass the draw belongs to (the pipeline keeps the descriptor of its pass).
        applyRenderPassDescriptor(_renderPipeline->m_renderPassDescriptor);
        const shaders::RenderState state = describeState();

        if (auto* recorder = FrameRecorder::current())
        {
            recordDraw(*recorder, state, primitiveType, first, primitives, indexed);
        }
        if (drawsOnGpu0())
        {
            drawOnGpu0(state, primitiveType, first, primitives, indexed);
        }
    }
    cleanResources();
}

shaders::RenderState CommandBufferNau::describeState() const
{
    shaders::RenderState rendState;

    // cocos culls in OpenGL terms: front faces wind as setWinding says, counter-clockwise by default. CULL_CW culls the
    // back faces of that default (utils_nau.h toNauCullMode); clockwise front faces swap the culled side.
    rendState.cull = cocos_utils::toNauCullMode(_cullMode);
    if (_winding == Winding::CLOCK_WISE && rendState.cull != CULL_NONE)
    {
        rendState.cull = rendState.cull == CULL_CW ? CULL_CCW : CULL_CW;
    }

    // Set depth/stencil state.
    if (_depthStencilStateGL)
    {
        _depthStencilStateGL->apply(rendState);
        rendState.stencilRef = _stencilReferenceValueFront;
    }
    else
    {
        rendState.stencil.func = 0;
        rendState.ztest = 0;
    }

    _renderPipeline->describe(rendState);
    rendState.scissorEnabled = m_scissorEnabled;
    return rendState;
}

std::array<int, 4> CommandBufferNau::scissorRect() const
{
    // cocos gives the rectangle in OpenGL window coordinates, rows counted from the bottom. Nau's viewport takes the
    // cocos viewport as is (d3d::setview below), so OpenGL row r of the viewport is row 2 * y + h - r of the target.
    const int x = int(m_scissor[0]);
    const int width = int(m_scissor[2]);
    const int height = int(m_scissor[3]);
    const int top = 2 * _viewPort.y + int(_viewPort.h) - (int(m_scissor[1]) + height);
    return {x, top, width, height};
}

void CommandBufferNau::drawOnGpu0(const shaders::RenderState& state, PrimitiveType primitiveType, std::size_t first,
                                  int primitives, bool indexed)
{
    bindVertexBuffer();
    bindIndexBuffer();

    _renderPipeline->apply();

    auto it = std::find_if(cachedRS.begin(), cachedRS.end(), [&state](const auto& item)
    {
        return item.first == state;
    });
    if (it == cachedRS.end())
    {
        auto renderState = d3d::create_render_state(state);
        cachedRS.push_back({state, renderState});
        d3d::set_render_state(renderState);
    }
    else
    {
        d3d::set_render_state(it->second);
    }

    d3d::setview(_viewPort.x, _viewPort.y, _viewPort.w, _viewPort.h, 0, 1);
    if (m_scissorEnabled)
    {
        const auto rect = scissorRect();
        d3d::setscissor(rect[0], rect[1], rect[2], rect[3]);
    }

    const PRIM primitive = cocos_utils::toNauPrimitiveType(primitiveType);
    if (indexed)
    {
        d3d::drawind(primitive, int(first), primitives, 0);
    }
    else
    {
        d3d::draw(primitive, int(first), primitives);
    }

    if (m_colorTarget)
    {
        m_colorTarget->noteGpu0Pass(FrameRecorder::current() != nullptr);
    }
}

void CommandBufferNau::recordDraw(FrameRecorder& recorder, const shaders::RenderState& state, PrimitiveType primitiveType,
                                  std::size_t first, int primitives, bool indexed)
{
    // Textures first: bringing GPU1's copies up to date adds commands that have to precede the draw.
    nau::ui::DrawTextureBinding textures[nau::ui::DrawMaxTextures];
    for (const auto& [location, info] : _programState->getVertexTextureInfos())
    {
        if (info.slot.empty() || info.textures.empty())
        {
            continue;
        }
        const int slot = info.slot[0];
        auto* texture = asTexture2D(info.textures[0]);
        if (slot < 0 || slot >= int(nau::ui::DrawMaxTextures) || (info.textures[0] && !texture))
        {
            recorder.reject("a texture slot or a cube texture the UI layer does not bind");
            continue;
        }
        if (texture)
        {
            textures[slot].texture = recorder.useTexture(*texture);
            textures[slot].sampler = texture->samplerInfo();
        }
    }
    const auto vertices = recorder.addBuffer(*_vertexBuffer);
    const auto indices = indexed ? recorder.addBuffer(*_indexBuffer) : nau::ui::DrawData{};

    auto& draw = recorder.addDraw();
    draw.state = state;
    _renderPipeline->record(recorder, draw);
    const PRIM primitive = cocos_utils::toNauPrimitiveType(primitiveType);
    draw.primitive = uint32_t(primitive);
    draw.count = vertexCount(primitive, primitives);
    draw.first = uint32_t(first);
    draw.indexSize = indexed ? 2 : 0;
    draw.vertices = vertices;
    draw.indices = indices;
    std::copy(std::begin(textures), std::end(textures), std::begin(draw.textures));
    draw.viewport[0] = _viewPort.x;
    draw.viewport[1] = _viewPort.y;
    draw.viewport[2] = int(_viewPort.w);
    draw.viewport[3] = int(_viewPort.h);
    const auto scissor = scissorRect();
    std::copy(scissor.begin(), scissor.end(), std::begin(draw.scissor));
}

void CommandBufferNau::endRenderPass()
{
}

void CommandBufferNau::endFrame()
{
}

void CommandBufferNau::setDepthStencilState(DepthStencilState* depthStencilState)
{
    CC_SAFE_RELEASE_NULL(_depthStencilStateGL);

    if (depthStencilState)
    {
        _depthStencilStateGL = static_cast<DepthStencilStateNau*>(depthStencilState);
    }
}

void CommandBufferNau::bindVertexBuffer() const
{
    // Bind vertex buffers and set the attributes.
    auto vertexLayout = _programState->getVertexLayout();

    if (!vertexLayout->isValid())
        return;

    d3d::setvsrc_ex(0, _vertexBuffer->getHandler(), 0, vertexLayout->getStride());
}

void CommandBufferNau::bindIndexBuffer() const
{
    if (_indexBuffer)
    {
        d3d::setind(_indexBuffer->getHandler());
    }
    else
    {
        d3d::setind(nullptr);
    }
}

void CommandBufferNau::cleanResources()
{
    CC_SAFE_RELEASE_NULL(_indexBuffer);
    CC_SAFE_RELEASE_NULL(_programState);
    CC_SAFE_RELEASE_NULL(_vertexBuffer);
}

void CommandBufferNau::setLineWidth(float lineWidth)
{
    // TODO: Special geometry shader for this case
}

void CommandBufferNau::setScissorRect(bool isEnabled, float x, float y, float width, float height)
{
    // Applied with the render state of each draw (scissorEnabled) and d3d::setscissor after its viewport.
    m_scissorEnabled = isEnabled;
    m_scissor[0] = x;
    m_scissor[1] = y;
    m_scissor[2] = width;
    m_scissor[3] = height;
}

void CommandBufferNau::captureScreen(std::function<void(const unsigned char*, int, int)> callback)
{
    ::TextureInfo info;
    d3d::get_backbuffer_tex()->getinfo(info, 0);

    NAU_ASSERT((info.cflg & TEXFMT_MASK) == TEXFMT_R8G8B8A8);

    const unsigned char* data = new unsigned char[info.w * info.h * sizeof(math::E3DCOLOR)];
    callback(data, info.w, info.h);
    delete[] data;

    // TODO: using render thread and optimal API.
}

void CommandBufferNau::updateDepthTexture()
{
    ::TextureInfo info;
    d3d::get_backbuffer_tex()->getinfo(info, 0);

    if ((_bbSize != math::IVector2{info.w, info.h}) || (_depthTarget == nullptr))
    {
        _bbSize = math::IVector2{info.w, info.h};
        if (_depthTarget)
        {
            _depthTarget->destroy();
        }

        auto flags = TEXFMT_DEPTH24 | TEXCF_CLEAR_ON_CREATE | TEXCF_RTARGET;

        _depthTarget = d3d::create_tex(nullptr, info.w, info.h, flags, 1);
    }
}

DAGOR_CC_BACKEND_END
