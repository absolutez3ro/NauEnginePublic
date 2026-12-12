#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace nau::ui
{
    // Owned CPU inputs for replay of a Cocos 2D triangle batch on another device.
    struct DrawTexture
    {
        unsigned width{}, height{};
        uint64_t revision{};
        std::vector<uint8_t> rgba;
    };
    using DrawBytes = std::vector<uint8_t>;
    struct DrawBatch
    {
        std::shared_ptr<const DrawBytes> vs, ps;
        std::shared_ptr<const DrawTexture> texture;
        DrawBytes vertices, indices, uniforms;
        unsigned stride{}, count{};
        // POSITION, COLOR, TEXCOORD: negative offset means absent.
        std::array<int, 3> offsets{-1, -1, -1};
        unsigned positionFloats{};
        bool blend{}, premultiplied{}, strip{};
        std::array<int, 4> viewport{}, scissor{};
    };
    struct DrawFrame
    {
        bool supported = true;
        const char* rejection = nullptr;
        std::vector<DrawBatch> batches;
    };
}  // namespace nau::ui
