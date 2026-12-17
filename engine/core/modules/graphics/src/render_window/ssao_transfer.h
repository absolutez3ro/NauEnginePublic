// Copyright 2026 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#pragma once

#if defined(NAU_ENABLE_MGPU)

#include "graphics_assets/shader_asset.h"

namespace nau::render
{
    /** @brief Runs SSAO on the secondary adapter. Only the render thread accesses the channel. */
    class SsaoTransfer
    {
    public:
        virtual ~SsaoTransfer() = default;
        static Result<eastl::unique_ptr<SsaoTransfer>> create(uint32_t width, uint32_t height, const Shader& shader);

        /** @brief Queue depth for transfer and dispatch the most recent completed input. */
        virtual Result<> submit(BaseTexture& depth, const math::Matrix4& projection, const math::Matrix4& inverseProjection) = 0;

        /** @brief Copy the latest available AO into the renderer's texture, or request local rendering. */
        virtual Result<bool> receive(BaseTexture& target) = 0;
    };
}  // namespace nau::render

#endif
