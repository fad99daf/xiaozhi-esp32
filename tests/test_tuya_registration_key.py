"""Source-level regression checks for Tuya BLE registration-key migration.

ESP-IDF's NVS and FreeRTOS are not available in the Python host runner, so
these checks pin the firmware wiring and failure branches around the SDK API.
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]


def source(path):
    return (ROOT / path).read_text()


def method(text, signature, next_signature):
    start = text.index(signature)
    return text[start:text.index(next_signature, start)]


class TestTuyaRegistrationKey(unittest.TestCase):
    def test_bound_wifi_timeout_keeps_station_and_saved_ssids(self):
        board = source("main/boards/common/wifi_board.cc")
        timeout = method(board, "void WifiBoard::OnWifiConnectTimeout", "void WifiBoard::OnTuyaReprovisionTimeout")
        self.assertIn('GetStringStatus("devid"', timeout)
        self.assertIn("credential_status != ESP_ERR_NVS_NOT_FOUND", timeout)
        bound = timeout[timeout.index("credential_status != ESP_ERR_NVS_NOT_FOUND"):
                        timeout.index("SsidManager::GetInstance().Clear()")]
        self.assertIn("return;", bound)
        self.assertNotIn("StopStation()", bound)
        self.assertNotIn("EnterWifiConfigMode", bound)
        self.assertIn("SsidManager::GetInstance().Clear()", timeout)

    def test_wifi_timeout_resumes_only_explicit_pending_manual_reprovision(self):
        board = source("main/boards/common/wifi_board.cc")
        timeout = method(board, "void WifiBoard::OnWifiConnectTimeout", "void WifiBoard::OnTuyaReprovisionTimeout")
        self.assertIn("kTuyaReprovisionPendingKey", timeout)
        self.assertIn("Application::GetInstance().Schedule", timeout)
        self.assertIn("ResumePendingTuyaReprovisioning()", timeout)
        self.assertLess(timeout.index("kTuyaReprovisionPendingKey"),
                        timeout.index("ResumePendingTuyaReprovisioning()"))
        manual = method(board, "void WifiBoard::EnterWifiConfigMode()", "bool WifiBoard::ResumePendingTuyaReprovisioning()")
        self.assertLess(manual.index("SetBool(kTuyaReprovisionPendingKey, true)"),
                        manual.index("UnbindTuyaForWifiReprovisioning()"))

    def test_protocol_lifecycle_is_serialized_away_from_schedule_mutex(self):
        header = source("main/application.h")
        app = source("main/application.cc")
        self.assertIn("std::mutex protocol_lifecycle_mutex_;", header)
        init = method(app, "bool Application::InitializeProtocol()", "void Application::ShowActivationCode")
        unbind = method(app, "bool Application::UnbindTuyaForWifiReprovisioning()", "void Application::ResetProtocol()")
        reset = app[app.index("void Application::ResetProtocol()"):]
        reboot = method(app, "void Application::Reboot()", "bool Application::UpgradeFirmware")
        lock = "std::lock_guard<std::mutex> lifecycle_lock(protocol_lifecycle_mutex_);"
        self.assertIn("Schedule([this, candidate = holder, completion, started]", init)
        self.assertLess(init.index("candidate->Start()"), init.index("Schedule([this, candidate = holder, completion, started]"))
        publish = init[init.index("Schedule([this, candidate = holder, completion, started]"):]
        self.assertLess(publish.index(lock), publish.index("protocol_ ="))
        self.assertNotIn("protocol_ =", init[:init.index("candidate->Start()")])
        self.assertIn('GetStringStatus("devid"', publish)
        self.assertLess(unbind.index(lock), unbind.index("if (!protocol_)"))
        self.assertIn("Schedule([this, completion]", unbind)
        self.assertLess(unbind.index("Schedule([this, completion]"), unbind.index("xSemaphoreTake"))
        self.assertLess(reset.index(lock), reset.index("protocol_.reset()"))
        self.assertLess(reboot.index(lock), reboot.index("protocol_.reset()"))
        self.assertNotIn("lifecycle_lock(mutex_)", app)

    def test_failed_start_keeps_candidate_for_explicit_unbind_without_reset_pump(self):
        app = source("main/application.cc")
        init = method(app, "bool Application::InitializeProtocol()", "void Application::ShowActivationCode")
        self.assertIn("bool started = candidate->Start();", init)
        self.assertLess(init.index("bool started = candidate->Start();"), init.index("protocol_ = std::move"))
        self.assertIn("protocol_ = std::move(*candidate);", init)
        self.assertIn("Schedule([this, candidate = holder, completion, started]", init)
        publish = init[init.index("Schedule([this, candidate = holder, completion, started]"):]
        self.assertNotIn("protocol_.reset()", publish)
        self.assertIn("if (started && !reprov_pending)", init)
        self.assertLess(init.index("if (started && !reprov_pending)"), init.index("StartBackgroundServices()"))
        self.assertNotIn("if (!candidate->Start()) return false;", init)
        protocol = source("main/protocols/tuya_protocol.cc")
        start = method(protocol, "bool TuyaProtocol::Start()", "bool TuyaProtocol::OpenAudioChannel()")
        self.assertNotIn("StartMqttPump()", start)
        self.assertIn("return StartMqttPump();", protocol)

    def test_long_press_during_start_is_deferred_without_consuming_attempt(self):
        app = source("main/application.cc")
        header = source("main/application.h")
        board = source("main/boards/common/wifi_board.cc")
        init = method(app, "bool Application::InitializeProtocol()", "void Application::ShowActivationCode")
        manual = method(board, "void WifiBoard::EnterWifiConfigMode()", "bool WifiBoard::ResumePendingTuyaReprovisioning()")
        self.assertIn("protocol_start_in_progress_", header)
        self.assertIn("manual_unbind_reserved_", header)
        self.assertIn("DeferTuyaReprovisioningIfStarting()", header)
        self.assertIn("DeferTuyaReprovisioningIfStarting()", manual)
        self.assertLess(manual.index("DeferTuyaReprovisioningIfStarting()"),
                        manual.index("SetInt(kTuyaReprovisionAttemptKey, attempt)"))
        self.assertRegex(manual, r"if \(app\.DeferTuyaReprovisioningIfStarting\(\)\)[\s\S]*?reprovisioning_ = false;[\s\S]*?return;")
        defer = method(app, "bool Application::DeferTuyaReprovisioningIfStarting()", "bool Application::UnbindTuyaForWifiReprovisioning()")
        self.assertIn("protocol_lifecycle_mutex_", defer)
        self.assertIn('SetBool("reprov_pending", true)', defer)
        self.assertIn("manual_unbind_reserved_ = true", defer)
        self.assertIn("manual_unbind_reserved_", init)
        self.assertIn("protocol_start_in_progress_ = false", init)
        self.assertIn('reprov_pending = tuya_settings.GetBool("reprov_pending")', init)
        self.assertIn("if (started && !reprov_pending)", init)

    def test_stale_audio_is_not_sent_through_failed_candidate(self):
        app = source("main/application.cc")
        run = method(app, "void Application::Run()", "void Application::HandleNetworkConnectedEvent()")
        send = run[run.index("if (bits & MAIN_EVENT_SEND_AUDIO)"):run.index("if (bits & MAIN_EVENT_WAKE_WORD_DETECTED)")]
        self.assertIn("kDeviceStateActivating", send)
        self.assertIn("FlushAudioQueues()", send)

    def test_failed_unbind_only_restarts_previously_running_reset_pump(self):
        protocol = source("main/protocols/tuya_protocol.cc")
        unbind = method(protocol, "bool TuyaProtocol::UnbindForWifiReprovisioning()", "bool TuyaProtocol::FetchToken()")
        self.assertIn("mqtt_pump_running_.load()", unbind)
        self.assertRegex(unbind, r"if \(restart_pump && !StartMqttPump\(\)\)")

    def test_activation_task_creation_failure_clears_starting_flag(self):
        app = source("main/application.cc")
        network = method(app, "void Application::HandleNetworkConnectedEvent()", "void Application::HandleNetworkDisconnectedEvent()")
        self.assertIn("xTaskCreate", network)
        self.assertIn("!= pdPASS", network)
        self.assertIn("protocol_start_in_progress_ = false", network)

    def test_manual_unbind_reservation_is_released_on_all_returns(self):
        app = source("main/application.cc")
        init = method(app, "bool Application::InitializeProtocol()", "void Application::ShowActivationCode")
        unbind = method(app, "bool Application::UnbindTuyaForWifiReprovisioning()", "void Application::ResetProtocol()")
        self.assertIn('GetBool("reprov_pending")', init)
        self.assertLess(init.index('GetBool("reprov_pending")'), init.index("candidate->Start()"))
        self.assertIn("manual_unbind_reserved_ = false;", unbind)
        self.assertLess(unbind.index("manual_unbind_reserved_ = false;"), unbind.index("if (!protocol_)"))

    def test_inputs_cannot_exit_activating_during_retry(self):
        app = source("main/application.cc")
        run = method(app, "void Application::Run()", "void Application::HandleNetworkConnectedEvent()")
        error_handler = run[run.index("if (bits & MAIN_EVENT_ERROR)"):run.index("if (bits & MAIN_EVENT_NETWORK_CONNECTED)")]
        self.assertIn("GetDeviceState() != kDeviceStateActivating", error_handler)
        for first, last in (
            ("void Application::HandleToggleChatEvent()", "void Application::ContinueOpenAudioChannel"),
            ("void Application::HandleStartListeningEvent()", "void Application::HandleStopListeningEvent"),
            ("void Application::HandleWakeWordDetectedEvent()", "void Application::ContinueWakeWordInvoke"),
            ("void Application::WakeWordInvoke(", "bool Application::CanEnterSleepMode"),
        ):
            flow = method(app, first, last)
            self.assertIn("kDeviceStateActivating", flow)
            self.assertNotRegex(flow, r"kDeviceStateActivating[\s\S]{0,100}SetDeviceState\(kDeviceStateIdle\)")

    def test_settings_reports_absent_separately_from_nvs_error(self):
        header = source("main/settings.h")
        impl = source("main/settings.cc")
        self.assertIn("GetStringStatus", header)
        self.assertIn("ESP_ERR_NVS_NOT_FOUND", impl)
        self.assertIn("nvs_get_str", impl)

    def test_binding_persists_key_with_credentials_without_logging_token(self):
        impl = source("main/protocols/tuya_protocol.cc")
        flow = method(impl, "bool TuyaProtocol::OnBoardWithToken", "void TuyaProtocol::OnCloudReset")
        self.assertIn('settings.SetString("reg_key", client->registration_key)', flow)
        self.assertIn('settings.SetString("devid", client->devid)', flow)
        self.assertNotRegex(flow, r'ESP_LOG[A-Z]+\([^;]*token\.c_str\(\)')
        self.assertNotIn('"registration_key"', flow)

    def test_startup_and_ota_restore_key_and_preserve_legacy_env(self):
        protocol = source("main/protocols/tuya_protocol.cc")
        ota = source("main/ota.cc")
        for flow in (
            method(protocol, "bool TuyaProtocol::InitIotClient", "bool TuyaProtocol::OnBoardWithToken"),
            method(ota, "bool Ota::CheckTuyaVersion", "// Check for upgrade")
        ):
            self.assertIn('GetInt("env", (int32_t)PROD)', flow)
            self.assertIn("LoadTuyaRegistrationKey", flow)
            self.assertIn("cfg.registration_key", flow)
            self.assertLess(flow.index("LoadTuyaRegistrationKey"), flow.index("iot_client_init(&cfg)"))

    def test_invalid_present_key_cannot_fall_back_to_legacy(self):
        self.assertTrue((ROOT / "main/tuya_registration_key.h").exists())
        helper = source("main/tuya_registration_key.h")
        self.assertIn('"reg_key"', helper)
        self.assertIn("ESP_ERR_NVS_NOT_FOUND", helper)
        self.assertIn("kMissing", helper)
        self.assertIn("kInvalid", helper)
        self.assertRegex(helper, r"key\.size\(\)\s*!=\s*4")
        self.assertRegex(helper, r"byte\s*<\s*0x21|c\s*<\s*0x21")
        self.assertIn("std::memcpy", helper)

    def test_version_marker_waits_for_resolved_keyed_https_endpoint(self):
        impl = source("main/protocols/tuya_protocol.cc")
        flow = method(impl, "bool TuyaProtocol::InitIotClient", "bool TuyaProtocol::OnBoardWithToken")
        self.assertIn("iot_client_->https_url[0]", flow)
        self.assertIn("key_status == TuyaRegistrationKeyStatus::kMissing", flow)
        self.assertIn("TuyaVersionReportState::MarkReported", flow)
        binding = method(impl, "bool TuyaProtocol::OnBoardWithToken", "void TuyaProtocol::OnCloudReset")
        self.assertNotIn("TuyaVersionReportState::MarkReported(", binding)

    def test_bound_startup_failure_retries_without_automatic_provisioning(self):
        impl = source("main/application.cc")
        flow = method(impl, "void Application::ActivationTask()", "void Application::CheckAssetsVersion()")
        self.assertIn('GetStringStatus("devid"', flow)
        self.assertIn("ESP_ERR_NVS_NOT_FOUND", flow)
        self.assertIn("credential_status != ESP_OK", flow)
        self.assertIn("vTaskDelay", flow)
        self.assertIn("InitializeProtocol()", flow)
        self.assertIn("SetDeviceState(kDeviceStateActivating)", impl)
        self.assertRegex(flow, r"if\s*\(!has_tuya_credentials\)[\s\S]*EnterWifiConfigMode")
        self.assertIn("kInvalid", flow)

    def test_no_unbounded_startup_loop_or_duplicate_client_pump(self):
        app = source("main/application.cc")
        protocol = source("main/protocols/tuya_protocol.cc")
        flow = method(app, "void Application::ActivationTask()", "void Application::CheckAssetsVersion()")
        self.assertIn("kMaxRetryDelayMs", flow)
        self.assertIn("kInitialRetryDelayMs", flow)
        self.assertIn("activation_task_handle_", app)
        self.assertIn("mqtt_pump_running_.exchange(true)", protocol)

    def test_reset_notice_pump_starts_once_after_context_is_ready(self):
        impl = source("main/protocols/tuya_protocol.cc")
        start = method(impl, "bool TuyaProtocol::Start()", "bool TuyaProtocol::OpenAudioChannel()")
        refresh = method(impl, "bool TuyaProtocol::RefreshTaiContext()", "static void log_heap_delta")
        self.assertIn("if (!FetchToken()) return false;", start)
        self.assertIn("if (!FetchToken()) return false;", refresh)
        self.assertLess(start.index("BuildTaiContext()"), start.index("return true;"))
        self.assertNotIn("StartMqttPump()", start)
        self.assertLess(refresh.index("BuildTaiContext()"), refresh.index("StartMqttPump()"))
        self.assertIn("if (mqtt_pump_running_.exchange(true)) return true;", impl)
        self.assertLess(refresh.index("StopMqttPump()"), refresh.index("StartMqttPump()"))

    def test_pending_manual_reprovisioning_survives_startup_retry(self):
        impl = source("main/application.cc")
        flow = method(impl, "void Application::ActivationTask()", "void Application::CheckAssetsVersion()")
        self.assertIn('tuya_settings.GetBool("reprov_pending")', flow)
        self.assertIn("ResumePendingTuyaReprovisioning()", flow)


if __name__ == "__main__":
    unittest.main()
