"""Source-level checks for reviewed Tuya startup and OTA regressions."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]


class TuyaReviewRegressionsTest(unittest.TestCase):
    def test_absent_nvs_namespace_is_not_misreported_as_corruption(self):
        settings = (ROOT / "main/settings.cc").read_text()
        constructor = settings[settings.index("Settings::Settings("):settings.index("Settings::~Settings()")]
        reader = settings[settings.index("esp_err_t Settings::GetStringStatus"):settings.index("void Settings::SetString")]
        self.assertIn("open_status_ = nvs_open(", constructor)
        self.assertIn("return open_status_", reader)

    def test_temporary_ota_client_does_not_take_over_mqtt_connection(self):
        ota = (ROOT / "main/ota.cc").read_text()
        flow = ota[ota.index("bool Ota::CheckTuyaVersion"):ota.index("// Check for upgrade", ota.index("bool Ota::CheckTuyaVersion"))]
        self.assertIn("cfg.mqtt_disable_auto_connect = true", flow)
        self.assertLess(flow.index("cfg.mqtt_disable_auto_connect = true"), flow.index("iot_client_init(&cfg)"))


if __name__ == "__main__":
    unittest.main()
