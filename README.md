# Android device tree for Meizu Lucky 08 (`mvenus`)

```
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
```

## Device specifications

| Feature | Specification |
| --- | --- |
| Model | Meizu Lucky 08 (`M431Q`) |
| SoC | Qualcomm Snapdragon 7s Gen 2 (SM7435 / `parrot`) |
| Kernel | GKI 5.10 (prebuilt from Flyme 11.0.6.1G) |
| Display | 6.78" 1264×2780 LTPO AMOLED, 60/90/120/144 Hz (ILI7838E) |
| Fingerprint | Optical UDFPS with LHBM |
| Battery | 6000 mAh (5900 mAh rated) |
| SELinux | Enforcing |

## Notes & Known Limitations

- **Bluetooth A2DP hardware offload is disabled** (`ro.bluetooth.a2dp_offload.supported=false`, `persist.bluetooth.a2dp_offload.disabled=true`). Bluetooth audio runs cleanly via the standard AOSP software audio HAL (`bluetooth_audio_policy_configuration_7_0.xml`).
- **VoWiFi (Wi-Fi Calling) is unverified.** QTI IMS and IWLAN components are included, but end-to-end VoWiFi registration has not been confirmed working (VoLTE and 5G/LTE voice & SMS are verified).
- **Recommended display refresh rate:** Keep minimum refresh rate at **60 Hz** (with peak at **120 Hz** or **144 Hz**) so the panel's hardware ADFR (LTPO) drops smoothly down to 20 Hz / 1 Hz on idle without unnecessary 30 Hz DSI mode switches.
