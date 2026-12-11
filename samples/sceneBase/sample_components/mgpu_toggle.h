// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#pragma once
#include "nau/scene/components/component.h"
#include "nau/scene/components/component_life_cycle.h"

namespace nau::sample
{
    class SettingsPanel;

    /**
     * @brief Switches of the UI layer and of the Mgpu paths: the "UI layer and MGPU" section of the Settings window.
     *
     * M (pressed and released alone) switches the transfer test of nau::mgpu::bridge: the screen alternates between
     * the scene and the image drawn by the secondary adapter. M+U switches the UI layer drawn by the secondary adapter
     * (nau::mgpu::ui_layer). The section has these switches and F7 / F6 (dag_imgui.h) as check boxes and shows where the
     * UI is drawn. Shortcuts are ignored while an ImGui text field takes the keyboard.
     */
    class MgpuToggle final : public scene::Component,
                             public scene::IComponentUpdate,
                             public scene::IComponentEvents
    {
    public:
        NAU_OBJECT(MgpuToggle, scene::Component, scene::IComponentUpdate, scene::IComponentEvents)
        NAU_DECLARE_DYNAMIC_OBJECT

        ~MgpuToggle() override;

    private:
        void updateComponent(float dt) override;
        void onComponentActivated() override;
        void onComponentDeactivated() override;

        void drawSection(SettingsPanel& panel);

        bool m_mWasDown = false;
        bool m_chordUsed = false; // M was held together with another key: its release does not switch the transfer test
    };
}  // namespace nau::sample
