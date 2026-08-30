/*
  PROMPT DECK - ESP32-S3 Firmware
  ================================
  A macro-pad style device with 4 buttons, a rotary encoder, a potentiometer
  and an OLED display, extended with:
    - WiFi connectivity (credentials stored in flash via Preferences/NVS)
    - A direct HTTPS call to an AI API (e.g. the Anthropic Messages API)
    - A simple newline-delimited text protocol over USB CDC (virtual COM
      port) used to talk to the PC companion app

  REQUIRED ARDUINO IDE SETTINGS (for the USB CDC / serial port to work):
    Tools > USB CDC On Boot: "Enabled"
    Tools > USB Mode: "Hardware CDC and JTAG" (or the CDC option that
                       matches your specific board)

  REQUIRED LIBRARIES (Library Manager):
    - U8g2
    - ArduinoJson (Benoit Blanchon) - this code targets the 6.x API
    - "base64" - shipped as part of the arduino-esp32 core (base64.h /
      the `base64` class). If your core version doesn't include it,
      install a separate library (e.g. "Densaugeo/base64") and adjust
      the base64::encode / base64::decode calls to match its API.

  SERIAL PROTOCOL (always newline-terminated lines, payloads are base64
  encoded so there's never a collision with newlines/special characters
  inside the actual text being sent):

    PC -> ESP:
      SET_WIFI:<ssid>|<password>
      SET_APIKEY:<api_key>
      SET_MODEL:<model_name>
      PROMPT:<base64-encoded text>      (only accepted after a TRIGGER)

    ESP -> PC:
      OK:<message>                      (acknowledges a config command)
      TRIGGER                           (AI button pressed: please send the clipboard)
      RESULT:<base64-encoded AI reply>
      ERROR:<error message>
      STATUS:<info>                     (state of the other 3 buttons / encoder / pot)
*/

#include <Arduino.h>
#include <U8g2lib.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include "base64.h"

// --- PIN ASSIGNMENT ---
const int POT_PIN = 1;
const int BUTTONS[] = {4, 5, 6, 7};
const int ENC_CLK = 10;
const int ENC_DT = 11;
const int ENC_SW = 12;

// OLED display (SPI)
U8G2_SSD1309_128X64_NONAME0_F_4W_SW_SPI u8g2(U8G2_R0, 36, 35, 39, 38, 37);

// Encoder limits
const int ENC_MIN = 0;
const int ENC_MAX = 5;

// Debounce time (ms)
const unsigned long DEBOUNCE_MS = 50;

// --- Core state variables ---
int encoderPos = 0;
int lastClkState;
int potValue = 0;
int potPercent = 0;
String lastButtonPressed = "None";

bool buttonState[4];
bool lastButtonState[4];
unsigned long lastDebounceTime[4] = {0, 0, 0, 0};

// ------------------------------------------------------------------
// AI / WIFI / SERIAL PROTOCOL SECTION
// ------------------------------------------------------------------

Preferences prefs;

String wifiSsid;
String wifiPass;
String apiKey;
String apiModel = "claude-sonnet-4-6"; // adjust to match your API/model

// The first button (index 0, "Button 1") triggers the AI prompt flow.
// The other three (2-4) keep the original status-reporting behaviour.
const int AI_TRIGGER_BUTTON_INDEX = 0;

enum DeviceState {
  STATE_IDLE,
  STATE_WAITING_PROMPT,   // sent TRIGGER, waiting for PROMPT: from the PC
  STATE_CALLING_API       // an HTTPS request is currently in flight
};
DeviceState deviceState = STATE_IDLE;

unsigned long promptWaitStart = 0;
const unsigned long PROMPT_WAIT_TIMEOUT_MS = 15000; // 15s to receive PROMPT

String serialLineBuffer;

// Anthropic Messages API endpoint - change if you use a different provider
const char* API_HOST = "api.anthropic.com";
const char* API_PATH = "/v1/messages";

// ---- Preferences (NVS) load/save ----

void loadConfig() {
  prefs.begin("promptdeck", true);
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  apiKey   = prefs.getString("apikey", "");
  apiModel = prefs.getString("model", apiModel);
  prefs.end();
}

void saveWifiConfig(const String &ssid, const String &pass) {
  prefs.begin("promptdeck", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
  wifiSsid = ssid;
  wifiPass = pass;
}

void saveApiKey(const String &key) {
  prefs.begin("promptdeck", false);
  prefs.putString("apikey", key);
  prefs.end();
  apiKey = key;
}

void saveModel(const String &model) {
  prefs.begin("promptdeck", false);
  prefs.putString("model", model);
  prefs.end();
  apiModel = model;
}

// ---- WiFi ----

void connectWifiIfNeeded() {
  if (wifiSsid.length() == 0) return;
  if (WiFi.status() == WL_CONNECTED) return;

  WiFi.mode(WIFI_STA);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 10000) {
    delay(100);
  }
}

// ---- Display helpers ----

void updateDisplay() {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);

  u8g2.drawStr(0, 10, "PROMPT DECK");
  u8g2.drawHLine(0, 12, 128);

  u8g2.setCursor(0, 25);
  u8g2.print("Pot: "); u8g2.print(potPercent); u8g2.print("%");

  u8g2.setCursor(0, 40);
  u8g2.print("Encoder: "); u8g2.print(encoderPos);

  u8g2.setCursor(0, 55);
  u8g2.print("Last button: "); u8g2.print(lastButtonPressed);

  u8g2.sendBuffer();
}

void showStatusMessage(const String &msg) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);
  u8g2.drawStr(0, 10, "PROMPT DECK");
  u8g2.drawHLine(0, 12, 128);
  u8g2.setCursor(0, 30);
  u8g2.print(msg);
  u8g2.sendBuffer();
}

// ---- Serial status report (for the non-AI buttons, original behaviour with a STATUS: prefix) ----

void sendSerialStatus(int buttonNumber) {
  Serial.print("STATUS:Button:");
  Serial.print(buttonNumber);
  Serial.print(" Encoder:");
  Serial.print(encoderPos);
  Serial.print(" Pot:");
  Serial.print(potPercent);
  Serial.println("%");
}

// ---- AI API call ----

bool callAiApi(const String &promptText, String &resultOut, String &errorOut) {
  connectWifiIfNeeded();
  if (WiFi.status() != WL_CONNECTED) {
    errorOut = "No WiFi connection";
    return false;
  }
  if (apiKey.length() == 0) {
    errorOut = "No API key configured";
    return false;
  }

  WiFiClientSecure client;
  // NOTE: setInsecure() skips server certificate validation. Fine for
  // quick testing, but for production use pin the provider's root CA.
  client.setInsecure();

  HTTPClient https;
  String url = String("https://") + API_HOST + API_PATH;

  if (!https.begin(client, url)) {
    errorOut = "HTTPS begin() failed";
    return false;
  }

  https.addHeader("Content-Type", "application/json");
  https.addHeader("x-api-key", apiKey);
  https.addHeader("anthropic-version", "2023-06-01");

  DynamicJsonDocument reqDoc(4096);
  reqDoc["model"] = apiModel;
  reqDoc["max_tokens"] = 1024;
  JsonArray messages = reqDoc.createNestedArray("messages");
  JsonObject msg = messages.createNestedObject();
  msg["role"] = "user";
  msg["content"] = promptText;

  String reqBody;
  serializeJson(reqDoc, reqBody);

  int httpCode = https.POST(reqBody);

  if (httpCode <= 0) {
    errorOut = "HTTP error: " + String(httpCode);
    https.end();
    return false;
  }

  String respBody = https.getString();
  https.end();

  if (httpCode != 200) {
    errorOut = "API error (" + String(httpCode) + "): " + respBody.substring(0, 150);
    return false;
  }

  DynamicJsonDocument respDoc(8192);
  DeserializationError parseErr = deserializeJson(respDoc, respBody);
  if (parseErr) {
    errorOut = "JSON parse error";
    return false;
  }

  // Anthropic Messages API response shape: content[0].text
  if (respDoc["content"].is<JsonArray>() && respDoc["content"].size() > 0) {
    const char* txt = respDoc["content"][0]["text"];
    if (txt != nullptr) {
      resultOut = String(txt);
      return true;
    }
  }

  errorOut = "Unexpected API response format";
  return false;
}

// ---- Prompt handling (invoked once PROMPT: has been received from the PC) ----

void handlePrompt(const String &promptText) {
  deviceState = STATE_CALLING_API;
  showStatusMessage("Calling API...");

  String result, err;
  bool ok = callAiApi(promptText, result, err);

  if (ok) {
    String b64 = base64::encode(result);
    Serial.print("RESULT:");
    Serial.println(b64);
    showStatusMessage("Done!");
  } else {
    Serial.print("ERROR:");
    Serial.println(err);
    showStatusMessage("Error: " + err);
  }

  delay(1200);
  deviceState = STATE_IDLE;
  updateDisplay();
}

// ---- Incoming serial line handling ----

void processSerialLine(const String &lineIn) {
  String line = lineIn;
  line.trim();
  if (line.length() == 0) return;

  if (line.startsWith("SET_WIFI:")) {
    String rest = line.substring(9);
    int sep = rest.indexOf('|');
    if (sep >= 0) {
      String ssid = rest.substring(0, sep);
      String pass = rest.substring(sep + 1);
      saveWifiConfig(ssid, pass);
      Serial.println("OK:WiFi credentials saved");
      WiFi.disconnect();
      connectWifiIfNeeded();
    } else {
      Serial.println("ERROR:Malformed SET_WIFI command");
    }

  } else if (line.startsWith("SET_APIKEY:")) {
    saveApiKey(line.substring(11));
    Serial.println("OK:API key saved");

  } else if (line.startsWith("SET_MODEL:")) {
    saveModel(line.substring(10));
    Serial.println("OK:Model saved");

  } else if (line.startsWith("PROMPT:")) {
    if (deviceState != STATE_WAITING_PROMPT) {
      Serial.println("ERROR:Not expecting a prompt right now");
      return;
    }
    String b64 = line.substring(7);
    String decoded = base64::decode(b64);
    handlePrompt(decoded);

  } else {
    Serial.println("ERROR:Unknown command");
  }
}

// ------------------------------------------------------------------
// SETUP / LOOP
// ------------------------------------------------------------------

void setup() {
  Serial.begin(115200);

  while (!Serial && millis() < 5000) {
    delay(10);
  }

  Serial.println("ESP32-S3 PROMPT DECK STARTED");

  loadConfig();

  // Initialise inputs
  for (int i = 0; i < 4; i++) {
    pinMode(BUTTONS[i], INPUT_PULLUP);
    lastButtonState[i] = digitalRead(BUTTONS[i]);
    buttonState[i] = lastButtonState[i];
  }
  pinMode(ENC_CLK, INPUT);
  pinMode(ENC_DT, INPUT);
  pinMode(ENC_SW, INPUT_PULLUP);
  lastClkState = digitalRead(ENC_CLK);

  int initialPot = analogRead(POT_PIN);
  potValue = initialPot;
  potPercent = 100 - map(initialPot, 0, 4095, 0, 100);

  u8g2.begin();
  u8g2.setContrast(255);
  updateDisplay();

  // If WiFi credentials are already stored, try to connect at boot
  connectWifiIfNeeded();
}

void loop() {
  bool displayChanged = false;
  int pressedButtonNumber = 0;

  // --- 1. Process incoming serial data (non-blocking, line by line) ---
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') {
      processSerialLine(serialLineBuffer);
      serialLineBuffer = "";
    } else if (c != '\r') {
      serialLineBuffer += c;
    }
  }

  // --- 2. Timeout while waiting for a PROMPT ---
  if (deviceState == STATE_WAITING_PROMPT &&
      millis() - promptWaitStart > PROMPT_WAIT_TIMEOUT_MS) {
    deviceState = STATE_IDLE;
    Serial.println("ERROR:Timeout, no PROMPT received from PC");
    showStatusMessage("Timeout");
    delay(1000);
    updateDisplay();
  }

  // --- 3. Button scanning - rising edge, debounced ---
  for (int i = 0; i < 4; i++) {
    bool reading = digitalRead(BUTTONS[i]);

    if (reading != lastButtonState[i]) {
      lastDebounceTime[i] = millis();
    }

    if ((millis() - lastDebounceTime[i]) > DEBOUNCE_MS) {
      if (reading != buttonState[i]) {
        buttonState[i] = reading;

        if (buttonState[i] == LOW) {
          if (i == AI_TRIGGER_BUTTON_INDEX && deviceState == STATE_IDLE) {
            // AI button: ask the PC for the current clipboard contents
            deviceState = STATE_WAITING_PROMPT;
            promptWaitStart = millis();
            lastButtonPressed = "Button 1 (AI)";
            Serial.println("TRIGGER");
            showStatusMessage("Waiting for text...");
          } else if (i != AI_TRIGGER_BUTTON_INDEX) {
            lastButtonPressed = "Button " + String(i + 1);
            pressedButtonNumber = i + 1;
            displayChanged = true;
          }
        }
      }
    }

    lastButtonState[i] = reading;
  }

  // --- 4. Encoder scanning ---
  int currentClkState = digitalRead(ENC_CLK);
  if (currentClkState != lastClkState && currentClkState == LOW) {
    if (digitalRead(ENC_DT) != currentClkState) {
      encoderPos++;
    } else {
      encoderPos--;
    }

    if (encoderPos < ENC_MIN) encoderPos = ENC_MIN;
    if (encoderPos > ENC_MAX) encoderPos = ENC_MAX;

    displayChanged = true;
  }
  lastClkState = currentClkState;

  // --- 5. Potentiometer scanning ---
  int currentPot = analogRead(POT_PIN);
  int newPercent = 100 - map(currentPot, 0, 4095, 0, 100);

  if (newPercent != potPercent) {
    potValue = currentPot;
    potPercent = newPercent;
    displayChanged = true;
  }

  // --- 6. Refresh the display (only when not busy with an AI call) ---
  if (displayChanged && deviceState == STATE_IDLE) {
    updateDisplay();
  }

  // --- 7. Report status for the non-AI buttons (original behaviour) ---
  if (pressedButtonNumber != 0) {
    sendSerialStatus(pressedButtonNumber);
  }

  delay(5);
}
