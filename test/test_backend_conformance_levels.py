import sys
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import backend_conformance as bc

FACTS = {
    "recipe": "llamacpp",
    "definition_id": "halobox",
    "definition_hash": "sha256:definition",
    "execution_id": "sha256:execution",
    "backend_selector": "halobox",
    "backend_option": "llamacpp_backend",
    "device_option": "llamacpp_device",
    "exposes_prometheus_metrics": True,
    "operations": [
        {
            "operation": "chat_completion",
            "delivery": "buffered",
            "provenance": "implemented",
            "model_modes": ["chat"],
        }
    ],
}


class FakeServer:
    def __init__(self):
        self.current = {}
        self.identity = {key: FACTS[key] for key in bc.IDENTITY_FIELDS}
        self.identity["backend"] = "halobox"
        self.loads = []
        self.metrics = 'lemonade_llamacpp_tokens{model_name="m"} 1\n'
        self.capacity = 1
        self.chat_error = None

    def model(self, name):
        return self.current.get(name)

    def health(self):
        return {"max_models": {"llm": self.capacity}}

    def call(self, path, body=None, timeout=20):
        if path == "/v1/load":
            self.loads.append(body)
            name = body["model_name"]
            if len(self.current) == self.capacity:
                self.current.clear()
            self.current[name] = {
                "model_name": name,
                "recipe": "llamacpp",
                "type": "llm",
                "slot_pool": "llm",
                "backend_execution": dict(self.identity),
                "recipe_options": body,
            }
            return {}
        if path == "/v1/unload":
            del self.current[body["model_name"]]
            return {}
        if path == "/v1/chat/completions":
            if self.chat_error:
                raise self.chat_error
            return {"choices": [{"message": {"content": "For navigation."}}]}
        if path == "/metrics":
            return self.metrics
        raise AssertionError(path)


class Conformance(unittest.TestCase):
    def setUp(self):
        self.server = FakeServer()
        self.process = Mock()
        self.process.exists.return_value = True
        self.process.gone.return_value = True
        patcher = patch.object(bc, "observed_process", return_value=self.process)
        patcher.start()
        self.addCleanup(patcher.stop)

    def grade(self, **kwargs):
        return bc.run(self.server, FACTS, "m", **kwargs)["checks"]

    def test_forces_the_catalog_selector_on_every_load(self):
        checks = self.grade(other="o")
        self.assertEqual(
            [checks[name]["status"] for name in bc.CHECKS],
            [bc.PASS, bc.PASS, bc.PASS, bc.NOT_TESTED, bc.PASS],
        )
        self.assertTrue(
            all(r["llamacpp_backend"] == "halobox" for r in self.server.loads)
        )
        self.assertFalse(self.server.current)

    def test_wrong_definition_never_passes_an_active_check(self):
        self.server.identity["definition_hash"] = "stale"
        checks = self.grade(other="o", device="ROCm0", address="0000:64:00.0")
        self.assertTrue(all(check["status"] == bc.FAIL for check in checks.values()))
        self.assertFalse(self.server.current)

    def test_wrong_backend_fails_even_with_the_right_definition(self):
        self.server.identity["backend"] = "cpu"
        checks = self.grade()
        self.assertEqual(checks["lifecycle"]["status"], bc.FAIL)
        self.assertFalse(self.server.current)

    def test_missing_observation_does_not_pass_lifecycle_or_eviction(self):
        self.process.exists.return_value = None
        checks = self.grade(other="o")
        self.assertEqual(checks["lifecycle"]["status"], bc.NOT_TESTED)
        self.assertEqual(checks["eviction"]["status"], bc.NOT_TESTED)
        self.assertEqual(checks["telemetry"]["status"], bc.PASS)

    def test_surviving_engine_fails(self):
        self.process.gone.return_value = False
        checks = self.grade(other="o")
        self.assertEqual(checks["lifecycle"]["status"], bc.FAIL)
        self.assertEqual(checks["eviction"]["status"], bc.FAIL)

    def test_eviction_requires_single_slot_pool(self):
        self.server.capacity = 2
        checks = self.grade(other="o")
        self.assertEqual(checks["eviction"]["status"], bc.NOT_APPLICABLE)

    def test_timeout_still_unloads_the_model(self):
        self.server.chat_error = TimeoutError("chat timed out")
        checks = self.grade(other="o")
        self.assertEqual(checks["inference"]["status"], bc.FAIL)
        self.assertEqual(checks["telemetry"]["status"], bc.PASS)
        self.assertFalse(self.server.current)

    def test_missing_device_observation_leaves_telemetry_independent(self):
        with patch.object(bc, "gpu_devices", return_value=set()):
            checks = self.grade(device="ROCm0", address="0000:64:00.0")
        self.assertEqual(checks["device"]["status"], bc.NOT_TESTED)
        self.assertEqual(checks["telemetry"]["status"], bc.PASS)

    def test_per_process_devices_are_compared_to_physical_pci_address(self):
        with patch.object(bc, "gpu_devices", return_value={"0000:64:00.0"}):
            checks = self.grade(device="ROCm0", address="0000:64:00.0")
        self.assertEqual(checks["device"]["status"], bc.PASS)
        with patch.object(
            bc, "gpu_devices", return_value={"0000:64:00.0", "0000:65:00.0"}
        ):
            checks = self.grade(device="ROCm0", address="0000:64:00.0")
        self.assertEqual(checks["device"]["status"], bc.FAIL)

    def test_metrics_require_an_exact_sample_label(self):
        self.assertTrue(bc.metrics_for('lemonade_llamacpp_t{model_name="m"} 1', "m"))
        self.assertFalse(
            bc.metrics_for('lemonade_llamacpp_t{model_name="user.m"} 1', "m")
        )
        self.assertFalse(
            bc.metrics_for('lemonade_llamacpp_t{old_model_name="m"} 1', "m")
        )
        self.assertFalse(bc.metrics_for('lemonade_model_loaded{model_name="m"} 1', "m"))
