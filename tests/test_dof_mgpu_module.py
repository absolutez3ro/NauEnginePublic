"""Portable source-contract checks for the MGPU DOF integration."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
BRIDGE = ROOT / "engine/core/modules/mgpu/src/bridge/dof_bridge.cpp"
GRAPH = ROOT / "engine/core/modules/graphics/src/render_window/render_graph.cpp"
HEADER = ROOT / "engine/core/modules/graphics/src/render_window/render_window_impl.h"
SHADER = ROOT / "samples/sceneBase/content/shaders/src/dof_pipeline.hlsl"


class DofMgpuModuleTests(unittest.TestCase):
    def test_baseline_shader_and_sample_count(self):
        shader = SHADER.read_text()
        bridge = BRIDGE.read_text()
        graph = GRAPH.read_text()
        header = HEADER.read_text()
        self.assertIn("DOF_PASS_GATHER", shader)
        self.assertIn('parameters.taps = m_depthOfFieldTaps;', graph)
        self.assertIn("m_depthOfFieldTaps = 32.0f", header)
        self.assertIn("clamp((uint)dofTaps, 4u, 64u)", shader)

    def test_bridge_has_full_resolution_inputs_and_three_slot_history(self):
        bridge = BRIDGE.read_text()
        self.assertIn("channels[0].create(primary.Get(), device.Get(), formats[Color], w, h)", bridge)
        self.assertIn("channels[1].create(primary.Get(), device.Get(), formats[Depth], w, h)", bridge)
        self.assertIn("DofFrameHistory::SlotCount", bridge)
        self.assertIn("history.previousSlot()", bridge)
        self.assertIn("outputReadyOnPrimary.Get(), previousValue, true", bridge)

    def test_graph_routes_n_minus_one_into_gather(self):
        graph = GRAPH.read_text()
        self.assertIn("DofHostCommands host", graph)
        self.assertIn("DRV3D_COMMAND_D3D12_COPY_EXTERNAL_BUFFER", graph)
        self.assertIn("DRV3D_COMMAND_D3D12_EXTERNAL_FENCE", graph)
        self.assertIn("m_dofMultiGpuUsed ? multiFilled.get() : colorFilled.get()", graph)
        self.assertIn("m_dofMultiGpuUsed ? multiFiltered.get() : filtered.get()", graph)
        self.assertIn("m_dofMultiGpuWarmingUp", graph)

    def test_focus_sliders_replace_keyboard_presets(self):
        graph = GRAPH.read_text()
        imgui = (ROOT / "engine/core/modules/graphics/src/imgui/imguiImpl.cpp").read_text()
        self.assertIn('ImGui::SliderFloat("Focus distance"', graph)
        self.assertIn('ImGui::SliderFloat("Focus range"', graph)
        self.assertIn("nau::render::drawDofControls();", imgui)
        self.assertNotIn("GetAsyncKeyState(VK_F5)", graph)
        self.assertNotIn("GetAsyncKeyState(VK_F6)", graph)
        self.assertNotIn("GetAsyncKeyState(VK_F7)", graph)

    def test_external_resources_are_retained_until_frame_reuse(self):
        context = (ROOT / "engine/core/modules/render/src/drv3d_DX12/device_context.cpp").read_text()
        frame = (ROOT / "engine/core/modules/render/src/drv3d_DX12/device.cpp").read_text()
        self.assertIn("usedExternalResources.push_back", context)
        self.assertIn('"FrameInfo::beginFrame"', frame)
        self.assertIn("usedExternalResources.clear();", frame)


if __name__ == "__main__":
    unittest.main()
