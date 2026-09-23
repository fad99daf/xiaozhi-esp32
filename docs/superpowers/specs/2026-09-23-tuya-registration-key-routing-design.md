# Tuya registration-key routing

## Goal

Make App-directed Tuya activation and subsequent IoT connections use the opaque
four-byte `secret` from the App's `region(2) + token(8) + secret(4)` authToken.
The device must not classify or map `pr_0`, `da_0`, production's variable key,
or a private-cloud key into a fixed environment enum. An already activated
device must remain bound and connected after upgrading this firmware.

## Chosen design

The IoT client exposes a distinct, bounded `registration_key` value (four bytes
plus NUL), separate from the device's `secret_key` and `authkey`. Direct BLE
on-boarding splits the authToken at fixed offsets and retains this key verbatim.
The QR/MQTT activation path retains the App-provided `env` value verbatim when
present. Neither path interprets the key's spelling.

Before activation, the SDK queries IoT DNS with the region and the exact
registration key, requesting `httpsSelfUrl` and `mqttsSelfUrl` as TuyaOpen does.
The returned HTTPS endpoint is used for activation. The activated client keeps
the same key and resolves its subsequent MQTT and ATOP endpoints using it.
DNS failure or a missing required endpoint fails that path; it must never
silently select production. The SDK's existing `iot_env_t` remains for callers
that have no App registration key and for pre-existing stored credentials.

On success, the ESP32 application stores `registration_key` beside the device
credentials in the `tuya` NVS namespace. Both its normal startup client and
temporary OTA-check client load and pass the value back to the SDK. An older
NVS record without it uses the existing `env` field and existing endpoint
behavior, without requiring unbind or re-provisioning. No flash/NVS erase or
cloud unbind is part of the migration.

## Scope and alternatives

- Chosen: opaque key and DNS-based endpoint discovery in the SDK, with only
  persistence in the ESP32 application. This is portable to other chipsets.
- Rejected: mapping known keys such as `pr_0` to `PRE`; it cannot represent
  production's variable keys or private-cloud destinations.
- Rejected: resolving endpoints only in the ESP32 firmware; it duplicates
  protocol logic across hardware ports and leaves SDK on-boarding inconsistent.

The existing QR request's explicit `iot_env_t` fallback and direct-client
initialization without a registration key remain supported. This change does
not alter BLE transport, Wi-Fi credentials, cloud unbind, or RTC behavior.

## Verification

Write failing SDK tests first for fixed-offset extraction and unmodified DNS
requests with `pr_0`, `da_0`, an arbitrary four-byte production key, and a
four-byte private-cloud-shaped key. Assert activation HTTPS and subsequent
MQTT/ATOP use endpoints from the same DNS key. Add rejection tests for malformed
authTokens and absent DNS endpoints, plus compatibility tests for a client
without a registration key. Verify QR forwarding separately.

Build and run the serial SDK test suite, then compile the ESP32-S3 firmware
against the local SDK checkout. Confirm by source-level or host-side tests that
both startup and OTA clients restore the NVS value, and that older NVS records
fall back to `env`. Device flashing and cloud re-provisioning require a separate
user request.
