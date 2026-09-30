#ifndef TUYA_REGISTRATION_KEY_H
#define TUYA_REGISTRATION_KEY_H

#include "settings.h"

#include <cstring>
#include <string>

enum class TuyaRegistrationKeyStatus { kMissing, kValid, kInvalid, kReadError };

// A missing key denotes pre-migration NVS and intentionally keeps enum env.
// Every other unsuccessful read fails closed; never replace it with PROD.
inline TuyaRegistrationKeyStatus LoadTuyaRegistrationKey(Settings& settings, char (&out)[5]) {
    std::memset(out, 0, sizeof(out));
    std::string key;
    esp_err_t err = settings.GetStringStatus("reg_key", key, 4);
    if (err == ESP_ERR_NVS_NOT_FOUND) return TuyaRegistrationKeyStatus::kMissing;
    if (err == ESP_ERR_NVS_INVALID_LENGTH) return TuyaRegistrationKeyStatus::kInvalid;
    if (err != ESP_OK) return TuyaRegistrationKeyStatus::kReadError;
    if (key.size() != 4) return TuyaRegistrationKeyStatus::kInvalid;
    for (unsigned char byte : key) {
        if (byte < 0x21 || byte > 0x7e) return TuyaRegistrationKeyStatus::kInvalid;
    }
    std::memcpy(out, key.data(), 4);
    return TuyaRegistrationKeyStatus::kValid;
}

#endif
