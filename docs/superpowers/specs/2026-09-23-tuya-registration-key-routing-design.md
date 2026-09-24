# Tuya registration-key routing

## Goal

Make App-directed Tuya activation and subsequent IoT connections use the opaque
`secret` from the App's `region(2) + token(8) + secret(4)` authToken.
The device must not classify or map `pr_0`, `da_0`, production's variable key,
or a private-cloud key into a fixed environment enum. An already activated
device must remain bound and connected after upgrading this firmware.

## Chosen design

The IoT client exposes a distinct, bounded `registration_key` value (up to four
bytes plus NUL), separate from the device's `secret_key` and `authkey`. Direct
BLE on-boarding splits the authToken at fixed offsets and retains this key
verbatim. Accept exactly 14 bytes: two region bytes, eight activation-token
bytes, and four secret bytes. Reject other lengths and nonprintable bytes
before network activation. C-string transport cannot contain an embedded NUL;
bounded callers must reject truncation. Do not interpret the key's spelling.

Before activation, the SDK queries IoT DNS with the region and the exact
registration key, requesting `httpsSelfUrl` and `mqttsSelfUrl` as TuyaOpen does.
The returned HTTPS endpoint is used for activation. The activated client keeps
the same key and resolves its subsequent MQTT and ATOP endpoints using it.
For a keyed client, DNS errors, malformed/oversized DNS responses, and missing
required endpoints must never fall back to a hard-coded region/production host
in activation, MQTT, ATOP, or OTA paths. No cloud activation is attempted if
pre-activation DNS fails. The SDK's existing `iot_env_t` remains for callers
that have no App registration key and for pre-existing stored credentials.

If activation succeeds but post-activation DNS or MQTT connection fails, return
a valid disconnected client carrying the new device credentials and
registration key, so the application persists them. The ordinary reconnect
loop retries keyed DNS resolution before MQTT connection. Likewise, startup
with persisted keyed credentials returns a disconnected client on transient
DNS/MQTT failure and retries later; it must not enter BLE re-provisioning,
unbind, or erase credentials. ATOP and OTA report a retryable failure while no
keyed HTTPS endpoint is available.

The ESP32 startup path must distinguish missing credentials (pairing needed)
from a network/ATOP failure with stored credentials (still bound). In the
latter case `TuyaProtocol::Start`/`Application::ActivationTask` keep the device
in a retryable, non-provisioning state and schedule another token/start attempt
after a bounded delay. They must not call `EnterWifiConfigMode` merely because
DNS, MQTT, or token fetch failed. The existing manual long-press reprovisioning
path remains unchanged.
If stored credentials exist but a present registration key is invalid, startup
keeps the credentials and reports a local configuration error without automatic
provisioning, unbind, or production fallback. Only an explicit user-initiated
reprovisioning action may replace that record.

On success, the ESP32 application stores `registration_key` under the NVS key
`reg_key` (ESP-IDF NVS key names are limited to 15 bytes), beside the device
credentials in the `tuya` NVS namespace. Both its normal startup client and
temporary OTA-check client load and pass the value back to the SDK. Distinguish
an absent NVS key from a present but empty, truncated, or invalid one. Only an
absent key uses the existing `env` field and existing endpoint behavior; a
present invalid value fails closed and is not treated as production. Older NVS
records therefore remain bound without unbind or re-provisioning. No flash/NVS
erase or cloud unbind is part of the migration.

## Scope and alternatives

- Chosen: opaque key and DNS-based endpoint discovery in the SDK; persistence
  plus startup failure classification/retry in the ESP32 application. This is
  portable to other chipsets.
- Rejected: mapping known keys such as `pr_0` to `PRE`; it cannot represent
  production's variable keys or private-cloud destinations.
- Rejected: resolving endpoints only in the ESP32 firmware; it duplicates
  protocol logic across hardware ports and leaves SDK on-boarding inconsistent.

The QR/MQTT activation path is outside this change: its App environment arrives
after the initial MQTT subscription and requires separate routing design. Its
existing behavior and direct-client initialization without a registration key
remain supported. This change does not alter BLE transport, Wi-Fi credentials,
cloud unbind, or RTC behavior.

## Verification

Write failing SDK tests first for fixed-offset extraction and unmodified DNS
requests with `pr_0`, `da_0`, an arbitrary four-byte production key, and a
four-byte private-cloud-shaped key. Assert activation HTTPS and subsequent
MQTT/ATOP use endpoints from the same DNS key. Add rejection tests for malformed
authTokens, absent/malformed DNS endpoints, initial and reconnect DNS failures,
and post-activation connection failure preserving credentials. Add compatibility
tests for a client without a registration key; verify QR remains unchanged.

Build and run the serial SDK test suite, then compile the ESP32-S3 firmware
against the local SDK checkout. Confirm by source-level or host-side tests that
both startup and OTA clients restore the NVS value, that older NVS records
fall back to `env`, and that present-invalid keys fail closed. Device flashing
and cloud re-provisioning require a separate user request. The user has now
explicitly requested flashing this build; flashing must preserve NVS and must
not automatically re-provision or unbind the device.
