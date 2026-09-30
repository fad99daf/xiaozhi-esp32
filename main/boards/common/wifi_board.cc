#include "wifi_board.h"

#include "display.h"
#include "application.h"
#include "system_info.h"
#include "settings.h"
#include "assets/lang_config.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_network.h>
#include <esp_log.h>
#include <utility>

#include <font_awesome.h>
#include <wifi_manager.h>
#include <wifi_station.h>
#include <ssid_manager.h>
#include "afsk_demod.h"
#ifdef CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
#include "blufi.h"
#endif

#if CONFIG_TUYA_BLE_PROVISIONING
#include "tuya_ble_prov_wrapper.h"
#include "tuya_protocol.h"
#include <esp_system.h>
extern "C" {
#include "esp_bt.h"
}
#endif

static const char *TAG = "WifiBoard";

// Connection timeout in seconds
static constexpr int CONNECT_TIMEOUT_SEC = 60;

#if CONFIG_TUYA_BLE_PROVISIONING
static constexpr int kTuyaReprovisionMaxAttempts = 3;
static constexpr uint64_t kTuyaReprovisionTimeoutUs = 10 * 1000000ULL;
static constexpr char kTuyaReprovisionPendingKey[] = "reprov_pending";
static constexpr char kTuyaReprovisionAttemptKey[] = "reprov_attempt";
#endif

WifiBoard::WifiBoard() {
    // Create connection timeout timer
    esp_timer_create_args_t timer_args = {
        .callback = OnWifiConnectTimeout,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_connect_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&timer_args, &connect_timer_);

#if CONFIG_TUYA_BLE_PROVISIONING
    esp_timer_create_args_t reprovision_timer_args = {
        .callback = OnTuyaReprovisionTimeout,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "tuya_unbind_timeout",
        .skip_unhandled_events = true
    };
    ESP_ERROR_CHECK(esp_timer_create(&reprovision_timer_args, &reprovision_timeout_timer_));
#endif
}

WifiBoard::~WifiBoard() {
    if (connect_timer_) {
        esp_timer_stop(connect_timer_);
        esp_timer_delete(connect_timer_);
    }
    if (reprovision_timeout_timer_) {
        esp_timer_stop(reprovision_timeout_timer_);
        esp_timer_delete(reprovision_timeout_timer_);
    }
}

std::string WifiBoard::GetBoardType() {
    return "wifi";
}

void WifiBoard::StartNetwork() {
    auto& wifi_manager = WifiManager::GetInstance();

    // Initialize WiFi manager
    WifiManagerConfig config;
    config.ssid_prefix = "Xiaozhi";
    config.language = Lang::CODE;
    wifi_manager.Initialize(config);

    // Set unified event callback - forward to NetworkEvent with SSID data
    wifi_manager.SetEventCallback([this](WifiEvent event, const std::string& data) {
        switch (event) {
            case WifiEvent::Scanning:
                OnNetworkEvent(NetworkEvent::Scanning);
                break;
            case WifiEvent::Connecting:
                OnNetworkEvent(NetworkEvent::Connecting, data);
                break;
            case WifiEvent::Connected:
                OnNetworkEvent(NetworkEvent::Connected, data);
                break;
            case WifiEvent::Disconnected:
                OnNetworkEvent(NetworkEvent::Disconnected);
                break;
            case WifiEvent::ConfigModeEnter:
                OnNetworkEvent(NetworkEvent::WifiConfigModeEnter);
                break;
            case WifiEvent::ConfigModeExit:
                OnNetworkEvent(NetworkEvent::WifiConfigModeExit);
                break;
        }
    });

    // Try to connect or enter config mode
    TryWifiConnect();
}

void WifiBoard::TryWifiConnect() {
    auto& ssid_manager = SsidManager::GetInstance();
    bool have_ssid = !ssid_manager.GetSsidList().empty();

    if (have_ssid) {
#if CONFIG_TUYA_BLE_PROVISIONING
        // BT not needed once SSID is present — release memory for WiFi/TLS
        esp_bt_mem_release(ESP_BT_MODE_BLE);
#endif
        // Start connection attempt with timeout
        ESP_LOGI(TAG, "Starting WiFi connection attempt");
        esp_timer_start_once(connect_timer_, CONNECT_TIMEOUT_SEC * 1000000ULL);
        WifiManager::GetInstance().StartStation();
    } else {
#if CONFIG_TUYA_BLE_PROVISIONING
        // BLE-only provisioning: no fallback to SoftAP
        Application::GetInstance().SetDeviceState(kDeviceStateWifiConfiguring);
        Application::GetInstance().Alert(
            Lang::Strings::WIFI_CONFIG_MODE,
            Lang::Strings::ENTERING_WIFI_CONFIG_MODE,
            "gear",
            Lang::Sounds::OGG_WIFICONFIG);

        BleProvResult ble_result;
        if (TuyaBleProvision(-1, ble_result)) {
            // An SSID is limited to 32 octets by Wi-Fi.  Keep this validation
            // at the platform boundary even though BLE provisioning has its
            // own parser, because credentials can originate from other paths.
            if (ble_result.ssid.size() > 32) {
                ESP_LOGE(TAG, "Provisioned SSID is %u bytes; WiFi supports at most 32 bytes",
                    static_cast<unsigned>(ble_result.ssid.size()));
                GetDisplay()->ShowNotification("WiFi名称过长（最多32字节）", 3000);
                vTaskDelay(pdMS_TO_TICKS(3000));
                esp_restart();
            }

            ssid_manager.AddSsid(ble_result.ssid, ble_result.password);
            esp_timer_start_once(connect_timer_, CONNECT_TIMEOUT_SEC * 1000000ULL);
            WifiManager::GetInstance().StartStation();

            // Wait for WiFi connection before on-boarding (requires network)
            int waited = 0;
            while (waited < CONNECT_TIMEOUT_SEC * 1000 && !WifiManager::GetInstance().IsConnected()) {
                vTaskDelay(pdMS_TO_TICKS(200));
                waited += 200;
            }

            if (!WifiManager::GetInstance().IsConnected()) {
                ESP_LOGE(TAG, "WiFi not connected after provisioning, cannot on-board");
                GetDisplay()->ShowNotification("WiFi连接失败，重启...", 3000);
                vTaskDelay(pdMS_TO_TICKS(3000));
                esp_restart();
            }

            // On-board with BLE token now that WiFi is connected
            if (!TuyaProtocol::OnBoardWithToken(ble_result.token)) {
                ESP_LOGE(TAG, "On-boarding failed, restarting for re-provisioning");
                GetDisplay()->ShowNotification("激活失败，重启...", 3000);
                vTaskDelay(pdMS_TO_TICKS(3000));
                esp_restart();
            }

            // On-boarding succeeded — reboot for a clean start with NVS credentials
            ESP_LOGI(TAG, "BLE pairing and on-boarding complete, rebooting...");
            GetDisplay()->ShowNotification("配网成功，重启中...", 3000);
            vTaskDelay(pdMS_TO_TICKS(3000));
            esp_restart();
        }
#else
        // No SSID configured, enter config mode
        // Wait for the board version to be shown
        vTaskDelay(pdMS_TO_TICKS(1500));
        StartWifiConfigMode();
#endif
    }
}

void WifiBoard::OnNetworkEvent(NetworkEvent event, const std::string& data) {
    switch (event) {
        case NetworkEvent::Connected:
            // Stop timeout timer
            esp_timer_stop(connect_timer_);
#ifdef CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
            // make sure blufi resources has been released
            Blufi::GetInstance().deinit();
#endif
            in_config_mode_ = false;
            ESP_LOGI(TAG, "Connected to WiFi: %s", data.c_str());
            break;
        case NetworkEvent::Scanning:
            ESP_LOGI(TAG, "WiFi scanning");
            break;
        case NetworkEvent::Connecting:
            ESP_LOGI(TAG, "WiFi connecting to %s", data.c_str());
            break;
        case NetworkEvent::Disconnected:
            ESP_LOGW(TAG, "WiFi disconnected");
            break;
        case NetworkEvent::WifiConfigModeEnter:
            ESP_LOGI(TAG, "WiFi config mode entered");
            in_config_mode_ = true;
            break;
        case NetworkEvent::WifiConfigModeExit:
            ESP_LOGI(TAG, "WiFi config mode exited");
            in_config_mode_ = false;
            // Try to connect with the new credentials
            TryWifiConnect();
            break;
        default:
            break;
    }

    // Notify external callback if set
    if (network_event_callback_) {
        network_event_callback_(event, data);
    }
}

void WifiBoard::SetNetworkEventCallback(NetworkEventCallback callback) {
    network_event_callback_ = std::move(callback);
}

void WifiBoard::OnWifiConnectTimeout(void* arg) {
    auto* board = static_cast<WifiBoard*>(arg);
#if CONFIG_TUYA_BLE_PROVISIONING
    // A bound device must keep its saved WiFi credentials. WifiStation owns
    // the scan/reconnect timer; stopping it here would prevent recovery when
    // the router comes back. Only a never-bound first pairing may restart BLE.
    Settings tuya_settings("tuya", false);
    std::string devid;
    esp_err_t credential_status = tuya_settings.GetStringStatus("devid", devid, 31);
    if (credential_status != ESP_ERR_NVS_NOT_FOUND) {
        if (credential_status == ESP_OK && !devid.empty() &&
            tuya_settings.GetBool(kTuyaReprovisionPendingKey)) {
            // Resume only a user-requested long-press flow, not automatic
            // reprovisioning after a router outage.
            Application::GetInstance().Schedule([board]() {
                board->ResumePendingTuyaReprovisioning();
            });
        }
        ESP_LOGW(TAG, "WiFi connection timeout on bound/unknown Tuya device; station keeps retrying");
        board->GetDisplay()->ShowNotification("WiFi连接超时，继续重试");
        return;
    }

    ESP_LOGW(TAG, "WiFi connection timeout, rebooting into BLE provisioning");
    SsidManager::GetInstance().Clear();
    board->GetDisplay()->ShowNotification(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
#else
    ESP_LOGW(TAG, "WiFi connection timeout, entering config mode");
    WifiManager::GetInstance().StopStation();
    board->StartWifiConfigMode();
#endif
}

void WifiBoard::OnTuyaReprovisionTimeout(void* arg) {
#if CONFIG_TUYA_BLE_PROVISIONING
    (void)arg;
    ESP_LOGE(TAG, "Tuya unbind attempt %d timed out; rebooting for recovery",
        Settings("tuya", false).GetInt(kTuyaReprovisionAttemptKey));
    // Do not attempt cleanup here. The unbind call may still own network
    // resources; the persisted marker makes the next boot retry safely.
    esp_restart();
#else
    (void)arg;
#endif
}

void WifiBoard::ForceLocalTuyaReprovisioning(const char* notification) {
#if CONFIG_TUYA_BLE_PROVISIONING
    ESP_LOGW(TAG, "Clearing local Tuya and WiFi state for BLE reprovisioning");
    {
        Settings settings("tuya", true);
        settings.EraseAll();
    }
    SsidManager::GetInstance().Clear();
    GetDisplay()->ShowNotification(notification);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
#else
    (void)notification;
#endif
}

void WifiBoard::StartWifiConfigMode() {
    in_config_mode_ = true;
    // Transition to wifi configuring state
    Application::GetInstance().SetDeviceState(kDeviceStateWifiConfiguring);
#ifdef CONFIG_USE_HOTSPOT_WIFI_PROVISIONING
    auto& wifi_manager = WifiManager::GetInstance();

    wifi_manager.StartConfigAp();

    // Show config prompt after a short delay
    Application::GetInstance().Schedule([&wifi_manager]() {
        std::string hint = Lang::Strings::CONNECT_TO_HOTSPOT;
        hint += wifi_manager.GetApSsid();
        hint += Lang::Strings::ACCESS_VIA_BROWSER;
        hint += wifi_manager.GetApWebUrl();

        Application::GetInstance().Alert(Lang::Strings::WIFI_CONFIG_MODE, hint.c_str(), "gear", Lang::Sounds::OGG_WIFICONFIG);
    });
#elif CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
    auto &blufi = Blufi::GetInstance();
    // initialize esp-blufi protocol
    blufi.init();
#endif
#if CONFIG_USE_ACOUSTIC_WIFI_PROVISIONING
    // Start acoustic provisioning task
    auto codec = Board::GetInstance().GetAudioCodec();
    int channel = codec ? codec->input_channels() : 1;
    ESP_LOGI(TAG, "Starting acoustic WiFi provisioning, channels: %d", channel);

    xTaskCreate([](void* arg) {
        auto ch = reinterpret_cast<intptr_t>(arg);
        auto& app = Application::GetInstance();
        auto& wifi = WifiManager::GetInstance();
        auto disp = Board::GetInstance().GetDisplay();
        audio_wifi_config::ReceiveWifiCredentialsFromAudio(&app, &wifi, disp, ch);
        vTaskDelete(NULL);
    }, "acoustic_wifi", 4096, reinterpret_cast<void*>(channel), 2, NULL);
#endif
}

void WifiBoard::EnterWifiConfigMode() {
    ESP_LOGI(TAG, "EnterWifiConfigMode called");
    auto& app = Application::GetInstance();
#if CONFIG_TUYA_BLE_PROVISIONING
    if (reprovisioning_) {
        ESP_LOGW(TAG, "Tuya reprovisioning is already in progress");
        return;
    }
    reprovisioning_ = true;

    int previous_attempts = 0;
    {
        Settings settings("tuya", false);
        if (settings.GetString("devid").empty()) {
            ForceLocalTuyaReprovisioning(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);
            return;
        }

        previous_attempts = settings.GetInt(kTuyaReprovisionAttemptKey);
        if (settings.GetBool(kTuyaReprovisionPendingKey) &&
            previous_attempts >= kTuyaReprovisionMaxAttempts) {
            ESP_LOGW(TAG, "Tuya unbind was not confirmed after %d attempts; forcing local reprovisioning",
                previous_attempts);
            ForceLocalTuyaReprovisioning("云端解绑未确认，强制进入配网");
            return;
        }

    }

    if (app.DeferTuyaReprovisioningIfStarting()) {
        ESP_LOGI(TAG, "Manual reprovisioning deferred until Tuya startup candidate is ready");
        GetDisplay()->ShowNotification("等待云端连接完成后解绑...");
        reprovisioning_ = false;
        return;
    }

    const int attempt = previous_attempts + 1;
    {
        Settings settings("tuya", true);
        // Commit this before the synchronous SDK call: the call can block even
        // after the cloud has accepted the unbind request.
        settings.SetBool(kTuyaReprovisionPendingKey, true);
        settings.SetInt(kTuyaReprovisionAttemptKey, attempt);
    }

    ESP_LOGI(TAG, "Requesting Tuya cloud unbind (attempt %d/%d)", attempt,
        kTuyaReprovisionMaxAttempts);
    GetDisplay()->ShowNotification("正在解绑云端设备...");
    ESP_ERROR_CHECK(esp_timer_start_once(reprovision_timeout_timer_, kTuyaReprovisionTimeoutUs));
    const bool unbound = app.UnbindTuyaForWifiReprovisioning();
    esp_timer_stop(reprovision_timeout_timer_);

    if (unbound) {
        ForceLocalTuyaReprovisioning(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);
        return;
    }

    if (attempt >= kTuyaReprovisionMaxAttempts) {
        ESP_LOGW(TAG, "Tuya unbind failed after %d attempts; forcing local reprovisioning", attempt);
        ForceLocalTuyaReprovisioning("云端解绑未确认，强制进入配网");
        return;
    }

    ESP_LOGW(TAG, "Tuya unbind attempt %d failed; rebooting to retry", attempt);
    GetDisplay()->ShowNotification("解绑失败，重启后重试...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return;
#endif
    GetDisplay()->ShowNotification(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);

    auto state = app.GetDeviceState();

    if (state == kDeviceStateSpeaking || state == kDeviceStateListening || state == kDeviceStateIdle) {
        // Reset protocol (close audio channel, reset protocol)
        Application::GetInstance().ResetProtocol();

        xTaskCreate([](void* arg) {
            auto* board = static_cast<WifiBoard*>(arg);

            // Wait for 1 second to allow speaking to finish gracefully
            vTaskDelay(pdMS_TO_TICKS(1000));

            // Stop any ongoing connection attempt
            esp_timer_stop(board->connect_timer_);
            WifiManager::GetInstance().StopStation();

            // Enter config mode
            board->StartWifiConfigMode();

            vTaskDelete(NULL);
        }, "wifi_cfg_delay", 4096, this, 2, NULL);
        return;
    }

    if (state != kDeviceStateStarting) {
        ESP_LOGE(TAG, "EnterWifiConfigMode called but device state is not starting or speaking, device state: %d", state);
        return;
    }

    // Stop any ongoing connection attempt
    esp_timer_stop(connect_timer_);
    WifiManager::GetInstance().StopStation();

    StartWifiConfigMode();
}

bool WifiBoard::ResumePendingTuyaReprovisioning() {
#if CONFIG_TUYA_BLE_PROVISIONING
    Settings settings("tuya", false);
    if (!settings.GetBool(kTuyaReprovisionPendingKey) || settings.GetString("devid").empty()) {
        return false;
    }

    ESP_LOGW(TAG, "Resuming pending Tuya reprovisioning after recovery reboot");
    EnterWifiConfigMode();
    return true;
#else
    return false;
#endif
}

bool WifiBoard::IsInWifiConfigMode() const {
    return WifiManager::GetInstance().IsConfigMode();
}

NetworkInterface* WifiBoard::GetNetwork() {
    static EspNetwork network;
    return &network;
}

const char* WifiBoard::GetNetworkStateIcon() {
    auto& wifi = WifiManager::GetInstance();

    if (wifi.IsConfigMode()) {
        return FONT_AWESOME_WIFI;
    }
    if (!wifi.IsConnected()) {
        return FONT_AWESOME_WIFI_SLASH;
    }

    int rssi = wifi.GetRssi();
    if (rssi >= -65) {
        return FONT_AWESOME_WIFI;
    } else if (rssi >= -75) {
        return FONT_AWESOME_WIFI_FAIR;
    }
    return FONT_AWESOME_WIFI_WEAK;
}

std::string WifiBoard::GetBoardJson() {
    auto& wifi = WifiManager::GetInstance();
    std::string json = R"({"type":")" + std::string(BOARD_TYPE) + R"(",)";
    json += R"("name":")" + std::string(BOARD_NAME) + R"(",)";

    if (!wifi.IsConfigMode()) {
        json += R"("ssid":")" + wifi.GetSsid() + R"(",)";
        json += R"("rssi":)" + std::to_string(wifi.GetRssi()) + R"(,)";
        json += R"("channel":)" + std::to_string(wifi.GetChannel()) + R"(,)";
        json += R"("ip":")" + wifi.GetIpAddress() + R"(",)";
    }

    json += R"("mac":")" + SystemInfo::GetMacAddress() + R"("})";
    return json;
}

void WifiBoard::SetPowerSaveLevel(PowerSaveLevel level) {
    WifiPowerSaveLevel wifi_level;
    switch (level) {
        case PowerSaveLevel::LOW_POWER:
            wifi_level = WifiPowerSaveLevel::LOW_POWER;
            break;
        case PowerSaveLevel::BALANCED:
            wifi_level = WifiPowerSaveLevel::BALANCED;
            break;
        case PowerSaveLevel::PERFORMANCE:
        default:
            wifi_level = WifiPowerSaveLevel::PERFORMANCE;
            break;
    }
    WifiManager::GetInstance().SetPowerSaveLevel(wifi_level);
}

std::string WifiBoard::GetDeviceStatusJson() {
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    if (auto codec = board.GetAudioCodec()) {
        cJSON_AddNumberToObject(audio_speaker, "volume", codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen
    auto screen = cJSON_CreateObject();
    if (auto backlight = board.GetBacklight()) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    if (auto display = board.GetDisplay(); display && display->height() > 64) {
        if (auto theme = display->GetTheme()) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int level = 0;
    bool charging = false, discharging = false;
    if (board.GetBatteryLevel(level, charging, discharging)) {
        auto battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto& wifi = WifiManager::GetInstance();
    auto network = cJSON_CreateObject();
    cJSON_AddStringToObject(network, "type", "wifi");
    cJSON_AddStringToObject(network, "ssid", wifi.GetSsid().c_str());
    int rssi = wifi.GetRssi();
    const char* signal = rssi >= -60 ? "strong" : (rssi >= -70 ? "medium" : "weak");
    cJSON_AddStringToObject(network, "signal", signal);
    cJSON_AddItemToObject(root, "network", network);

    // Chip temperature
    float temp = 0.0f;
    if (board.GetTemperature(temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    auto str = cJSON_PrintUnformatted(root);
    std::string result(str);
    cJSON_free(str);
    cJSON_Delete(root);
    return result;
}
