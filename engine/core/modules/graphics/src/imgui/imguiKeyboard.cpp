// Copyright 2024 N-GINN LLC. All rights reserved.
// Use of this source code is governed by a BSD-3 Clause license that can be found in the LICENSE file.

#include "imguiKeyboard.h"

#include <imgui.h>

#include <atomic>
#include <bitset>
#include <mutex>
#include <vector>

#if defined(_WIN32)

namespace
{
    struct KeyboardEvent
    {
        enum class Kind
        {
            KeyDown,
            KeyUp,
            Character,
            Wheel
        };
        Kind kind;
        unsigned value = 0; // virtual key or UTF-16 code unit
        float wheel = 0.0f;
    };

    std::mutex s_mutex;
    std::vector<KeyboardEvent> s_events;

    // ImGui's mouse cursor of the last frame (ImGuiMouseCursor_*), set on the thread of the window.
    std::atomic<int> s_mouseCursor{ImGuiMouseCursor_Arrow};

    LPCTSTR toWin32Cursor(int cursor)
    {
        switch (cursor)
        {
            case ImGuiMouseCursor_TextInput: return IDC_IBEAM;
            case ImGuiMouseCursor_ResizeAll: return IDC_SIZEALL;
            case ImGuiMouseCursor_ResizeEW: return IDC_SIZEWE;
            case ImGuiMouseCursor_ResizeNS: return IDC_SIZENS;
            case ImGuiMouseCursor_ResizeNESW: return IDC_SIZENESW;
            case ImGuiMouseCursor_ResizeNWSE: return IDC_SIZENWSE;
            case ImGuiMouseCursor_Hand: return IDC_HAND;
            case ImGuiMouseCursor_NotAllowed: return IDC_NO;
            default: return nullptr;
        }
    }

    void push(const KeyboardEvent& event)
    {
        std::lock_guard lock(s_mutex);
        // ImGui may be off (no frames): do not let the queue grow without bound.
        if (s_events.size() < 256)
        {
            s_events.push_back(event);
        }
    }

    bool isOwnWindowActive()
    {
        DWORD processId = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &processId);
        return processId == GetCurrentProcessId();
    }
}  // namespace

namespace nau
{
    IWindowsApplicationMessageHandler::PreDispatchMsgResult ImGuiKeyboardMsgHandler::preDispatchMsg([[maybe_unused]] MSG& msg)
    {
        return PreDispatchMsgResult::Normal;
    }

    void ImGuiKeyboardMsgHandler::postDispatchMsg(const MSG& msg)
    {
        switch (msg.message)
        {
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYUP:
            {
                const unsigned key = static_cast<unsigned>(msg.wParam) & 0xFF;
                const bool down = msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN;
                push({down ? KeyboardEvent::Kind::KeyDown : KeyboardEvent::Kind::KeyUp, key});
                break;
            }
            case WM_CHAR:
            {
                // The message loop takes messages with PeekMessageA: the character is in the ANSI code page.
                const char ansi = static_cast<char>(msg.wParam & 0xFF);
                wchar_t wide = 0;
                if (MultiByteToWideChar(CP_ACP, 0, &ansi, 1, &wide, 1) == 1 && wide >= 0x20 && wide != 0x7F)
                {
                    push({KeyboardEvent::Kind::Character, static_cast<unsigned>(wide)});
                }
                break;
            }
            case WM_MOUSEMOVE:
                // The window class sets the arrow on every move (WM_SETCURSOR); ImGui's shape replaces it until the next
                // move. Needed for resizing windows from their edges.
                if (const LPCTSTR cursor = toWin32Cursor(s_mouseCursor.load()))
                {
                    SetCursor(LoadCursor(nullptr, cursor));
                }
                break;
            case WM_MOUSEWHEEL:
                push({KeyboardEvent::Kind::Wheel, 0, static_cast<float>(GET_WHEEL_DELTA_WPARAM(msg.wParam)) / WHEEL_DELTA});
                break;
            default:
                break;
        }
    }
}  // namespace nau

void imgui_flush_keyboard_events(ImGuiIO& io)
{
    static bool keyMapSet = false;
    if (!keyMapSet)
    {
        keyMapSet = true;
        io.KeyMap[ImGuiKey_Tab] = VK_TAB;
        io.KeyMap[ImGuiKey_LeftArrow] = VK_LEFT;
        io.KeyMap[ImGuiKey_RightArrow] = VK_RIGHT;
        io.KeyMap[ImGuiKey_UpArrow] = VK_UP;
        io.KeyMap[ImGuiKey_DownArrow] = VK_DOWN;
        io.KeyMap[ImGuiKey_PageUp] = VK_PRIOR;
        io.KeyMap[ImGuiKey_PageDown] = VK_NEXT;
        io.KeyMap[ImGuiKey_Home] = VK_HOME;
        io.KeyMap[ImGuiKey_End] = VK_END;
        io.KeyMap[ImGuiKey_Insert] = VK_INSERT;
        io.KeyMap[ImGuiKey_Delete] = VK_DELETE;
        io.KeyMap[ImGuiKey_Backspace] = VK_BACK;
        io.KeyMap[ImGuiKey_Space] = VK_SPACE;
        io.KeyMap[ImGuiKey_Enter] = VK_RETURN;
        io.KeyMap[ImGuiKey_Escape] = VK_ESCAPE;
        io.KeyMap[ImGuiKey_KeyPadEnter] = VK_RETURN;
        io.KeyMap[ImGuiKey_A] = 'A';
        io.KeyMap[ImGuiKey_C] = 'C';
        io.KeyMap[ImGuiKey_V] = 'V';
        io.KeyMap[ImGuiKey_X] = 'X';
        io.KeyMap[ImGuiKey_Y] = 'Y';
        io.KeyMap[ImGuiKey_Z] = 'Z';
        // Keyboard navigation would take Space and the arrows from the game (Space toggles the focused check box).
        // ImGui gets the keys for its text fields only.
        io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
        // Windows resize from any edge, not only from the small grip in the corner. ImGui allows that only when the
        // backend shows its mouse cursors (postDispatchMsg).
        io.BackendFlags |= ImGuiBackendFlags_HasMouseCursors;
        io.ConfigWindowsResizeFromEdges = true;
    }
    s_mouseCursor = ImGui::GetMouseCursor();

    std::vector<KeyboardEvent> events;
    {
        std::lock_guard lock(s_mutex);
        events.swap(s_events);
    }

    // A key released before ImGui saw it pressed would be lost (1.82 has no event queue): its release waits a frame.
    static std::vector<unsigned> pendingRelease;
    for (const unsigned key : pendingRelease)
    {
        io.KeysDown[key] = false;
    }
    pendingRelease.clear();

    std::bitset<256> pressedThisFrame;
    for (const KeyboardEvent& event : events)
    {
        switch (event.kind)
        {
            case KeyboardEvent::Kind::KeyDown:
                io.KeysDown[event.value] = true;
                pressedThisFrame.set(event.value);
                break;
            case KeyboardEvent::Kind::KeyUp:
                if (pressedThisFrame.test(event.value))
                {
                    pendingRelease.push_back(event.value);
                }
                else
                {
                    io.KeysDown[event.value] = false;
                }
                break;
            case KeyboardEvent::Kind::Character:
                io.AddInputCharacterUTF16(static_cast<ImWchar16>(event.value));
                break;
            case KeyboardEvent::Kind::Wheel:
                io.MouseWheel += event.wheel;
                break;
        }
    }

    // A key released while another window was active never sends its key-up here.
    if (!isOwnWindowActive())
    {
        for (bool& down : io.KeysDown)
        {
            down = false;
        }
        pendingRelease.clear();
    }

    io.KeyCtrl = io.KeysDown[VK_CONTROL];
    io.KeyShift = io.KeysDown[VK_SHIFT];
    io.KeyAlt = io.KeysDown[VK_MENU];
}

#else

void imgui_flush_keyboard_events(ImGuiIO&)
{
}

#endif
