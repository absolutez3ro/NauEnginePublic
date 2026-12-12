// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#include "./mgpu_toggle.h"

#include <cstdio>

#include "./settings_panel.h"
#include "nau/gui/dag_imgui.h"
#include "nau/input.h"
#include "nau/mgpu/bridge/mgpu_bridge.h"
#include "nau/mgpu/bridge/mgpu_ui_layer.h"

namespace nau::sample
{
    NAU_IMPLEMENT_DYNAMIC_OBJECT(MgpuToggle)

    namespace
    {
        // BulletText does not wrap at the window edge; a bullet with wrapped text does.
        template <typename... Args>
        void bulletText(const char* format, Args... args)
        {
            ImGui::Bullet();
            ImGui::SameLine();
            ImGui::TextWrapped(format, args...);
        }
    }  // namespace

    MgpuToggle::~MgpuToggle()
    {
        SettingsPanel::removeSections(this);
    }

    void MgpuToggle::onComponentActivated()
    {
        SettingsPanel::addSection(this, "UI layer and MGPU", 10, [this](SettingsPanel& panel)
        {
            drawSection(panel);
        }, true);
    }

    void MgpuToggle::onComponentDeactivated()
    {
        SettingsPanel::removeSections(this);
    }

    void MgpuToggle::updateComponent([[maybe_unused]] float dt)
    {
        using namespace nau::input;
        namespace bridge = nau::mgpu::bridge;
        namespace ui_layer = nau::mgpu::ui_layer;

        // Letters typed into a text field (the search of the Settings window) are not shortcuts.
        if (ImGui::GetIO().WantTextInput)
        {
            m_mWasDown = false;
            m_chordUsed = false;
            return;
        }

        // M+U: the UI layer on the second adapter. M alone, on release: the transfer test.
        const bool mDown = isKeyboardButtonHold(0, Key::M) || isKeyboardButtonPressed(0, Key::M);
        if (mDown && isKeyboardButtonPressed(0, Key::U))
        {
            ui_layer::setEnabled(!ui_layer::isEnabled());
            m_chordUsed = true;
        }
        if (!mDown && m_mWasDown)
        {
            if (!m_chordUsed)
            {
                bridge::setEnabled(!bridge::isEnabled());
            }
            m_chordUsed = false;
        }
        m_mWasDown = mDown;
    }

    void MgpuToggle::drawSection(SettingsPanel& panel)
    {
        namespace bridge = nau::mgpu::bridge;
        namespace ui_layer = nau::mgpu::ui_layer;
        const bridge::Status bridgeStatus = bridge::getStatus();
        const ui_layer::Status layer = ui_layer::getStatus();
        const bool mgpu = bridgeStatus.linked;

        const ImVec4 warning(1.0f, 0.6f, 0.2f, 1.0f);
        const ImVec4 heading(0.55f, 0.75f, 1.0f, 1.0f);
        const bool gpu1Selected = mgpu && ui_layer::isEnabled();
        const bool separatePass = imgui_is_ui_layer_enabled();
        const bool blur = imgui_is_ui_blur_enabled();
        const char* gpu1Name = layer.secondaryAdapter[0] != '\0' ? layer.secondaryAdapter : "second GPU";

        // 1. Which GPU draws ImGui (this window and the other ImGui windows).
        if (panel.item("ImGui is drawn by", "gpu0 gpu1 second gpu mgpu imgui M U switch"))
        {
            ImGui::TextColored(heading, "UI rendering device   [M+U]");
            int choice = gpu1Selected ? 1 : 0;
            bool changed = ImGui::RadioButton("GPU0", &choice, 0);
            ImGui::SameLine();
            if (!mgpu)
            {
                ImGui::TextDisabled("GPU1: not in this build (NAU_ENABLE_MGPU off)");
            }
            else
            {
                char label[160];
                std::snprintf(label, sizeof(label), "GPU1 (%s)", gpu1Name);
                changed |= ImGui::RadioButton(label, &choice, 1);
            }
            if (changed && mgpu)
            {
                ui_layer::setEnabled(choice == 1);
            }
            if (gpu1Selected && !layer.drawsImGui)
            {
                if (!layer.attempted)
                {
                    ImGui::TextDisabled("GPU1 is starting, GPU0 draws ImGui meanwhile");
                }
                else if (!layer.ready)
                {
                    ImGui::TextColored(warning, "GPU1 not available, GPU0 draws ImGui:");
                    ImGui::TextWrapped("%s", layer.lastError);
                }
                else
                {
                    ImGui::TextDisabled("Waiting for the first layer of GPU1, GPU0 draws ImGui meanwhile");
                }
            }
            else if (gpu1Selected)
            {
                ImGui::TextDisabled("GPU1 draws ImGui into its texture, the texture is copied to GPU0 and blended");
                ImGui::TextDisabled("over the scene (this blending is always a separate pass)");
            }
        }

        // 2. How GPU0 puts its own UI on the screen: cocos always, ImGui only while GPU0 draws it.
        if (panel.item("GPU0 UI: separate pass or straight into the frame", "F7 separate pass composite layer texture cocos gpu0"))
        {
            ImGui::Separator();
            ImGui::TextColored(heading, "UI drawn by GPU0: how it gets on the screen   [F7]");
            int mode = separatePass ? 1 : 0;
            bool changed = ImGui::RadioButton("Straight into the frame", &mode, 0);
            ImGui::SameLine();
            changed |= ImGui::RadioButton("Separate pass", &mode, 1);
            if (changed)
            {
                imgui_set_ui_layer_enabled(mode == 1);
            }
            ImGui::TextDisabled(separatePass ? "Separate pass: the UI is drawn into a texture, ui_composite blends it over the scene"
                                             : "Straight into the frame: the UI is drawn over the scene, no texture");
            ImGui::Text("Applies to: %s", layer.drawsCocos && layer.drawsImGui ? "local fallback only" : layer.drawsImGui ? "cocos only (ImGui is drawn by GPU1)"
                                                                                                                          : "cocos and ImGui");
            if (separatePass && !imgui_is_ui_layer_available())
            {
                ImGui::TextColored(warning, "ui_composite material not loaded: the UI goes straight into the frame");
            }
        }

        // 3. UI blur: done by the GPU that draws the UI layer; needs a texture to blur.
        if (panel.item("UI blur", "F6 blur ui"))
        {
            ImGui::Separator();
            ImGui::TextColored(heading, "UI blur   [F6]");
            bool enabled = blur;
            if (ImGui::Checkbox("UI blur", &enabled))
            {
                imgui_set_ui_blur_enabled(enabled);
            }
            if (layer.drawsCocos && layer.drawsImGui)
            {
                ImGui::TextDisabled("GPU1 applies F6 to the combined UI layer");
            }
            else if (layer.drawsImGui && separatePass)
            {
                ImGui::TextDisabled(blur ? "Blurred by GPU1 and GPU0: each GPU blurs the part of the UI it draws"
                                         : "Would be done by GPU1 and GPU0, each for the part of the UI it draws");
            }
            else if (layer.drawsImGui)
            {
                if (blur)
                {
                    ImGui::TextColored(warning, "Only the part of the UI drawn by GPU1 is blurred: the part drawn by GPU0 needs the separate pass (F7)");
                }
                else
                {
                    ImGui::TextDisabled("Would be done by GPU1; the part of the UI drawn by GPU0 needs the separate pass (F7)");
                }
            }
            else if (separatePass)
            {
                ImGui::TextDisabled(blur ? "Blurred by GPU0 in the separate pass" : "Would be done by GPU0 in the separate pass");
            }
            else if (blur)
            {
                ImGui::TextColored(warning, "No effect: needs the separate pass (F7) or the UI on GPU1");
            }
            else
            {
                ImGui::TextDisabled("Needs the separate pass (F7) or the UI on GPU1");
            }
        }

        // 4. Summary of the current state.
        if (panel.item("Now", "status now gpu0 gpu1 imgui cocos blur pass"))
        {
            ImGui::Separator();
            ImGui::TextColored(heading, "Now");
            const char* imguiBlur = "";
            if (blur && layer.drawsImGui)
            {
                imguiBlur = ", blurred on GPU1";
            }
            else if (blur && separatePass)
            {
                imguiBlur = ", blurred on GPU0";
            }
            if (layer.drawsImGui)
            {
                bulletText("ImGui: GPU1 (%s), separate pass%s", gpu1Name, imguiBlur);
            }
            else
            {
                bulletText("ImGui: GPU0, %s%s", separatePass ? "separate pass" : "straight into the frame", imguiBlur);
            }
            if (layer.drawsCocos)
                bulletText("cocos: GPU1 (%s)%s", gpu1Name, layer.blurred ? ", blurred on GPU1" : "");
            else
                bulletText("cocos: GPU0, %s%s", separatePass ? "separate pass" : "straight into the frame",
                           blur && separatePass ? ", blurred on GPU0" : "");
            if (gpu1Selected && layer.cocosRejection[0] != '\0')
            {
                ImGui::TextColored(warning, "GPU1 cannot draw cocos of this frame: %s", layer.cocosRejection);
            }
        }

        if (layer.drawsImGui && panel.item("GPU1 layer statistics", "gpu1 latency transfer layers skipped failed"))
        {
            ImGui::TextDisabled("GPU1 layer: %.1f layers/s for %.1f frames/s", layer.layersPerSecond, layer.framesPerSecond);
            ImGui::TextDisabled("latency %.1f ms (copy between GPUs %.1f ms), shown %u frames late", layer.latencyMs,
                                layer.transferMs, layer.layerAgeFrames);
            ImGui::TextDisabled("completed %llu, GPU1 busy (old layer kept) %llu, failed %llu",
                                static_cast<unsigned long long>(layer.completed),
                                static_cast<unsigned long long>(layer.skippedBusy),
                                static_cast<unsigned long long>(layer.failed));
        }

        if (mgpu && panel.item("Transfer test (M)", "switch on off key M mgpu transfer plasma image second gpu test"))
        {
            ImGui::Separator();
            ImGui::TextColored(heading, "Test of the MGPU module: image from GPU1   [M]");
            bool enabled = bridge::isEnabled();
            if (ImGui::Checkbox("Transfer test", &enabled))
            {
                bridge::setEnabled(enabled);
            }
            ImGui::TextDisabled("Not related to the UI: the screen alternates between the scene and an image of GPU1");
            if (bridgeStatus.enabled && !bridgeStatus.ready)
            {
                ImGui::TextColored(warning, "Second GPU not available:");
                ImGui::TextWrapped("%s", bridgeStatus.lastError);
            }
            else if (bridgeStatus.enabled)
            {
                ImGui::Text("Images/s: %.1f, latency %.1f ms, ok / failed: %llu / %llu", bridgeStatus.imagesPerSecond,
                            bridgeStatus.latencyMs, static_cast<unsigned long long>(bridgeStatus.imagesOk),
                            static_cast<unsigned long long>(bridgeStatus.imagesFailed));
            }
        }

        if (panel.item("Keys", "F6 F7 M U blur ui layer shortcuts hotkeys fps"))
        {
            ImGui::Separator();
            ImGui::TextDisabled("M+U - UI on GPU0/GPU1, F7 - separate pass, F6 - blur, M - transfer test");
            ImGui::TextDisabled("Keys work while the game window is active. Update loop FPS: %.0f", ImGui::GetIO().Framerate);
        }
    }
}  // namespace nau::sample
