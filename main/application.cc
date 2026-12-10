#include "application.h"
#include "board.h"
#include "boards/common/wifi_board.h"
#include "display.h"
#include "system_info.h"
#include "audio_codec.h"
#include "mqtt_protocol.h"
#include "websocket_protocol.h"
#include "tuya_protocol.h"
#include "tuya_mqtt_skill.h"
#include "assets/lang_config.h"
#include "mcp_server.h"
#include "assets.h"
#include "settings.h"
#include "tuya_version_report_state.h"

#include <cstring>
#include <new>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_app_desc.h>
#include <cJSON.h>
#include <driver/gpio.h>
#include <arpa/inet.h>
#include <font_awesome.h>

#define TAG "Application"


Application::Application() {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {
        .callback = [](void* arg) {
            Application* app = (Application*)arg;
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_CLOCK_TICK);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
}

Application::~Application() {
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) {
#if CONFIG_PROTOCOL_TUYA
    if (state != kDeviceStateIdle && state != kDeviceStateConnecting &&
        state != kDeviceStateListening && state != kDeviceStateSpeaking) {
        CancelTuyaConnectionRecovery();
    }
#endif
    return state_machine_.TransitionTo(state);
}

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    ESP_LOGI(TAG, "[MEM] before board codec: int_free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    auto codec = board.GetAudioCodec();
    ESP_LOGI(TAG, "[MEM] after board codec: int_free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    audio_service_.Initialize(codec);
    audio_service_.Start();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_music_request = [this](uint32_t generation) {
        Schedule([this, generation]() {
            const uint64_t now_ms = esp_timer_get_time() / 1000;
            const std::string request = audio_service_.PrepareMusicCloudRequest(generation, now_ms);
            if (request.empty()) return;
            if (!protocol_ || !protocol_->RequestMusic(request, [this, generation]() {
                    return audio_service_.CanPublishMusicAutoNext(generation, esp_timer_get_time() / 1000);
                })) {
                audio_service_.CancelMusicAutoNext();
                ESP_LOGW(TAG, "Could not queue music catalog request");
                return;
            }
            ESP_LOGI(TAG, "Music catalog request queued");
        });
    };
    audio_service_.SetCallbacks(callbacks);

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
#if CONFIG_PROTOCOL_TUYA
        // Event bits can coalesce while a TLS call is blocked. Remember the
        // latest physical network state, not the main loop's processing order.
        if (event == NetworkEvent::Connected) network_available_ = true;
        else if (event == NetworkEvent::Disconnected || event == NetworkEvent::Scanning)
            network_available_ = false;
#endif
        auto display = Board::GetInstance().GetDisplay();
        
        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "triangle_exclamation", Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "triangle_exclamation", Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "triangle_exclamation", Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS = 
        MAIN_EVENT_SCHEDULE |
        MAIN_EVENT_SEND_AUDIO |
        MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE |
        MAIN_EVENT_CLOCK_TICK |
        MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED |
        MAIN_EVENT_NETWORK_DISCONNECTED |
        MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING |
        MAIN_EVENT_STOP_LISTENING |
        MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
#if CONFIG_PROTOCOL_TUYA
                // Late encoder output after teardown is not a new failure.
                if (!protocol_ || !protocol_->IsAudioChannelOpened()) continue;
#endif
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
#if CONFIG_PROTOCOL_TUYA
                    HandleTuyaConnectionLoss("Tuya AI connection lost");
#else
                    audio_service_.FlushAudioQueues();
                    protocol_->CloseAudioChannel(false);
                    last_error_message_ = "Tuya AI connection lost";
                    xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
#endif
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
#if CONFIG_PROTOCOL_TUYA
            CheckTuyaConnectionRecovery();
#endif
            if (audio_service_.ExpireMusicAutoNext(esp_timer_get_time() / 1000)) {
                ESP_LOGW(TAG, "Music catalog request timed out after 30s; not retrying");
            }
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();
        
            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
            }
        }
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate([](void* arg) {
            Application* app = static_cast<Application*>(arg);
            app->ActivationTask();
            app->activation_task_handle_ = nullptr;
            vTaskDelete(NULL);
        }, "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateConnecting || state == kDeviceStateListening || state == kDeviceStateSpeaking) {
#if CONFIG_PROTOCOL_TUYA
        HandleTuyaConnectionLoss("Tuya AI connection lost");
#else
        {
            std::lock_guard<std::mutex> lock(tts_mutex_);
            CancelTtsLocked();
        }
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
#endif
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    auto display = Board::GetInstance().GetDisplay();
    std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
    display->ShowNotification(message.c_str());
    display->SetChatMessage("system", "");

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

#if CONFIG_TUYA_BLE_PROVISIONING
    if (auto* wifi_board = dynamic_cast<WifiBoard*>(&board);
        wifi_board && wifi_board->ResumePendingTuyaReprovisioning()) {
        return;
    }
#endif

    Schedule([this]() {
        // Play the success sound to indicate the device is ready
        audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
    });
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    bool protocol_initialized = false;
#if CONFIG_PROTOCOL_TUYA
    Settings tuya_settings("tuya", false);
    if (!tuya_settings.GetString("devid").empty() &&
        TuyaVersionReportState::ShouldReport(esp_app_get_description()->version)) {
        protocol_initialized = InitializeProtocol();
        if (!protocol_initialized) {
#if CONFIG_TUYA_BLE_PROVISIONING
            ESP_LOGW(TAG, "Tuya activation is required; entering BLE provisioning");
            if (auto* wifi_board = dynamic_cast<WifiBoard*>(&Board::GetInstance())) {
                wifi_board->EnterWifiConfigMode();
            }
#endif
            return;
        }
    }
#endif

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    if (!protocol_initialized && !InitializeProtocol()) {
#if CONFIG_TUYA_BLE_PROVISIONING
        ESP_LOGW(TAG, "Tuya activation is required; entering BLE provisioning");
        if (auto* wifi_board = dynamic_cast<WifiBoard*>(&Board::GetInstance())) {
            wifi_board->EnterWifiConfigMode();
        }
#endif
        return;
    }

    ota_->MarkCurrentVersionValid();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }
    
    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_arrow_down", Lang::Sounds::OGG_UPGRADE);
        
        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success = assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
            Schedule([display, message = std::string(buffer)]() {
                display->SetChatMessage("system", message.c_str());
            });
        });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    display->SetEmotion("microchip_ai");
}

void Application::CheckNewVersion() {
#if CONFIG_PROTOCOL_TUYA
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

    // Check Tuya cloud for firmware upgrade. If an upgrade is available,
    // CheckTuyaVersion() downloads and flashes it, reports status to the
    // cloud, and returns true. The caller then reboots.
    bool upgraded = ota_->CheckTuyaVersion([this, display, started = false](int progress, size_t speed) mutable {
        if (!started) {
            started = true;
            Schedule([display]() {
                display->SetStatus(Lang::Strings::UPGRADING);
            });
        }
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (upgraded) {
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));
        Reboot();
    }
#else
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10; // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        esp_err_t err = ota_->CheckVersion();
        if (err != ESP_OK) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            char error_message[128];
            snprintf(error_message, sizeof(error_message), "code=%d, url=%s", err, ota_->GetCheckVersionUrl().c_str());
            char buffer[256];
            snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED, retry_delay, error_message);
            Alert(Lang::Strings::ERROR, buffer, "cloud_slash", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay, retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2; // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10; // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return; // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
#endif
}

bool Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

#if CONFIG_PROTOCOL_TUYA
    protocol_ = std::make_unique<TuyaProtocol>();
#else
    if (ota_->HasTuyaConfig()) {
        protocol_ = std::make_unique<TuyaProtocol>();
    } else if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }
#endif

    protocol_->OnConnected([this]() {
        DismissAlert();
    });

    protocol_->OnNetworkError([this, source = protocol_.get()](const std::string& message) {
#if CONFIG_PROTOCOL_TUYA
        // Receive callbacks cannot join the SDK worker. The main task owns
        // teardown/recovery; ignore errors queued before a new session opened.
        Schedule([this, source, message]() {
            if (protocol_.get() != source || protocol_->IsAudioChannelOpened()) return;
            HandleTuyaConnectionLoss(message);
        });
#else
        std::lock_guard<std::mutex> lock(tts_mutex_);
        auto generation = CancelTtsLocked();
        audio_service_.FlushAudioQueues();
        Schedule([this, generation, message]() {
            std::lock_guard<std::mutex> lock(tts_mutex_);
            if (generation != tts_generation_) return;
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, message.c_str(), "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        });
#endif
    });
    
    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        bool admitted;
        {
            std::lock_guard<std::mutex> lock(tts_mutex_);
            // A queued speaking transition is admission for its incoming audio;
            // otherwise the first TTS packets can be rejected before the main
            // task has processed tts/start.
            admitted = !aborted_ &&
                (GetDeviceState() == kDeviceStateSpeaking || tts_start_pending_);
        }
        if (admitted) {
            // No-PSRAM Tuya targets use TCP receive backpressure: one network
            // message can expand into more Opus frames than the queue holds, so
            // wait for playback to drain within that message rather than drop.
            // Abort/reset/stop cancel the wait. Larger queues stay non-blocking
            // so inbound barge-in events stay responsive on S3.
#if CONFIG_PROTOCOL_TUYA && (CONFIG_IDF_TARGET_ESP32C3 || CONFIG_IDF_TARGET_ESP32C5 || CONFIG_IDF_TARGET_ESP32C6)
            constexpr bool wait_for_decode = true;
#else
            constexpr bool wait_for_decode = false;
#endif
            const auto output_generation = audio_service_.OutputGeneration();
            if (!audio_service_.PushPacketToDecodeQueue(std::move(packet), wait_for_decode)) {
                static int overflow_count = 0;
                if (++overflow_count % 50 == 1) {
                    ESP_LOGW(TAG, "[BARGE-IN] Decode queue overflow, dropping packet (count=%d)", overflow_count);
                }
            }
            // If this packet waited through an abort/reset, do not deliver the
            // callback after the push failed; the queue generation has changed.
            if (wait_for_decode &&
                output_generation != audio_service_.OutputGeneration()) {
                return;
            }
        } else {
            static int reject_count = 0;
            if (++reject_count % 50 == 1) {
                ESP_LOGD(TAG, "[BARGE-IN] Audio rejected: state=%d aborted=%d, count=%d",
                         (int)GetDeviceState(), (int)aborted_.load(), reject_count);
            }
        }
    });
    
    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG, "Server sample rate %d does not match device output sample rate %d, resampling may cause distortion",
                protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });
    
    protocol_->OnAudioChannelClosed([this, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        std::lock_guard<std::mutex> lock(tts_mutex_);
        auto generation = CancelTtsLocked();
        Schedule([this, generation]() {
            std::lock_guard<std::mutex> lock(tts_mutex_);
            if (generation != tts_generation_) return;
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
        });
    });
    
    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (strcmp(type->valuestring, "tts") == 0) {
            std::lock_guard<std::mutex> lock(tts_mutex_);
            auto generation = tts_generation_;
            auto state = cJSON_GetObjectItem(root, "state");
            if (strcmp(state->valuestring, "start") == 0) {
                audio_service_.NotifyMusicTtsStarted();
                generation = ++tts_generation_;
                tts_start_pending_ = true;
                audio_service_.CancelDrainWait();
                Schedule([this, generation]() {
                    std::lock_guard<std::mutex> lock(tts_mutex_);
                    if (generation != tts_generation_) return;
                    tts_start_pending_ = false;
                    // Reset here, not in the later state event which may follow cancellation.
                    audio_service_.ResetDecoder();
                    aborted_ = false;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this, generation]() {
                    std::lock_guard<std::mutex> lock(tts_mutex_);
                    if (generation != tts_generation_ || aborted_) return;
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                    // Finish the state transition before releasing retained music.
                    // Share the TTS generation so stale completions cannot release it.
                    Schedule([this, generation]() {
                        std::lock_guard<std::mutex> lock(tts_mutex_);
                        if (generation != tts_generation_ || aborted_) return;
                        audio_service_.NotifyMusicTtsFinished();
                    });
                });
            } else if (strcmp(state->valuestring, "abort") == 0) {
                // Chat-break / MQTT interrupt: user interrupted TTS — flush now.
                ESP_LOGW(TAG, "[BARGE-IN] TTS abort received, flushing audio (state=%d)", (int)GetDeviceState());
                generation = CancelTtsLocked();
                Schedule([this, generation]() {
                    std::lock_guard<std::mutex> lock(tts_mutex_);
                    if (generation != tts_generation_) return;
                    ESP_LOGI(TAG, "[BARGE-IN] Transitioning to listening after abort");
                    SetDeviceState(kDeviceStateListening);
                });
            } else if (strcmp(state->valuestring, "stream_end") == 0) {
                // Half-duplex: wait for software playback to drain before reopening
                // the microphone, with the existing 50ms (not guaranteed) DMA allowance.
                Schedule([this, generation]() {
                    std::lock_guard<std::mutex> lock(tts_mutex_);
                    if (generation != tts_generation_ || aborted_) return;
                    AwaitTtsDrain(generation);
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([this, generation, display, message = std::string(text->valuestring)]() {
                        std::lock_guard<std::mutex> lock(tts_mutex_);
                        if (generation != tts_generation_ || aborted_) return;
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                audio_service_.NotifyMusicTurnStarted();
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([display, message = std::string(text->valuestring)]() {
                    display->SetChatMessage("user", message.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "skill") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                const cJSON* code = cJSON_GetObjectItem(payload, "code");
                if (cJSON_IsString(code) &&
                    (strcmp(code->valuestring, "music") == 0 ||
                     strcmp(code->valuestring, "story") == 0 ||
                     strcmp(code->valuestring, "PlayControl") == 0)) {
                    if (!audio_service_.HandleTuyaMusicSkill(payload)) {
                        ESP_LOGW(TAG, "Tuya AI music skill card rejected");
                    }
                }
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() {
                        Reboot();
                    });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring, Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            ESP_LOGI(TAG, "Received custom message: %s", cJSON_PrintUnformatted(root));
            if (cJSON_IsObject(payload)) {
                Schedule([this, display, payload_str = std::string(cJSON_PrintUnformatted(payload))]() {
                    display->SetChatMessage("system", payload_str.c_str());
                });
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else if (strcmp(type->valuestring, "vad") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (cJSON_IsString(state) && strcmp(state->valuestring, "stop") == 0) {
                // In realtime mode, do NOT send audio_end — the server handles
                // VAD internally and needs the audio stream to stay open for
                // barge-in detection during TTS playback.
                ESP_LOGI(TAG, "Server VAD: end of speech detected");
            }
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });
    
    return protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{{
        digit_sound{'0', Lang::Sounds::OGG_0},
        digit_sound{'1', Lang::Sounds::OGG_1}, 
        digit_sound{'2', Lang::Sounds::OGG_2},
        digit_sound{'3', Lang::Sounds::OGG_3},
        digit_sound{'4', Lang::Sounds::OGG_4},
        digit_sound{'5', Lang::Sounds::OGG_5},
        digit_sound{'6', Lang::Sounds::OGG_6},
        digit_sound{'7', Lang::Sounds::OGG_7},
        digit_sound{'8', Lang::Sounds::OGG_8},
        digit_sound{'9', Lang::Sounds::OGG_9}
    }};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
            [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion, const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT);
}

void Application::StartListening() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING);
}

void Application::StopListening() {
    xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING);
}

void Application::HandleToggleChatEvent() {
#if CONFIG_PROTOCOL_TUYA
    if (tuya_recovery_.Pending()) {
        CancelTuyaConnectionRecovery();
        return;
    }
#endif
    auto state = GetDeviceState();
    
    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
#if CONFIG_PROTOCOL_TUYA
        tuya_connection_loss_handled_ = false;
#endif
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() {
                ContinueOpenAudioChannel(mode);
            });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
#if CONFIG_PROTOCOL_TUYA
        CancelTuyaConnectionRecovery();
#endif
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
#if CONFIG_PROTOCOL_TUYA
    CancelTuyaConnectionRecovery();
    tuya_connection_loss_handled_ = false;
#endif
    auto state = GetDeviceState();
    
    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }
    
    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() {
                ContinueOpenAudioChannel(kListeningModeManualStop);
            });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
#if CONFIG_PROTOCOL_TUYA
    CancelTuyaConnectionRecovery();
    if (GetDeviceState() == kDeviceStateConnecting) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
#endif
    auto state = GetDeviceState();
    
    if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
#if CONFIG_PROTOCOL_TUYA
    // A new user invocation replaces any pending automatic retry.
    CancelTuyaConnectionRecovery();
    tuya_connection_loss_handled_ = false;
#endif
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (state == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();
        auto wake_word = audio_service_.GetLastWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update),
            // then continue with OpenAudioChannel which may block for ~1 second
            Schedule([this, wake_word]() {
                ContinueWakeWordInvoke(wake_word);
            });
            return;
        }
        // Channel already opened, continue directly
        ContinueWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue());

        if (state == kDeviceStateListening) {
            protocol_->SendStartListening(GetDefaultListeningMode());
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            audio_service_.EnableWakeWordDetection(true);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();
    
    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            display->SetStatus(Lang::Strings::STANDBY);
            display->ClearChatMessages();  // Clear messages first
            display->SetEmotion("neutral"); // Then set emotion (wechat mode checks child count)
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");

            // For auto mode, wait for playback queue to be empty before enabling voice processing
            // This prevents audio truncation when STOP arrives late due to network jitter
            if (listening_mode_ == kListeningModeAutoStop) {
                audio_service_.WaitForPlaybackQueueEmpty();
            }
            
            // Make sure the audio processor is running
            if (!audio_service_.IsAudioProcessorRunning()) {
                audio_service_.EnableVoiceProcessing(true);
                // Send audio_start only when first opening the stream
                protocol_->SendStartListening(listening_mode_);
            } else if (listening_mode_ != kListeningModeRealtime) {
                // Non-realtime modes close the stream each turn, so re-open
                protocol_->SendStartListening(listening_mode_);
            }

#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
            // Enable wake word detection in listening mode (configured via Kconfig)
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
            // Disable wake word detection in listening mode
            audio_service_.EnableWakeWordDetection(false);
#endif
            
            // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
            if (play_popup_on_listening_) {
                play_popup_on_listening_ = false;
                audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            }
            break;
        case kDeviceStateSpeaking: {
            std::lock_guard<std::mutex> lock(tts_mutex_);
            if (aborted_) break;
            display->SetStatus(Lang::Strings::SPEAKING);

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            }
            break;
        }
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

uint64_t Application::CancelTtsLocked() {
    ++tts_generation_;
    audio_service_.NotifyMusicTtsAborted();
    aborted_ = true;
    tts_start_pending_ = false;
    audio_service_.AbortOutput();
    audio_service_.CancelDrainWait();
    Board::GetInstance().GetAudioCodec()->ClearOutputBuffer();
    return tts_generation_;
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGW(TAG, "[BARGE-IN] AbortSpeaking called (reason=%d, state=%d)", reason, (int)GetDeviceState());
    {
        std::lock_guard<std::mutex> lock(tts_mutex_);
        auto generation = CancelTtsLocked();
        // Local cancellation may suppress server completion, so finish locally.
        Schedule([this, generation]() {
            std::lock_guard<std::mutex> lock(tts_mutex_);
            if (generation != tts_generation_ || GetDeviceState() != kDeviceStateSpeaking) return;
            SetDeviceState(listening_mode_ == kListeningModeManualStop
                           ? kDeviceStateIdle : kDeviceStateListening);
        });
    }
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

// Wait off the main loop for software queues, then allow 50ms for hardware.
// This allowance is not a guarantee that I2S DMA has finished playing.
void Application::AwaitTtsDrain(uint64_t generation) {
    if (GetDeviceState() != kDeviceStateSpeaking) return;
    if (tts_drain_task_handle_ != nullptr && tts_drain_generation_ == generation) return;

    struct DrainContext {
        Application* app;
        uint64_t generation;
    };
    auto context = new (std::nothrow) DrainContext{this, generation};
    tts_drain_generation_ = generation;
    if (!context || xTaskCreate([](void* arg) {
        auto context = static_cast<DrainContext*>(arg);
        auto app = context->app;
        auto generation = context->generation;
        delete context;
        app->audio_service_.WaitForPlaybackQueueEmpty();
        vTaskDelay(pdMS_TO_TICKS(50));
        app->Schedule([app, generation]() {
            std::lock_guard<std::mutex> lock(app->tts_mutex_);
            // Only the main task owns the handle; an older waiter cannot clear a new one.
            if (app->tts_drain_generation_ != generation) return;
            app->tts_drain_task_handle_ = nullptr;
            if (generation != app->tts_generation_ || app->aborted_) return;
            if (app->GetDeviceState() == kDeviceStateSpeaking) {
                app->SetDeviceState(app->listening_mode_ == kListeningModeManualStop
                                    ? kDeviceStateIdle : kDeviceStateListening);
            }
            // Half-duplex END only closes the network stream. Release music
            // after TTS PCM drains and the state transition has been applied.
            app->Schedule([app, generation]() {
                std::lock_guard<std::mutex> lock(app->tts_mutex_);
                if (generation != app->tts_generation_ || app->aborted_) return;
                app->audio_service_.NotifyMusicTtsFinished();
            });
        });
        vTaskDelete(NULL);
    }, "tts_drain", 3072, context, 2, &tts_drain_task_handle_) != pdPASS) {
        delete context;
        tts_drain_task_handle_ = nullptr;
        ESP_LOGE(TAG, "Failed to create TTS drain task");
        CancelTtsLocked();
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
#if CONFIG_PROTOCOL_TUYA
    tuya_voice_session_requested_ = true;
    tuya_connection_loss_handled_ = false;
#endif
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download", Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG, "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start(); // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER); // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000)); // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    
    if (state == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, wake_word]() {
                ContinueWakeWordInvoke(wake_word);
            });
            return;
        }
        // Channel already opened, continue directly
        ContinueWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
        });
    } else if (state == kDeviceStateListening) {   
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload](){ 
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::HandleTuyaMqttMessage(const std::string& payload) {
    if (payload.empty() || payload.size() > 64 * 1024) return;
    cJSON* root = cJSON_ParseWithLength(payload.data(), payload.size());
    if (!root) {
        ESP_LOGW(TAG, "Ignoring malformed Tuya MQTT JSON message");
        return;
    }

    cJSON* text_root = nullptr;
    const cJSON* packet_type = cJSON_GetObjectItem(root, "packet-type");
    if (cJSON_IsString(packet_type) && strcmp(packet_type->valuestring, "text") == 0) {
        const cJSON* packet_payload = cJSON_GetObjectItem(root, "payload");
        const cJSON* data = cJSON_IsObject(packet_payload)
                                ? cJSON_GetObjectItem(packet_payload, "data") : nullptr;
        if (cJSON_IsString(data) && data->valuestring) {
            text_root = cJSON_ParseWithLength(data->valuestring, strlen(data->valuestring));
        }
    }

    const cJSON* skill_card = SelectTuyaMqttSkillCard(text_root ? text_root : root);

    if (cJSON_IsObject(skill_card)) {
        const cJSON* code = cJSON_GetObjectItem(skill_card, "code");
        ESP_LOGI(TAG, "Tuya MQTT candidate skill code=%s",
                 cJSON_IsString(code) ? code->valuestring : "(missing)");
        const bool accepted = audio_service_.HandleTuyaMusicSkill(skill_card);
        ESP_LOGI(TAG, "Tuya MQTT skill accepted=%d", (int)accepted);
    } else {
        ESP_LOGI(TAG, "Tuya MQTT message has no recognized skill card");
    }

    if (text_root) cJSON_Delete(text_root);
    cJSON_Delete(root);
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
#if CONFIG_PROTOCOL_TUYA
        CancelTuyaConnectionRecovery();
#endif
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
        case kAecOff:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
            break;
        case kAecOnServerSide:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        case kAecOnDeviceSide:
            audio_service_.EnableDeviceAec(true);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) {
    audio_service_.PlaySound(sound);
}

bool Application::UnbindTuyaForWifiReprovisioning() {
    if (!protocol_) {
        ESP_LOGE(TAG, "Cannot unbind Tuya device: protocol is not initialized");
        return false;
    }
    return protocol_->UnbindForWifiReprovisioning();
}

void Application::ResetProtocol() {
    Schedule([this]() {
#if CONFIG_PROTOCOL_TUYA
        CancelTuyaConnectionRecovery();
#endif
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}

#if CONFIG_PROTOCOL_TUYA
void Application::CancelTuyaConnectionRecovery() {
    tuya_recovery_.Cancel();
    tuya_voice_session_requested_ = false;
}

void Application::HandleTuyaConnectionLoss(const std::string& message) {
    if (!protocol_ || tuya_recovery_.Pending() || tuya_connection_loss_handled_) return;
    tuya_connection_loss_handled_ = true;
    const auto state = GetDeviceState();
    const bool resume = tuya_voice_session_requested_ &&
        (state == kDeviceStateListening || state == kDeviceStateSpeaking ||
         state == kDeviceStateConnecting);
    if (resume) {
        tuya_recovery_mode_ = listening_mode_;
        tuya_recovery_.Begin(esp_timer_get_time() / 1000);
    } else {
        CancelTuyaConnectionRecovery();
    }

    // Stop the producer BEFORE waiting for the receive worker to exit.
    audio_service_.EnableVoiceProcessing(false);
    {
        std::lock_guard<std::mutex> lock(tts_mutex_);
        CancelTtsLocked();
    }
    audio_service_.FlushAudioQueues();
    SetDeviceState(kDeviceStateIdle);
    protocol_->CloseAudioChannel(false);
    // An encoder task already in flight may have finished during teardown.
    audio_service_.FlushAudioQueues();
    Alert(Lang::Strings::ERROR, message.c_str(), "circle_xmark");
    if (resume) ESP_LOGW(TAG, "Tuya AI recovery queued (max 5 attempts / 60s)");
}

void Application::CheckTuyaConnectionRecovery() {
    if (!tuya_recovery_.Pending()) return;
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (!protocol_ || !tuya_voice_session_requested_ || GetDeviceState() != kDeviceStateIdle) {
        CancelTuyaConnectionRecovery();
        return;
    }
    if (tuya_recovery_.Expired(now_ms)) {
        ESP_LOGW(TAG, "Tuya AI recovery exhausted; waiting for user invocation");
        CancelTuyaConnectionRecovery();
        Board::GetInstance().GetDisplay()->ShowNotification("Tuya AI reconnect failed");
        return;
    }
    if (!network_available_ || !tuya_recovery_.Due(now_ms)) return;

    tuya_recovery_.Attempt();
    ESP_LOGI(TAG, "Tuya AI reconnect attempt %u/5", tuya_recovery_.Attempts());
    SetDeviceState(kDeviceStateConnecting);
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    if (protocol_->OpenAudioChannel() && protocol_->IsAudioChannelOpened()) {
        tuya_recovery_.Cancel();
        DismissAlert();
        SetListeningMode(tuya_recovery_mode_);
        ESP_LOGI(TAG, "Tuya AI recovery succeeded; listening resumed");
        return;
    }
    audio_service_.EnableVoiceProcessing(false);
    protocol_->CloseAudioChannel(false);
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    audio_service_.FlushAudioQueues();
    SetDeviceState(kDeviceStateIdle);
    const int64_t finished_ms = esp_timer_get_time() / 1000;
    tuya_recovery_.Failed(finished_ms);
    if (tuya_recovery_.Expired(finished_ms)) {
        ESP_LOGW(TAG, "Tuya AI recovery exhausted; waiting for user invocation");
        CancelTuyaConnectionRecovery();
        Board::GetInstance().GetDisplay()->ShowNotification("Tuya AI reconnect failed");
    }
}
#endif
