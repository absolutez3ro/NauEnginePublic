// ambient_occlusion.h
//
// Copyright 2026 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#pragma once

#include "graphics_assets/material_asset.h"
#include "nau/render/render_window.h"
#include "ssao_transfer.h"

namespace nau::render
{
    /** @brief Half-resolution SSAO for the main camera. */
    class AmbientOcclusion final : public DeviceResetEventHandler
    {
    public:
        AmbientOcclusion() = default;
        AmbientOcclusion(const AmbientOcclusion&) = delete;
        AmbientOcclusion(AmbientOcclusion&&) = delete;
        AmbientOcclusion& operator=(const AmbientOcclusion&) = delete;
        AmbientOcclusion& operator=(AmbientOcclusion&&) = delete;
        ~AmbientOcclusion() override;

        static bool isRequested();
        static AmbientOcclusionMode getInitialMode();
        async::Task<> loadAssets();
        void prepare(const math::Matrix4& projection, BaseTexture& depth, AmbientOcclusionMode mode);
        bool resolve();
        void drawDebug(BaseTexture& target);
        bool isDebugView() const;
        void invalidate();
        void configureResolveSampler(MaterialAssetView& material) const;
        void bindResolveInputs(BaseTexture& fallbackAo, BaseTexture& fallbackDepth) const;

    private:
        void preRecovery() override;
        void recovery() override;
        bool prepareTargets(BaseTexture& depth);
        void releaseTargets();
        void draw(BaseTexture& target, MaterialAssetView& material, const char* pipeline, BaseTexture& depth, BaseTexture* source = nullptr);

#if defined(NAU_ENABLE_MGPU)
        void disableTransfer(const char* reason);
        ShaderAssetView::Ptr m_computeShader;
        eastl::unique_ptr<ISsaoTransfer> m_transfer;
        bool m_transferFailed = false;
#endif
        bool m_registered = false;
        bool m_recovering = false;
        MaterialAssetView::Ptr m_rawMaterial;
        MaterialAssetView::Ptr m_postMaterial;
        d3d::SamplerHandle m_linearClamp = {};
        BaseTexture* m_fullDepth = nullptr;
        BaseTexture* m_halfDepth = nullptr;
        BaseTexture* m_result = nullptr;
        BaseTexture* m_blurredResult = nullptr;
        math::Matrix4 m_projection;
        math::Matrix4 m_inverseProjection;
        uint32_t m_width = 0;
        uint32_t m_height = 0;
        AmbientOcclusionMode m_mode = AmbientOcclusionMode::off;
        bool m_valid = false;
    };
}  // namespace nau::render
