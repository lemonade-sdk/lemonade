"""Exercise Windows ROCm PCI custom-argument conflicts against an isolated server.

Set LEMONADE_TEST_BASE, LEMONADE_TEST_MODEL and LEMONADE_TEST_PCI. The model
must already be available locally. The server and its configuration must be
isolated because this test saves model options. LEMONADE_API_KEY is optional.
"""

import json
import os
import sys
import unittest
from urllib.error import HTTPError
from urllib.parse import quote
from urllib.request import Request, urlopen


class WindowsRocmPciConflictTest(unittest.TestCase):
    def request(self, path, body):
        base = os.environ["LEMONADE_TEST_BASE"].rstrip("/")
        headers = {"Content-Type": "application/json"}
        if os.environ.get("LEMONADE_API_KEY"):
            headers["Authorization"] = "Bearer " + os.environ["LEMONADE_API_KEY"]
        request = Request(base + path, data=json.dumps(body).encode(), headers=headers)
        try:
            with urlopen(request, timeout=120) as response:
                return response.status, response.read().decode()
        except HTTPError as error:
            return error.code, error.read().decode()

    def test_saved_pci_rejects_custom_device_flags_on_load(self):
        model = os.environ["LEMONADE_TEST_MODEL"]
        pci = os.environ["LEMONADE_TEST_PCI"]
        for flag in ("--device", "-dev"):
            with self.subTest(flag=flag):
                status, _ = self.request(
                    "/models/" + quote(model, safe="") + "/options",
                    {
                        "llamacpp_backend": "rocm",
                        "llamacpp_device": pci,
                        "ctx_size": 2048,
                        "llamacpp_args": flag + " ROCm999",
                    },
                )
                self.assertLess(status, 300, "saving test options failed")
                status, body = self.request("/load", {"model_name": model})
                self.assertGreaterEqual(
                    status, 400, "conflicting device flag was accepted"
                )
                self.assertIn("Argument '" + flag + "' is managed by Lemonade", body)
                print(
                    "{}: load rejected conflicting custom flag (HTTP {})".format(
                        flag, status
                    )
                )


if __name__ == "__main__":
    if sys.platform != "win32":
        sys.exit("This integration test requires Windows ROCm.")
    unittest.main()
