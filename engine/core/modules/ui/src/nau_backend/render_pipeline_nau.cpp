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


#include "render_pipeline_nau.h"

#include <assert.h>

#include "depth_stencil_state_nau.h"
#include "program_nau.h"
#include "texture_nau.h"
#include "capture_nau.h"
#include "nau/dxil/compiled_shader_header.h"
#include "utils_nau.h"

#include <algorithm>
#include <vector>

DAGOR_CC_BACKEND_BEGIN

void RenderPipelineNau::update(const cocos2d::PipelineDescriptor& pipelineDescirptor, const cocos2d::backend::RenderPassDescriptor& renderpassDescriptor)
{
    m_pipelineDescriptor = pipelineDescirptor;
    m_renderPassDescriptor = renderpassDescriptor;
}

namespace
{
    // The vertex elements of a cocos layout in the order of their offsets. The vertex declaration of Nau has no
    // offsets: it packs the elements one after another and skips whole dwords (VSD_SKIP).
    template <typename F>
    void forEachVertexElement(const cocos2d::backend::VertexLayout& layout, F&& element)
    {
        using Attribute = cocos2d::backend::VertexLayout::Attribute;
        const auto& attributes = layout.getAttributes();
        std::vector<const Attribute*> ordered;
        ordered.reserve(attributes.size());
        for (const auto& [name, attribute] : attributes)
        {
            ordered.push_back(&attribute);
        }
        std::sort(ordered.begin(), ordered.end(), [](const Attribute* a, const Attribute* b)
        {
            return a->offset < b->offset;
        });
        for (const auto* attribute : ordered)
        {
            VSDR reg = VSDR(-1);
            if (attribute->name == "a_position")
            {
                reg = VSDR_POS;
            }
            else if (attribute->name == "a_color")
            {
                reg = VSDR_DIFF;
            }
            else if (attribute->name == "a_texCoord")
            {
                reg = VSDR_TEXC0;
            }
            NAU_ASSERT(reg != VSDR(-1), "Unknown vertex attribute {}", attribute->name.c_str());
            element(reg, cocos_utils::toNauAttributeFormat(attribute->format, attribute->needToBeNormallized),
                    uint32_t(attribute->offset));
        }
    }

    // Bytes of a vertex element (drv3d_DX12 InputLayout::fromVdecl).
    uint32_t vertexElementSize(uint32_t vsdt)
    {
        switch (vsdt)
        {
            case VSDT_FLOAT1:
            case VSDT_INT1:
            case VSDT_UINT1:
            case VSDT_E3DCOLOR:
            case VSDT_UBYTE4:
                return 4;
            case VSDT_FLOAT2:
            case VSDT_INT2:
            case VSDT_UINT2:
                return 8;
            case VSDT_FLOAT3:
            case VSDT_INT3:
            case VSDT_UINT3:
                return 12;
            case VSDT_FLOAT4:
            case VSDT_INT4:
            case VSDT_UINT4:
                return 16;
            default:
                NAU_FAILURE("Unexpected vertex element type {:#x}", vsdt);
                return 0;
        }
    }
}  // namespace

void RenderPipelineNau::describe(shaders::RenderState& renderState) const
{
    const auto& blend = m_pipelineDescriptor.blendDescriptor;
    renderState.colorWr = cocos_utils::toNauWriteMask(blend.writeMask);

    if (blend.blendEnabled)
    {
        for (auto& blendParam : renderState.blendParams)
        {
            blendParam.ablend = 1;
            blendParam.blendOp = cocos_utils::toNauBlendOperation(blend.rgbBlendOperation);
            blendParam.ablendFactors.src = cocos_utils::toNauBlendFactor(blend.sourceRGBBlendFactor);
            blendParam.ablendFactors.dst = cocos_utils::toNauBlendFactor(blend.destinationRGBBlendFactor);

            // UI layer (graphics/src/render_window/render_graph.cpp, ui_layer): the alpha channel of the target has to
            // hold the coverage of the UI, a = src.a + dst.a * (1 - src.a), so the layer can be composited over the
            // scene later. Color factors stay as cocos sets them: SRC_ALPHA / INV_SRC_ALPHA writes premultiplied color
            // into a transparent target, ONE / INV_SRC_ALPHA (premultiplied textures) keeps it premultiplied.
            // Additive draws (dst = ONE) add light and do not cover the scene. The alpha of the back buffer is never
            // displayed, so drawing straight into the back buffer looks the same as before.
            blendParam.sepablend = 1;
            if (blendParam.ablendFactors.dst == BLEND_ONE)
            {
                blendParam.sepablendFactors.src = BLEND_ZERO;
                blendParam.sepablendFactors.dst = BLEND_ONE;
            }
            else
            {
                blendParam.sepablendFactors.src = BLEND_ONE;
                blendParam.sepablendFactors.dst = BLEND_INVSRCALPHA;
            }
            blendParam.sepablendOp = BLENDOP_ADD;
        }
    }
}

void RenderPipelineNau::apply()
{
    ProgramNau* program = dynamic_cast<ProgramNau*>(m_pipelineDescriptor.programState->getProgram());
    NAU_ASSERT(program != nullptr);

    char* buffer = nullptr;
    std::size_t size = 0;
    m_pipelineDescriptor.programState->getVertexUniformBuffer(&buffer, size);

    // One buffer for all programs: it grows to the largest uniform block.
    if (!consBuffer || consBufferSize < size)
    {
        if (consBuffer)
        {
            consBuffer->destroy();
        }
        consBufferSize = size;
        consBuffer = d3d::create_cb(int(size), SBCF_DYNAMIC);
    }
    if (size)
    {
        consBuffer->updateData(0, size, buffer, VBLOCK_WRITEONLY);
    }

    d3d::set_const_buffer(STAGE_PS, 1, consBuffer);
    d3d::set_const_buffer(STAGE_VS, 1, consBuffer);

    for (auto& [location, texture] : m_pipelineDescriptor.programState->getVertexTextureInfos())
    {
        static_cast<Texture2DNau*>(texture.textures[0])->apply(texture.slot[0]);
    }

    eastl::vector<VSDTYPE> ilDefVec;
    uint32_t packed = 0;
    forEachVertexElement(*m_pipelineDescriptor.programState->getVertexLayout(), [&](VSDR reg, VSDT type, uint32_t offset)
    {
        NAU_ASSERT(offset >= packed && (offset - packed) % 4 == 0, "Vertex attributes overlap or are not dword aligned");
        for (uint32_t gap = (offset - packed) / 4; gap > 0;)
        {
            const uint32_t skip = std::min(gap, 15u);
            ilDefVec.push_back(VSD_SKIP(skip));
            gap -= skip;
        }
        ilDefVec.push_back(VSD_REG(reg, type));
        packed = offset + vertexElementSize(uint32_t(type));
    });
    ilDefVec.push_back(VSD_END);

    d3d::set_program(program->getHandler(d3d::create_vdecl(ilDefVec.data())));
}

void RenderPipelineNau::record(FrameRecorder& recorder, nau::ui::DrawCall& draw) const
{
    auto* programState = m_pipelineDescriptor.programState;
    auto* program = dynamic_cast<ProgramNau*>(programState->getProgram());
    NAU_ASSERT(program != nullptr);
    draw.program = recorder.addProgram(*program);

    const auto& layout = *programState->getVertexLayout();
    draw.stride = uint32_t(layout.getStride());
    draw.elementCount = 0;
    forEachVertexElement(layout, [&](VSDR reg, VSDT type, uint32_t offset)
    {
        NAU_ASSERT(draw.elementCount < nau::ui::DrawMaxVertexElements);
        auto& element = draw.elements[draw.elementCount++];
        const auto* semantic = dxil::getSemanticInfoFromIndex(uint32_t(reg));
        NAU_ASSERT(semantic != nullptr);
        element.semantic = semantic->name;
        element.semanticIndex = semantic->index;
        element.vsdt = uint32_t(type);
        element.offset = offset;
    });

    char* buffer = nullptr;
    std::size_t size = 0;
    programState->getVertexUniformBuffer(&buffer, size);
    draw.uniforms = size ? recorder.addData(buffer, size, true) : nau::ui::DrawData{};
}

RenderPipelineNau::~RenderPipelineNau()
{
    if (consBuffer)
    {
        consBuffer->destroy();
    }
}

DAGOR_CC_BACKEND_END
