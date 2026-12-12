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


#pragma once

#include <vector>

#include "base/CCEventListenerCustom.h"
#include "nau/3d/dag_drv3d.h"
#include "nau/3d/ui_draw_frame.h"
#include "renderer/backend/Buffer.h"
DAGOR_CC_BACKEND_BEGIN

/**
 * Store vertex and index data.
 */
class BufferNau : public cocos2d::backend::Buffer
{
public:
    /**
     * @param size Specifies the size in bytes of the buffer object's new data store.
     * @param type Specifies the target buffer object. The symbolic constant must be BufferType::VERTEX or BufferType::INDEX.
     * @param usage Specifies the expected usage pattern of the data store. The symbolic constant must be BufferUsage::STATIC, BufferUsage::DYNAMIC.
     */
    BufferNau(std::size_t size, cocos2d::backend::BufferType type, cocos2d::backend::BufferUsage usage);
    ~BufferNau();

    /**
     * @brief Update buffer data
     * @param data Specifies a pointer to data that will be copied into the data store for initialization.
     * @param size Specifies the size in bytes of the data store region being replaced.
     * @see `updateSubData(void* data, unsigned int offset, unsigned int size)`
     */
    virtual void updateData(void* data, std::size_t size) override;

    /**
     * @brief Update buffer sub-region data
     * @param data Specifies a pointer to the new data that will be copied into the data store.
     * @param offset Specifies the offset into the buffer object's data store where data replacement will begin, measured in bytes.
     * @param size Specifies the size in bytes of the data store region being replaced.
     * @see `updateData(void* data, unsigned int size)`
     */
    virtual void updateSubData(void* data, std::size_t offset, std::size_t size) override;

    /**
     * Static buffer data will automatically stored when it comes to foreground.
     * This interface is used to indicate whether external data needs to be used to update the buffer(false) instead of using the default stored data(true).
     * @param needDefaultStoredData Specifies whether to use the default stored data.
     */
    virtual void usingDefaultStoredData(bool needDefaultStoredData) override;

    /**
     * Get buffer object.
     * @return Buffer object.
     */
    /// The buffer of GPU0. Writes made while a frame was recorded for GPU1 (capture_nau.h) reach it here, the first
    /// time GPU0 draws from the buffer again.
    Sbuffer* getHandler();

    /// The contents as cocos last wrote them, up to the end of the last write. The UI layer of GPU1 replays draws from
    /// them; they are kept for every buffer: Nau's dynamic buffers are write-only upload memory and cannot be read back.
    const nau::ui::DrawBytes& contents() const
    {
        return m_contents;
    }
    /// Changes with every write.
    uint64_t version() const
    {
        return m_version;
    }

    // FrameRecorder: where this version of the contents is in the frame being recorded.
    uint64_t recordedFrame = 0;
    uint64_t recordedVersion = 0;
    nau::ui::DrawData recordedData;

private:
    void write(const void* data, std::size_t offset, std::size_t size);

    nau::ui::DrawBytes m_contents;
    uint64_t m_version = 0;
    bool m_pendingUpload = false;

#if CC_ENABLE_CACHE_TEXTURE_DATA
    void reloadBuffer();
    void fillBuffer(void* data, std::size_t offset, std::size_t size);

    bool _bufferAlreadyFilled = false;
    EventListenerCustom* _backToForegroundListener = nullptr;
#endif

    Sbuffer* _buffer = nullptr;
};

DAGOR_CC_BACKEND_END
