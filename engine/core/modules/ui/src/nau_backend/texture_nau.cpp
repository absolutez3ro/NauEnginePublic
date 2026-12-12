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


#include "texture_nau.h"

#include <algorithm>
#include <cstring>
#include <mutex>

#include "base/CCDirector.h"
#include "base/CCEventDispatcher.h"
#include "base/CCEventListenerCustom.h"
#include "base/CCEventType.h"
#include "base/ccMacros.h"
#include "nau/3d/dag_lockTexture.h"
#include "platform/CCPlatformConfig.h"
#include "utils_nau.h"

DAGOR_CC_BACKEND_BEGIN

namespace
{
    bool requiresConversion(cocos2d::backend::PixelFormat format)
    {
        switch (format)
        {
            case cocos2d::backend::PixelFormat::RGBA4444:
            case cocos2d::backend::PixelFormat::RGB888:
            case cocos2d::backend::PixelFormat::RGB5A1:
                return true;
            default:
                return false;
        }
    }

    // cocos pixels (OpenGL packing) in the layout of the TEXFMT the texture is created with (utils_nau.h toNauTypes).
    eastl::unique_ptr<uint8_t[]> convertData(cocos2d::backend::PixelFormat format, const uint8_t* data, std::size_t width, std::size_t height)
    {
        const std::size_t count = width * height;
        switch (format)
        {
            case cocos2d::backend::PixelFormat::RGBA4444:
            {
                // GL_UNSIGNED_SHORT_4_4_4_4 (R in the high bits, A in the low) -> B4G4R4A4 (B in the low bits, A in the high).
                eastl::unique_ptr<uint8_t[]> converted{new uint8_t[count * 2]};
                for (std::size_t i = 0; i < count; ++i)
                {
                    uint16_t v;
                    std::memcpy(&v, data + i * 2, 2);
                    v = uint16_t(((v & 0xFu) << 12) | (v >> 4));
                    std::memcpy(converted.get() + i * 2, &v, 2);
                }
                return converted;
            }
            case cocos2d::backend::PixelFormat::RGB5A1:
            {
                // GL_UNSIGNED_SHORT_5_5_5_1 (R in the high bits, A in bit 0) -> B5G5R5A1 (B in the low bits, A in bit 15).
                eastl::unique_ptr<uint8_t[]> converted{new uint8_t[count * 2]};
                for (std::size_t i = 0; i < count; ++i)
                {
                    uint16_t v;
                    std::memcpy(&v, data + i * 2, 2);
                    v = uint16_t((v >> 1) | ((v & 1u) << 15));
                    std::memcpy(converted.get() + i * 2, &v, 2);
                }
                return converted;
            }
            case cocos2d::backend::PixelFormat::RGB888:
            {
                eastl::unique_ptr<uint8_t[]> converted{new uint8_t[count * 4]};
                for (std::size_t i = 0; i < count; ++i)
                {
                    converted[i * 4] = data[i * 3];
                    converted[i * 4 + 1] = data[i * 3 + 1];
                    converted[i * 4 + 2] = data[i * 3 + 2];
                    converted[i * 4 + 3] = 255;
                }
                return converted;
            }
            default:
                return nullptr;
        }
    }

    template <size_t dataLength>
    void writeDataToTexture(Texture* texture, const uint8_t* data,  //
                            eastl::optional<int> layer,
                            std::size_t level,
                            std::size_t width,
                            std::size_t height,
                            std::size_t xoffset,
                            std::size_t yoffset)
    {
        struct element
        {
            std::byte data[dataLength];
        };

        auto image = LockedImage<Image2DView<element>>::lock_texture(texture, layer, level, TEXLOCK_WRITE);
        for (std::size_t row = yoffset; row < yoffset + height; ++row)
        {
            image.writeElems(eastl::span(reinterpret_cast<const element*>(data) + (row - yoffset) * width, width), row, xoffset, width);
        }
    }

    void writeTexture(Texture* texture, const uint8_t* data, eastl::optional<int> layer, std::size_t level, std::size_t width,
                      std::size_t height, std::size_t xoffset, std::size_t yoffset)
    {
        ::TextureInfo info;
        texture->getinfo(info, int(level));
        const auto& desc = get_tex_format_desc(info.cflg & TEXFMT_MASK);
        switch (desc.bytesPerElement)
        {
            case 1:
                writeDataToTexture<1>(texture, data, layer, level, width, height, xoffset, yoffset);
                break;
            case 2:
                writeDataToTexture<2>(texture, data, layer, level, width, height, xoffset, yoffset);
                break;
            case 4:
                writeDataToTexture<4>(texture, data, layer, level, width, height, xoffset, yoffset);
                break;
            case 8:
                writeDataToTexture<8>(texture, data, layer, level, width, height, xoffset, yoffset);
                break;
            case 16:
                writeDataToTexture<16>(texture, data, layer, level, width, height, xoffset, yoffset);
                break;
            default:
                NAU_FAILURE_ALWAYS("Unsupported format {}.", get_tex_format_name(desc.dagorTextureFormat));
                break;
        }
    }
}  // namespace

void TextureInfoNau::applySamplerDescriptor(const cocos2d::backend::SamplerDescriptor& descriptor)
{
    samplerInfo = {};
    samplerInfo.mip_map_mode = cocos_utils::toNauMipMapMode(descriptor.minFilter);
    samplerInfo.filter_min_mode = cocos_utils::toNauFilter(descriptor.minFilter);
    samplerInfo.filter_mag_mode = cocos_utils::toNauFilter(descriptor.magFilter);
    samplerInfo.address_mode_u = cocos_utils::toNauAddressMode(descriptor.sAddressMode);
    samplerInfo.address_mode_v = cocos_utils::toNauAddressMode(descriptor.tAddressMode);
    sampler = d3d::create_sampler(samplerInfo);
}

Texture2DNau::Texture2DNau(const cocos2d::backend::TextureDescriptor& descriptor) :
    Texture2DBackend(descriptor)
{
    updateTextureDescriptor(descriptor);
}

void Texture2DNau::updateTextureDescriptor(const cocos2d::backend::TextureDescriptor& descriptor)
{
    TextureBackend::updateTextureDescriptor(descriptor);
    _textureInfo.format = cocos_utils::toNauTypes(descriptor.textureFormat);
    // 0 would ask Nau for the full chain, which nothing fills: a render target sampled smaller than its size would read
    // the empty levels. cocos passes the number of levels it uploads.
    _textureInfo.mipmapNum = std::max<uint32_t>(1, descriptor.mipmapNum);

    updateSamplerDescriptor(descriptor.samplerDescriptor);

    destroyTexture();
    {
        // Another texture for GPU1: a new id, nothing sent yet.
        std::lock_guard lock{mirrorMutex()};
        releaseMirror(m_mirror);
        m_mirror = {};
        m_mirror.id = newMirrorTextureId();
    }

    if (_width * _height == 0)
    {
        return;
    }

    auto flags = cocos_utils::toNauTypes(_textureFormat) | TEXCF_CLEAR_ON_CREATE;
    flags |= isRenderTarget() ? TEXCF_RTARGET : TEXCF_DYNAMIC;
    _textureInfo.texture = d3d::create_tex(nullptr, _width, _height, flags, _textureInfo.mipmapNum);
}

void Texture2DNau::destroyTexture()
{
    if (_textureInfo.texture)
    {
        _textureInfo.texture->destroy();
        _textureInfo.texture = nullptr;
    }
}

Texture2DNau::~Texture2DNau()
{
    destroyTexture();
    std::lock_guard lock{mirrorMutex()};
    releaseMirror(m_mirror);
}

void Texture2DNau::updateSamplerDescriptor(const cocos2d::backend::SamplerDescriptor& sampler)
{
    _textureInfo.applySamplerDescriptor(sampler);
}

nau::ui::DrawTextureDesc Texture2DNau::mirrorDesc() const
{
    nau::ui::DrawTextureDesc desc;
    desc.id = m_mirror.id;
    desc.format = uint32_t(_textureInfo.format) & TEXFMT_MASK;
    desc.width = uint32_t(_width);
    desc.height = uint32_t(_height);
    desc.mipLevels = _textureInfo.mipmapNum;
    desc.renderTarget = isRenderTarget();
    return desc;
}

uint32_t Texture2DNau::bytesPerPixel() const
{
    return get_tex_format_desc(uint32_t(_textureInfo.format) & TEXFMT_MASK).bytesPerElement;
}

void Texture2DNau::noteGpu0Pass(bool recorded)
{
    std::lock_guard lock{mirrorMutex()};
    m_mirror.drawnOnGpu0 = true;
    if (!recorded)
    {
        ++m_mirror.gpu0Draws;
    }
}

void Texture2DNau::writePixels(uint8_t* data, std::size_t level, std::size_t x, std::size_t y, std::size_t width, std::size_t height)
{
    if (!_textureInfo.texture || !width || !height)
    {
        return;
    }

    eastl::unique_ptr<uint8_t[]> convertedData;
    if (requiresConversion(_textureFormat))
    {
        convertedData = convertData(_textureFormat, data, width, height);
        data = convertedData.get();
    }

    writeTexture(_textureInfo.texture, data, eastl::nullopt, level, width, height, x, y);

    // GPU1 receives the same write: inline if the frame being recorded already uses the texture, else with the next
    // frame that does. A texture GPU1 does not hold yet is sent whole then, the write is not kept.
    std::lock_guard lock{mirrorMutex()};
    auto& mirror = m_mirror;
    mirror.writtenLevels |= 1u << level;
    if (mirror.session == 0 || mirror.resend)
    {
        return;
    }

    TextureMirrorWrite write;
    write.level = uint32_t(level);
    write.x = uint32_t(x);
    write.y = uint32_t(y);
    write.width = uint32_t(width);
    write.height = uint32_t(height);
    const size_t bytes = width * height * bytesPerPixel();
    write.pixels.assign(data, data + bytes);

    if (auto* recorder = FrameRecorder::current(); recorder && recorder->recordWrite(mirror, std::move(write)))
    {
        return;
    }

    // Writes since the last frame that used the texture. Past the size of the texture, sending it whole is cheaper.
    const size_t textureBytes = size_t(_width) * _height * bytesPerPixel();
    if (mirror.pendingBytes + bytes > textureBytes)
    {
        mirror.pending.clear();
        mirror.pendingBytes = 0;
        mirror.resend = true;
        return;
    }
    mirror.pendingBytes += bytes;
    mirror.pending.push_back(std::move(write));
}

void Texture2DNau::updateData(uint8_t* data, std::size_t width, std::size_t height, std::size_t level)
{
    writePixels(data, level, 0, 0, width, height);
}

void Texture2DNau::updateCompressedData(uint8_t* data, std::size_t width, std::size_t height, std::size_t dataLen, std::size_t level)
{
    NAU_FAILURE_ALWAYS("Compressed formats are unsupported.");
}

void Texture2DNau::updateSubData(std::size_t xoffset, std::size_t yoffset, std::size_t width, std::size_t height, std::size_t level, uint8_t* data)
{
    writePixels(data, level, xoffset, yoffset, width, height);
}

void Texture2DNau::updateCompressedSubData(std::size_t xoffset, std::size_t yoffset, std::size_t width, std::size_t height, std::size_t dataLen, std::size_t level, uint8_t* data)
{
    NAU_FAILURE_ALWAYS("Compressed formats are unsupported.");
}

void Texture2DNau::apply(int index) const
{
    d3d::settex(index, _textureInfo.texture);
    d3d::set_sampler(STAGE_PS, index, _textureInfo.sampler);
}

void Texture2DNau::generateMipmaps()
{
    if (!_textureInfo.texture)
    {
        return;
    }
    _textureInfo.texture->generateMips();

    std::lock_guard lock{mirrorMutex()};
    auto& mirror = m_mirror;
    // The levels below the first are generated now: their uploads are overwritten.
    mirror.writtenLevels &= 1u;
    mirror.mipsGenerated = true;
    if (mirror.session == 0 || mirror.resend)
    {
        return;
    }
    TextureMirrorWrite write;
    write.generateMips = true;
    if (auto* recorder = FrameRecorder::current(); recorder && recorder->recordWrite(mirror, std::move(write)))
    {
        return;
    }
    mirror.pending.push_back(std::move(write));
}

void Texture2DNau::getBytes(std::size_t x, std::size_t y, std::size_t width, std::size_t height, bool flipImage, std::function<void(const unsigned char*, std::size_t, std::size_t)> callback)
{
    ::TextureInfo info;
    _textureInfo.texture->getinfo(info, 0);

    NAU_ASSERT((info.cflg & TEXFMT_MASK) == TEXFMT_R8G8B8A8);

    const unsigned char* data = new unsigned char[(width - x) * (height - y) * sizeof(math::E3DCOLOR)];
    callback(data, width - x, height - y);
    delete[] data;

    // TODO: using render thread and optimal API.
}

TextureCubeNau::TextureCubeNau(const cocos2d::backend::TextureDescriptor& descriptor) :
    TextureCubemapBackend(descriptor)
{
    updateTextureDescriptor(descriptor);
    NAU_ASSERT(_width == _height);
    _textureType = cocos2d::backend::TextureType::TEXTURE_CUBE;
}

void TextureCubeNau::updateTextureDescriptor(const cocos2d::backend::TextureDescriptor& descriptor)
{
    TextureBackend::updateTextureDescriptor(descriptor);
    _textureInfo.format = cocos_utils::toNauTypes(descriptor.textureFormat);
    _textureInfo.mipmapNum = std::max<uint32_t>(1, descriptor.mipmapNum);

    updateSamplerDescriptor(descriptor.samplerDescriptor);

    if (_textureInfo.texture)
    {
        _textureInfo.texture->destroy();
    }

    _textureInfo.texture = d3d::create_cubetex(_width, cocos_utils::toNauTypes(_textureFormat) | TEXCF_CLEAR_ON_CREATE | TEXCF_DYNAMIC, _textureInfo.mipmapNum);
}

TextureCubeNau::~TextureCubeNau()
{
    if (_textureInfo.texture)
    {
        _textureInfo.texture->destroy();
    }
    _textureInfo.texture = nullptr;
}

void TextureCubeNau::updateSamplerDescriptor(const cocos2d::backend::SamplerDescriptor& sampler)
{
    _textureInfo.applySamplerDescriptor(sampler);
}

void TextureCubeNau::apply(int index) const
{
    d3d::settex(index, _textureInfo.texture);
    d3d::set_sampler(STAGE_PS, index, _textureInfo.sampler);
}

void TextureCubeNau::updateFaceData(cocos2d::backend::TextureCubeFace side, void* data)
{
    auto* pixels = static_cast<uint8_t*>(data);
    eastl::unique_ptr<uint8_t[]> convertedData;
    if (requiresConversion(_textureFormat))
    {
        convertedData = convertData(_textureFormat, pixels, _width, _height);
        pixels = convertedData.get();
    }
    writeTexture(_textureInfo.texture, pixels, int(side), 0, _width, _height, 0, 0);
}

void TextureCubeNau::getBytes(std::size_t x, std::size_t y, std::size_t width, std::size_t height, bool flipImage, std::function<void(const unsigned char*, std::size_t, std::size_t)> callback)
{
    ::TextureInfo info;
    _textureInfo.texture->getinfo(info, 0);

    NAU_ASSERT((info.cflg & TEXFMT_MASK) == TEXFMT_R8G8B8A8);

    const unsigned char* data = new unsigned char[(width - x) * (height - y) * sizeof(math::E3DCOLOR)];
    callback(data, width - x, height - y);
    delete[] data;

    // TODO: using render thread and optimal API.
}

void TextureCubeNau::generateMipmaps()
{
    _textureInfo.texture->generateMips();
}

DAGOR_CC_BACKEND_END
