# Tuya Registration-Key Routing Implementation Plan

> **For agentic workers:** REQUIRED: Use superpowers:subagent-driven-development (if subagents available) or superpowers:executing-plans to implement this plan. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Route BLE activation and subsequent IoT traffic through endpoints selected by the App's opaque four-byte registration key, while preserving already-bound ESP32 devices across upgrade.

**Architecture:** The SDK parses `region(2)+token(8)+secret(4)`, queries IoT DNS with the secret as `env`, activates through the returned HTTPS endpoint, and carries that key through new and restored clients. The ESP32 persists the key in `tuya` NVS and distinguishes missing credentials from transient network failures. Legacy NVS without the key continues to use its stored enum `env`; a present invalid key fails closed.

**Tech Stack:** C SDK/CMake/CTest, ESP-IDF C++/NVS, ESP32-S3/`idf.py`.

**Design:** [2026-09-23-tuya-registration-key-routing-design.md](../specs/2026-09-23-tuya-registration-key-routing-design.md)

**Working directories:** SDK `/Users/xiongzhenhua/gitlab/embedded/agentic-kit` (branch `codex/tuya-app-environment`), firmware `/Users/xiongzhenhua/gitlab/embedded/esp32/xiaozhi-esp32` (branch `tuya-protocol`). Preserve their pre-existing dirty files; no cloud unbind or NVS erase.

## Chunk 1: SDK routing

### Task 1: Parse and activate with raw registration key

**Files:** SDK `modules/iot-client/src/iot_on_boarding.c`, `modules/iot-client/src/iot_on_boarding.h`, `modules/iot-client/test/on_boarding_test.c`, `modules/iot-client/test/mock/on_boarding_mock.py`, `modules/iot-client/test/mock/dns_mock.py`.

- [ ] Extend the DNS mock to return `httpsSelfUrl` and `mqttsSelfUrl` from the requested key set, with a test-controlled missing-endpoint response. Add tests for a 14-byte App token such as `AYH73H8u7Apr_0`: activation receives `H73H8u7A`, region AY, raw key `pr_0`; repeat with `da_0` and arbitrary production/private-cloud-shaped four-byte keys. Add malformed-length and bad-byte rejection tests. Verify red with `cmake --build build --target iot_on_boarding_test -j 4 && ctest --test-dir build -R '^iot_on_boarding_test$' --output-on-failure`.
- [ ] Replace existing suffix-to-enum mapping/legacy fallback in the direct BLE path with exact 2/8/4 extraction and bounded raw-key copy. Request both `httpsSelfUrl` and `mqttsSelfUrl` through `iot_dns_url_config` using raw key as `env` before activation; reject missing/malformed/oversized endpoints and never call activation against the legacy host. Forward raw key in the response. Do not change QR/MQTT on-boarding behavior.
- [ ] Re-run targeted test (green); inspect DNS request/activation host assertions and no-secret logging. Update SDK domain vocabulary (`modules/iot-client/CONTEXT.md`) and public changelog if behavior/API changed.

### Task 2: Carry key through clients and fail closed

**Files:** SDK `modules/iot-client/include/iot_client.h`, `modules/iot-client/src/iot_client.c`, `modules/iot-client/src/iot_dp_internal.h`, `modules/iot-client/src/iot_ota.c`, `modules/iot-client/src/iot_atop.c`, `modules/iot-client/test/dns_test.c`, `modules/iot-client/test/iot_session_token_test.c`, relevant `iot_ota_test.c`.

- [ ] Add tests for raw-key DNS request, same-key MQTT/ATOP routing, absent endpoint/error/oversize (no production fallback), reconnect re-resolution, and legacy empty-key behavior. Verify red with targeted CTest binaries.
- [ ] Add `registration_key[5]` to `iot_client_config_t` and `iot_client_t` (and response from Task 1), validate exactly four printable bytes when nonempty, copy it in both on-boarding constructors and `iot_client_init`. For keyed clients, use raw key as DNS `env`; require complete HTTPS and MQTT endpoints before use; prohibit host fallback in every ATOP/OTA/version path. Ensure an already-activated client is still returned with credentials after transient DNS/MQTT failure, then `iot_client_connect` retries DNS first. Keep legacy behavior when key absent.
- [ ] Re-run targeted tests (green), then `cmake --build build -j 4` and serial `ctest --test-dir build --output-on-failure --no-tests=error --timeout 180`. Review both TLS and non-TLS URL selection.

## Chunk 2: ESP32 persistence and startup

### Task 3: Persist and restore key without changing old bindings

**Files:** firmware `main/settings.h`, `main/settings.cc`, `main/protocols/tuya_protocol.cc`, `main/ota.cc`, `tests/test_tuya_registration_key.py` (new host/source-level regression tests if native ESP-IDF harness is unavailable).

- [ ] Add red tests verifying new binding writes the raw key under `reg_key` (not `registration_key`: NVS names max 15 bytes), startup and OTA restore it, missing NVS key uses old `env`, and present invalid/empty key is distinguished from absent and never silently downgraded. Run `python3 -m unittest tests.test_tuya_registration_key -v` (or the repository's existing Python test runner) and observe expected failures.
- [ ] Add an NVS presence query to `Settings` with explicit `ESP_ERR_NVS_NOT_FOUND` handling. New binding stores the raw key as `reg_key` alongside credentials; startup/OTA load it only when present, reject invalid values without clearing local credentials. Keep the existing user edit in `main/ota.cc` restoring enum `env` for legacy devices.
- [ ] Re-run tests (green); inspect all NVS reads/writes and ensure logs do not expose the raw key/token.

### Task 4: Keep bound devices out of provisioning on network failure

**Files:** firmware `main/application.cc`, `main/application.h`, `main/protocols/tuya_protocol.cc`, `main/boards/common/wifi_board.cc`, and the above host tests.

- [ ] Add red tests for stored credentials + transient DNS/MQTT/token failure => no `EnterWifiConfigMode`, credentials retained, delayed retry; no credentials => ordinary provisioning; invalid stored key => local configuration error and no automatic unbind.
- [ ] Separate missing-credentials from connected-but-unavailable state. On transient startup failure, schedule a bounded retry on the application task rather than returning into BLE setup; ensure existing MQTT pump and token fetch do not race. A bound device's Wi-Fi timeout must retain its saved SSIDs and let the station continue its scan/reconnect loop; only unbound first pairing keeps the old clear-and-BLE timeout. Synchronize `protocol_` replacement/use against manual long-press unbind and reset, so the retry task cannot destroy a protocol in use.
- [ ] Re-run host tests and check retry path for no unbounded immediate loop. Use serial logs to distinguish retry from activation failure.

## Chunk 3: Integration and device verification

### Task 5: Build and flash the intended board

**Files:** firmware build artefacts only.

- [ ] Confirm SDK checkout and CMake override point to `/Users/xiongzhenhua/gitlab/embedded/agentic-kit`; inspect `git diff --check` and run full SDK suite.
- [ ] Load local ESP-IDF environment, identify the attached ESP32-S3 port and configured Lichuang board/flash size, then run `idf.py build` (preserving existing `sdkconfig`).
- [ ] The user explicitly requested flashing this build. Flash only the confirmed serial port with `idf.py -p <confirmed-port> flash`; **do not** run `erase_flash`, `erase_region`, `tuya-auth-flash`, or clear NVS. Observe boot logs for NVS restore or BLE mode and report actual result; cloud environment confirmation requires App pairing/log evidence.
- [ ] Report exact source revisions, test counts, build result, flashed port, and whether the board booted. Do not claim pre-production routing is verified until a fresh App pairing demonstrates raw `pr_0` DNS and returned pre-production endpoints.

## Review checkpoints

After each chunk, review against the design, run the listed tests, and inspect the diff for secret exposure, automatic unbind, and unintended changes to QR or legacy devices. Do not commit unrelated user changes. If an operation outside the writable workspace is blocked, request the required file-system approval; do not silently change a different copy of the SDK.
