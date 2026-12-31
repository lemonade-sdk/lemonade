import subprocess
import unittest
from unittest.mock import patch

from test.test_backend_conformance_levels import bc


class Observations(unittest.TestCase):
    def test_pci_address_normalization(self):
        self.assertEqual(bc.pci("00000000:0F:1b.1"), "0000:0f:1b.1")
        self.assertIsNone(bc.pci("GPU0"))

    def test_drm_usage_requires_attributed_activity(self):
        dev = "drm-pdev:\t0000:c2:00.0\n"
        self.assertEqual(
            bc.drm_devices(dev + "drm-resident-vram:\t1024 KiB"), {"0000:c2:00.0"}
        )
        self.assertEqual(
            bc.drm_devices(dev + "drm-engine-gfx:\t50 ns"), {"0000:c2:00.0"}
        )
        self.assertEqual(bc.drm_devices(dev + "drm-engine-gfx:\t0 ns"), set())
        self.assertEqual(bc.drm_devices("drm-engine-gfx:\t50 ns"), set())
        self.assertEqual(bc.drm_devices(dev + "drm-engine-capacity-gfx:\t2"), set())

    def test_reused_pid_does_not_identify_the_original_process(self):
        with patch.object(bc, "process_start", return_value="later"):
            self.assertTrue(bc.Process(pid=100, start="earlier").gone())

    def test_container_status_uses_runtime_not_client_pid(self):
        container = bc.Process(runtime="podman", container="lemonade-a")
        with patch.object(
            bc, "command", return_value=subprocess.CompletedProcess([], 125)
        ) as command:
            self.assertIsNone(container.exists())
            command.assert_called_with(
                ["podman", "container", "exists", "--", "lemonade-a"]
            )
        with patch.object(
            bc, "command", return_value=subprocess.CompletedProcess([], 1)
        ):
            self.assertTrue(container.gone())

    def test_unavailable_proc_never_passes(self):
        with patch.object(bc, "process_start", return_value=None):
            self.assertIsNone(bc.Process(pid=100).exists())

    def test_nvidia_uses_only_positive_memory_for_the_observed_pid(self):
        apps = subprocess.CompletedProcess(
            [], 0, "100, GPU-a, 42\n100, GPU-b, 0\n200, GPU-b, 49\n"
        )
        inventory = subprocess.CompletedProcess(
            [], 0, "GPU-a, 00000000:1b:00.0\nGPU-b, 00000000:2b:00.0\n"
        )
        with (
            patch.object(bc, "process_start", return_value="original"),
            patch.object(bc.Path, "iterdir", return_value=iter(())),
            patch.object(bc, "command", side_effect=[apps, inventory]),
        ):
            devices = bc.gpu_devices(bc.Process(pid=100, start="original"))
        self.assertEqual(devices, {"0000:1b:00.0"})
