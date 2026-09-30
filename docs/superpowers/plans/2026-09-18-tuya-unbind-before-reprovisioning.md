# Tuya Unbind Before Reprovisioning Implementation Plan

> **For agentic workers:** REQUIRED: Use superpowers:subagent-driven-development (if subagents available) or superpowers:executing-plans to implement this plan. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Remove the device's current Tuya App binding before erasing local credentials to enter BLE Wi-Fi provisioning.

**Architecture:** `WifiBoard::EnterWifiConfigMode()` delegates the reset decision to `Application`, which routes it to the active `TuyaProtocol`. The protocol serializes access to the IoT client by stopping its MQTT pump, calls `iot_client_reset(..., IOT_RESET_UNBIND_ONLY)`, and only reports success after the cloud confirms removal. The board clears NVS and saved Wi-Fi only on that success; a first-boot device without local Tuya credentials may enter provisioning directly.

**Tech Stack:** ESP-IDF, FreeRTOS, Tuya agent-kit IoT client, Python `unittest` source-level regression tests.

---

## Chunk 1: Protocol reset contract

### Task 1: Add a failing regression test for ordered cloud/local reset

**Files:**
- Modify: `tests/test_wifi_ssid_bounds.py`
- Modify: `main/protocols/tuya_protocol.h`
- Modify: `main/protocols/tuya_protocol.cc`

- [x] **Step 1: Write the failing test**

Assert that the Tuya protocol exposes a re-provisioning reset method, calls `iot_client_reset` with `IOT_RESET_UNBIND_ONLY`, and only reaches the local wipe callback after an `OPRT_OK` result.

- [x] **Step 2: Run the focused test to verify it fails**

Run: `python3 -m unittest tests/test_wifi_ssid_bounds.py -v`

Expected: FAIL because no protocol method performs a device-initiated unbind.

- [x] **Step 3: Implement the smallest protocol method**

Add a protocol method that stops the MQTT pump, closes the AI audio channel, invokes `iot_client_reset(iot_client_, IOT_RESET_UNBIND_ONLY, ...)`, sets `iot_client_` to null only after success, and reports failure without local credential erasure.

- [x] **Step 4: Run the focused test to verify it passes**

Run: `python3 -m unittest tests/test_wifi_ssid_bounds.py -v`

Expected: PASS.

## Chunk 2: Wiring and device behavior

### Task 2: Gate local provisioning reset on the cloud result

**Files:**
- Modify: `main/application.h`
- Modify: `main/application.cc`
- Modify: `main/boards/common/wifi_board.cc`
- Modify: `tests/test_wifi_ssid_bounds.py`

- [x] **Step 1: Write the failing test**

Assert that the BLE provisioning path calls the application-owned reset routine before `Settings("tuya", true).EraseAll()` and `SsidManager::Clear()`, and that reset failure returns without either local wipe.

- [x] **Step 2: Run the focused test to verify it fails**

Run: `python3 -m unittest tests/test_wifi_ssid_bounds.py -v`

Expected: FAIL because `WifiBoard` currently wipes local state directly.

- [x] **Step 3: Implement the smallest integration**

Expose an application method that calls the active Tuya protocol's reset method. In the BLE provisioning branch, preserve direct entry for a never-activated device; otherwise abort the reset and notify the user when the cloud reset cannot be completed. On success, wipe NVS and Wi-Fi, display the provisioning notification, and restart.

- [x] **Step 4: Run regression tests and compile**

Run: `python3 -m unittest tests/test_wifi_ssid_bounds.py -v`

Run: `/Users/xiongzhenhua/.espressif/python_env/idf5.5_py3.12_env/bin/python /Users/xiongzhenhua/esp/esp-idf/tools/idf.py build`

Expected: every focused test passes and the firmware build exits 0.
