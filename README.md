# Prompt Deck

A custom ESP32-S3 macro keypad that turns a highlighted piece of text into
an AI-generated reply — end to end, without a laptop-side "AI app" doing
the heavy lifting. The board itself makes the API call over its own WiFi
connection; the PC's only job is to move text to and from the clipboard.

![status](https://img.shields.io/badge/status-active--development-blue)
![platform](https://img.shields.io/badge/platform-ESP32--S3-orange)

## Overview

Prompt Deck is a small desk-side controller built around an **ESP32-S3**:
4 buttons, a rotary encoder, a potentiometer, and a 128x64 OLED status
display. It connects to a PC over USB as a **virtual serial port (CDC)**.

The interesting part is the AI button. Press it, and:

1. The firmware sends `TRIGGER` over the serial link.
2. A small companion app on the PC copies whatever text is currently
   selected, and sends it back to the device as a base64-encoded string.
3. **The ESP32 itself** — not the PC — opens an HTTPS connection over its
   own WiFi radio and calls an AI API (currently wired up for the
   Anthropic Messages API) with that text as the prompt.
4. The reply comes back over serial, and the companion app pastes it over
   the original selection.

The PC never touches the network for this — it's purely a clipboard bridge
between "what's selected" and "what the microcontroller heard back from
the API." Everything else (the other 3 buttons, the encoder, the
potentiometer, the OLED readout) works as a regular status-reporting
macro pad, independent of the AI flow.

## Why this project

This started as a way to explore what's actually necessary to give a
standalone microcontroller its own outbound AI capability, instead of
treating it as a dumb HID peripheral that leans entirely on host software.
It touches a few different layers that made it a good portfolio piece:

- **Embedded firmware**: debounced input handling, a rotary encoder, an
  SPI OLED display, and a small state machine (idle / waiting-for-prompt
  / calling-API) that keeps the UI responsive while a blocking HTTPS
  request is in flight.
- **Networking on a microcontroller**: WiFi credential storage in flash
  (NVS/Preferences), TLS, and building/parsing JSON payloads for a real
  third-party HTTP API from an 8/16-bit-adjacent embedded context.
- **Host/device protocol design**: a minimal, framing-safe serial
  protocol (base64 payloads over newline-delimited lines) that avoids the
  usual headaches of binary framing over a text-oriented CDC link.
- **Cross-platform companion tooling**: a lightweight Python/Tkinter app
  that runs unmodified on Windows and macOS, using the OS clipboard and
  simulated keystrokes as the "API" between the device and whatever
  application currently has focus.

## Hardware

| Component            | Notes                                      |
|-----------------------|--------------------------------------------|
| MCU                   | ESP32-S3 (native USB, WiFi)                |
| Display               | SSD1309 128x64 OLED, SPI                   |
| Buttons               | 4x momentary, active-low with `INPUT_PULLUP` |
| Rotary encoder        | Standard quadrature encoder + push button  |
| Potentiometer         | Analog input, 0–100% mapped                |

### Pinout

| Signal        | GPIO |
|---------------|------|
| Potentiometer | 1    |
| Button 1 (AI trigger) | 4 |
| Button 2      | 5    |
| Button 3      | 6    |
| Button 4      | 7    |
| Encoder CLK   | 10   |
| Encoder DT    | 11   |
| Encoder SW    | 12   |
| OLED (4-wire SPI) | 35, 36, 37, 38, 39 |

## Firmware setup

1. Install these libraries via the Arduino Library Manager:
   - **U8g2**
   - **ArduinoJson** (6.x API — this code was written against ArduinoJson 6)
   - `base64.h` ships with the arduino-esp32 core. If your installed core
     version doesn't include it, install a standalone alternative (e.g.
     "Densaugeo/base64") and adjust the `base64::encode` / `base64::decode`
     calls to match its API.
2. In **Tools**, set:
   - **USB CDC On Boot: Enabled** — required for the virtual COM port to
     show up on the host.
   - **USB Mode**: whichever CDC-capable mode matches your specific board.
3. Flash `firmware/prompt_deck_firmware.ino`.
4. `API_HOST` / `API_PATH` near the top of the file point at the
   Anthropic Messages API by default. Swapping providers means updating
   those constants plus the request/response handling inside `callAiApi()`.
5. `client.setInsecure()` skips TLS certificate validation — convenient
   for bring-up, but a pinned root CA is the right call before relying on
   this outside a bench setup.

## Serial protocol

Every line is newline-terminated; every payload is base64-encoded, which
sidesteps any risk of literal newlines or control characters inside the
actual text colliding with the line-based framing.

```
PC -> ESP:
  SET_WIFI:<ssid>|<password>
  SET_APIKEY:<api_key>
  SET_MODEL:<model_name>
  PROMPT:<base64 text>          (only accepted while waiting for a prompt)

ESP -> PC:
  OK:<message>                  (config command acknowledged)
  TRIGGER                       (AI button pressed — please send the clipboard)
  RESULT:<base64 AI reply>
  ERROR:<error message>
  STATUS:<info>                 (state of buttons 2-4 / encoder / potentiometer)
```

## Companion app

The firmware only needs *something* on the other end of the serial port
that can hand it clipboard text and act on the reply — it doesn't care
whether that's a GUI app, a CLI script, or a test harness. A minimal
cross-platform (Windows/macOS) reference implementation, built with
Python/Tkinter/pyserial/pyperclip/pynput, is available on request /
in a companion repo.

## Possible next steps

- Pin the API provider's root CA instead of `setInsecure()`.
- Non-blocking HTTPS call so the encoder/potentiometer stay fully live
  during an API request instead of pausing display updates.
- Per-button configurable prompt templates (e.g. "translate", "fix
  grammar", "summarize") stored in NVS, selectable via the rotary encoder.
- Visual/LED feedback for request-in-flight and error states.

## License

MIT — see `LICENSE`.
