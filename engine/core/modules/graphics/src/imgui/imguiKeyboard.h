// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#pragma once

struct ImGuiIO;

#if defined(_WIN32)
    #include "nau/platform/windows/app/window_message_handler.h"
    #include "nau/rtti/rtti_impl.h"

namespace nau
{
    /**
     * @brief Keyboard of Dear ImGui: characters (WM_CHAR), the keys of text editing and the mouse wheel.
     *
     * The gainput listener of ImGui (imguiInputHandler.cpp) handles only the mouse, so text fields (the search of the
     * Settings window, Ctrl+click on a slider) did not get any input. The messages come on the thread of the window;
     * they are queued here and handed to ImGui by imgui_flush_keyboard_events() before ImGui::NewFrame().
     */
    class ImGuiKeyboardMsgHandler final : public IWindowsApplicationMessageHandler,
                                          public IRttiObject
    {
        NAU_RTTI_CLASS(ImGuiKeyboardMsgHandler, IWindowsApplicationMessageHandler, IRttiObject)

    private:
        PreDispatchMsgResult preDispatchMsg(MSG& msg) override;
        void postDispatchMsg(const MSG& msg) override;
    };
}  // namespace nau
#endif

// Called by imgui_update() under the ImGui mutex, before ImGui::NewFrame().
void imgui_flush_keyboard_events(ImGuiIO& io);
