// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Which connected device a `device` text means: the names Windows shows, '|' between them, the text, and the position of
// the device meant, -1 for none. The recorder (tests/test_endpoint_lookup.cpp) and the settings page
// (tools/tests/test_webui_audio_devices.py reads the same lines) answer every case alike, or the page would name one
// device while another is recorded.

// clang-format off
CE_DEVICE_CASE("Speakers (Card)|Microphone (2- USB Mic)|TV (HDMI)|TV (HDMI)", "speakers (card)", 0)
CE_DEVICE_CASE("Speakers (Card)|Microphone (2- USB Mic)|TV (HDMI)|TV (HDMI)", "Microphone (USB Mic)", 1)
CE_DEVICE_CASE("Speakers (Card)|Microphone (2- USB Mic)|TV (HDMI)|TV (HDMI)", "Microphone (3- USB Mic)", 1)
CE_DEVICE_CASE("Speakers (Card)|Microphone (2- USB Mic)|TV (HDMI)|TV (HDMI)", "TV (HDMI)", 2)
CE_DEVICE_CASE("Speakers (Card)|Microphone (2- USB Mic)|TV (HDMI)|TV (HDMI)", "Headset", -1)
CE_DEVICE_CASE("Mic (2- USB)|Mic (3- USB)", "Mic (USB)", -1)
CE_DEVICE_CASE("Mic (2- USB)|Mic (USB)", "Mic (USB)", 1)
CE_DEVICE_CASE("Speakers (2 in 1)|Speakers (3 in 1)", "Speakers (1 in 1)", -1)
CE_DEVICE_CASE("Speakers (- x)", "Speakers (2- - x)", 0)
CE_DEVICE_CASE("Speakers (12- Card) (2- B)", "Speakers (Card) (2- B)", 0)
CE_DEVICE_CASE("Speakers (Card) (B)", "Speakers (Card) (2- B)", -1)
// clang-format on
