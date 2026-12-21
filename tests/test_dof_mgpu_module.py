from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]


class DofMgpuModuleTests(unittest.TestCase):
    def test_baseline_shader_keeps_full_tap_count(self):
        shader = (ROOT / "samples/sceneBase/content/shaders/src/dof_pipeline.hlsl").read_text()
        graph = (ROOT / "engine/core/modules/graphics/src/render_window/render_graph.cpp").read_text()
        header = (ROOT / "engine/core/modules/graphics/src/render_window/render_window_impl.h").read_text()
        self.assertIn("DOF_PASS_GATHER", shader)
        self.assertIn("parameters.taps = m_depthOfFieldTaps;", graph)
        self.assertIn("m_depthOfFieldTaps = 32.0f", header)
        self.assertIn("clamp((uint)dofTaps, 4u, 64u)", shader)

    def test_bridge_uses_full_resolution_inputs_and_three_history_slots(self):
        bridge = (ROOT / "engine/core/modules/mgpu/src/bridge/dof_bridge.cpp").read_text()
        self.assertIn("channels[0].create(primary.Get(), device, formats[Color], w, h)", bridge)
        self.assertIn("channels[1].create(primary.Get(), device, formats[Depth], w, h)", bridge)
        self.assertIn("DofFrameHistory::SlotCount", bridge)
        self.assertIn("history.previousSlot()", bridge)
        self.assertIn("outputReadyOnPrimary.Get(), previousValue, true", bridge)

    def test_gather_consumes_previous_gpu_results(self):
        graph = (ROOT / "engine/core/modules/graphics/src/render_window/render_graph.cpp").read_text()
        self.assertIn("DofHostCommands host", graph)
        self.assertIn("m_dofMultiGpuUsed ? multiFilled.get() : colorFilled.get()", graph)
        self.assertIn("m_dofMultiGpuUsed ? multiFiltered.get() : filtered.get()", graph)
        self.assertIn("m_dofMultiGpuWarmingUp", graph)

    def test_external_resources_live_until_frame_completion(self):
        context = (ROOT / "engine/core/modules/render/src/drv3d_DX12/device_context.cpp").read_text()
        frame = (ROOT / "engine/core/modules/render/src/drv3d_DX12/device.cpp").read_text()
        self.assertIn("usedExternalResources.push_back", context)
        self.assertIn('"FrameInfo::beginFrame"', frame)
        self.assertIn("usedExternalResources.clear();", frame)

    def test_new_transfer_bridge_files_are_preserved(self):
        bridge = ROOT / "engine/core/modules/mgpu/include/nau/mgpu/bridge/mgpu_bridge.h"
        sample = ROOT / "samples/sceneBase/sample_components/mgpu_toggle.cpp"
        self.assertTrue(bridge.exists())
        self.assertTrue(sample.exists())
        self.assertIn("class TransferBridge", bridge.read_text())
        self.assertIn("createRenderStage", sample.read_text())


if __name__ == "__main__":
    unittest.main()
