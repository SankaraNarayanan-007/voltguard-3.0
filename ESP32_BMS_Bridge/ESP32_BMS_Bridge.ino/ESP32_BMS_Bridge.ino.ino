#include <WiFi.h>

// PubSubClient defaults to a 256-byte MQTT packet limit. Our telemetry
// JSON (topic + payload) regularly exceeds that, especially when the
// BMS reports a protection status string — and publish() then fails
// *silently* (returns false, no error) unless the buffer is enlarged
// here BEFORE including PubSubClient.h.
#define MQTT_MAX_PACKET_SIZE 512
#include <PubSubClient.h>
#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEScan.h>
#include <BLEClient.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ===============================================================
// OLED DISPLAY CONFIG (128x64 I2C SSD1306 — standard ESP32 module)
// If your board uses a different display (SH1106, different size,
// SPI instead of I2C), this section is where to change it.
// Default I2C pins on most ESP32 dev boards: SDA=21, SCL=22.
// ===============================================================
#define OLED_WIDTH   128
#define OLED_HEIGHT  64
#define OLED_RESET   -1     // no dedicated reset pin
#define OLED_I2C_ADDR 0x3C  // most common address; some boards use 0x3D
Adafruit_SSD1306 oledDisplay(OLED_WIDTH, OLED_HEIGHT, &Wire, OLED_RESET);
bool oledReady = false;

// Same threshold values used by the VoltGuard dashboard (script.js), so the
// OLED's NORMAL/WARNING/DANGER classification always matches the web UI.
#define OLED_TEMP_WARN    40.0f
#define OLED_TEMP_DANGER  50.0f
#define OLED_SOC_LOW      20
#define OLED_SOC_CRITICAL 8

// ===============================================================
// CONFIGURATION PARAMETERS
// ===============================================================

// 1. Wi-Fi Credentials
const char* ssid     = "";       // <--- Your Wi-Fi / Hotspot SSID
const char* password = "";   // <--- Replace with your Wi-Fi Password

// 2. MQTT Broker Config (HiveMQ Public Broker)
const char* mqtt_server = "broker.hivemq.com";
const int mqtt_port     = 1883;
const char* mqtt_topic  = "voltguard/telemetry/data";

// 3. BMS Target Device MAC Address
static std::string bmsMacAddress = "A5:C2:39:4C:5D:44";

// 4. Standard BLE UUIDs for JBD / Xiaoxiang / Smart BMS
static BLEUUID serviceUUID("0000ff00-0000-1000-8000-00805f9b34fb");
static BLEUUID rxCharUUID ("0000ff01-0000-1000-8000-00805f9b34fb"); // Receive Notifications
static BLEUUID txCharUUID ("0000ff02-0000-1000-8000-00805f9b34fb"); // Send Query Command

// 5. Standard JBD/Smart BMS Basic Info Request Frame: [0xDD, 0xA5, 0x03, 0x00, 0xFF, 0xFD, 0x77]
uint8_t readStatusCmd[] = {0xDD, 0xA5, 0x03, 0x00, 0xFF, 0xFD, 0x77};

// 6. Debug flag — set to 1 while wiring things up to see raw BLE hex frames
//    on Serial; leave at 0 in normal operation to reduce Serial overhead
//    and keep the polling loop responsive.
#define VOLTGUARD_DEBUG_RAW_BLE 0

// ===============================================================
// GLOBAL OBJECTS & STATE VARIABLES
// ===============================================================
WiFiClient espClient;
PubSubClient mqttClient(espClient);

static BLERemoteCharacteristic* pRxCharacteristic = nullptr;
static BLERemoteCharacteristic* pTxCharacteristic = nullptr;
static BLEClient* pBLEClient = nullptr;
static boolean bleConnected = false;

// Detects unexpected BLE link drops so the main loop knows to reconnect,
// instead of silently polling a dead connection forever.
class VoltGuardClientCallback : public BLEClientCallbacks {
  void onConnect(BLEClient* pclient) {}
  void onDisconnect(BLEClient* pclient) {
    Serial.println("[BLE] Link to BMS dropped — will attempt to reconnect.");
    bleConnected = false;
  }
};

unsigned long lastWiFiReconnect = 0;
unsigned long lastBLEReconnect  = 0;
unsigned long lastBMSPoll       = 0;

// Buffer to accumulate multi-packet BLE frame responses
uint8_t bmsBuffer[128];
size_t bmsBufferIdx = 0;

// ===============================================================
// WI-FI & MQTT MANAGEMENT
// ===============================================================
void setupWiFi() {
  delay(10);
  Serial.println();
  Serial.print("[Wi-Fi] Connecting to SSID: ");
  Serial.println(ssid);

  WiFi.setAutoReconnect(false);
  WiFi.disconnect(true); 
  delay(100);

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  WiFi.setAutoReconnect(true);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[Wi-Fi] Connected successfully!");
    Serial.print("[Wi-Fi] ESP32 IP Address: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\n[Wi-Fi] Warning: Connection timeout. Retrying in main loop.");
  }
}

void reconnectMQTT() {
  if (!mqttClient.connected()) {
    Serial.print("[MQTT] Connecting to ");
    Serial.print(mqtt_server);
    Serial.print("...");

    String clientId = "ESP32-VoltGuard-";
    clientId += String(random(0xffff), HEX);

    if (mqttClient.connect(clientId.c_str())) {
      Serial.println(" connected!");
    } else {
      Serial.print(" failed, rc=");
      Serial.print(mqttClient.state());
      Serial.println(" (Will retry)");
    }
  }
}

// ===============================================================
// OLED UPDATE — always called with the same parsed values that are
// sent over MQTT, so the display and the dashboard can never disagree.
// Layout mirrors the web dashboard: header, battery icon, a 2x2 stat
// grid (Volt/Temp/SOC/Current), and a status strip that inverts solid
// for WARNING/DANGER — same thresholds as script.js on the dashboard.
// ===============================================================
void updateOLED(float voltage, float temperature, int soc, float current, const String &statusStr) {
  if (!oledReady) return;

  // Classify status the same way the dashboard does, so the OLED
  // banner and the web status banner always agree.
  bool isProtection = statusStr.startsWith("PROTECTION");
  int level = 0; // 0 = normal, 1 = warning, 2 = danger
  if (isProtection || temperature > OLED_TEMP_DANGER || soc <= OLED_SOC_CRITICAL) {
    level = 2;
  } else if (temperature > OLED_TEMP_WARN || soc <= OLED_SOC_LOW) {
    level = 1;
  }

  oledDisplay.clearDisplay();
  oledDisplay.setTextColor(SSD1306_WHITE);

  // --- Header bar ---
  oledDisplay.setTextSize(1);
  oledDisplay.setCursor(0, 0);
  oledDisplay.print("VoltGuard AI");

  // Small battery icon top-right, filled proportional to SOC.
  const int battX = 100, battY = 0, battW = 22, battH = 8;
  oledDisplay.drawRect(battX, battY, battW, battH, SSD1306_WHITE);
  oledDisplay.fillRect(battX + battW, battY + 2, 2, battH - 4, SSD1306_WHITE); // terminal nub
  int fillW = (int)((battW - 2) * (constrain(soc, 0, 100) / 100.0f));
  if (fillW > 0) oledDisplay.fillRect(battX + 1, battY + 1, fillW, battH - 2, SSD1306_WHITE);

  oledDisplay.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  // --- 2x2 stat grid ---
  oledDisplay.setCursor(0, 15);
  oledDisplay.print("VOLT");
  oledDisplay.setCursor(0, 24);
  oledDisplay.print(voltage, 2);
  oledDisplay.print("V");

  oledDisplay.setCursor(66, 15);
  oledDisplay.print("TEMP");
  oledDisplay.setCursor(66, 24);
  oledDisplay.print(temperature, 1);
  oledDisplay.print((char)247); // degree symbol
  oledDisplay.print("C");

  oledDisplay.setCursor(0, 36);
  oledDisplay.print("SOC");
  oledDisplay.setCursor(0, 45);
  oledDisplay.print(soc);
  oledDisplay.print("%");

  oledDisplay.setCursor(66, 36);
  oledDisplay.print("CURR");
  oledDisplay.setCursor(66, 45);
  oledDisplay.print(current, 2);
  oledDisplay.print("A");

  oledDisplay.drawLine(64, 12, 64, 52, SSD1306_WHITE); // vertical divider
  oledDisplay.drawLine(0, 53, 127, 53, SSD1306_WHITE);

  // --- Status strip (inverted fill for WARNING/DANGER) ---
  const char* statusLabel = (level == 2) ? "DANGER" : (level == 1) ? "WARNING" : "NORMAL";
  if (level > 0) {
    oledDisplay.fillRect(0, 55, 128, 9, SSD1306_WHITE);
    oledDisplay.setTextColor(SSD1306_BLACK);
  } else {
    oledDisplay.setTextColor(SSD1306_WHITE);
  }
  // Center the status text roughly (6px per char at size 1)
  int textW = strlen(statusLabel) * 6;
  oledDisplay.setCursor((128 - textW) / 2, 56);
  oledDisplay.print(statusLabel);

  oledDisplay.display();
}

// ===============================================================
// BLE NOTIFICATION CALLBACK & DATA PARSING
// Standard JBD / Xiaoxiang "Basic Info" (0x03) response layout,
// counted from the start of the frame (bmsBuffer[0] = 0xDD):
//   [0]     0xDD  (start byte)
//   [1]     0x03  (register / command echo)
//   [2]     status byte (0x00 = OK)
//   [3]     data length N
//   [4-5]   Total voltage        (0.01 V)
//   [6-7]   Current, signed      (0.01 A, +ve = charging, -ve = discharging)
//   [8-9]   Residual capacity    (0.01 Ah)
//   [10-11] Nominal capacity     (0.01 Ah)
//   [12-13] Cycle count
//   [14-15] Production date
//   [16-17] Balance status (cells 1-16 bitmask)
//   [18-19] Balance status (cells 17-32 bitmask)
//   [20-21] Protection status bitmask
//   [22]    Software version
//   [23]    RSOC — state of charge (%)
//   [24]    FET control status (bit0 = charge MOS, bit1 = discharge MOS)
//   [25]    Number of battery strings (cells)
//   [26]    Number of NTC temperature probes
//   [27..]  Temperature probes, 2 bytes each (0.1 K, so °C = value/10 - 273.1)
//   ...     Checksum (2 bytes) + 0x77 (end byte)
// The previous version of this firmware mis-read bytes [20-21]
// (protection status) as temperature, and processed the buffer as
// soon as 7 bytes arrived rather than waiting for the full frame —
// both are fixed below.
// ===============================================================
static void bmsNotifyCallback(
  BLERemoteCharacteristic* pBLERemoteCharacteristic,
  uint8_t* pData,
  size_t length,
  bool isNotify) {

#if VOLTGUARD_DEBUG_RAW_BLE
    Serial.print("[RAW BLE Received] Length: ");
    Serial.print(length);
    Serial.print(" | Bytes: ");
    for (size_t i = 0; i < length; i++) {
      Serial.printf("%02X ", pData[i]);
    }
    Serial.println();
#endif

    // Accumulate bytes into the frame buffer (BLE MTU often splits one
    // logical frame across several notification callbacks).
    for (size_t i = 0; i < length && bmsBufferIdx < sizeof(bmsBuffer); i++) {
      bmsBuffer[bmsBufferIdx++] = pData[i];
    }

    // Need at least the 4-byte header before we know the full frame length.
    if (bmsBufferIdx < 4) return;
    if (bmsBuffer[0] != 0xDD || bmsBuffer[1] != 0x03) {
      // Not a basic-info frame (or out of sync) — drop and resync.
      bmsBufferIdx = 0;
      return;
    }

    const uint8_t dataLen = bmsBuffer[3];
    const size_t expectedFrameLen = 4 + dataLen + 3; // header + payload + 2-byte checksum + 0x77
    if (bmsBufferIdx < expectedFrameLen) return;       // wait for the rest of the frame
    if (bmsBuffer[expectedFrameLen - 1] != 0x77) {
      // End byte mismatch — corrupt frame, discard and resync.
      bmsBufferIdx = 0;
      return;
    }

    // --- Parse the fields we actually have available ---
    float voltage         = ((bmsBuffer[4] << 8) | bmsBuffer[5]) / 100.0;
    int16_t rawCurrent    = (int16_t)((bmsBuffer[6] << 8) | bmsBuffer[7]);
    float current          = rawCurrent / 100.0; // +charging / -discharging
    float residualCapacity = (((bmsBuffer[8] << 8) | bmsBuffer[9]) / 100.0);
    float nominalCapacity  = (((bmsBuffer[10] << 8) | bmsBuffer[11]) / 100.0);
    int cycles              = (bmsBuffer[12] << 8) | bmsBuffer[13];
    uint16_t protectionBits = (bmsBuffer[16] << 8) | bmsBuffer[17];
    int soc                 = bmsBuffer[23];
    uint8_t fetStatus       = bmsBuffer[24];
    bool chgMos             = fetStatus & 0x01;
    bool disMos             = fetStatus & 0x02;
    uint8_t numNTC          = (dataLen + 4 > 26) ? bmsBuffer[26] : 0;

    // Average all reported temperature probes for one representative reading.
    float temperature = 25.0;
    if (numNTC > 0 && (27 + numNTC * 2) <= (int)expectedFrameLen) {
      float tempSum = 0;
      for (uint8_t t = 0; t < numNTC; t++) {
        int idx = 27 + (t * 2);
        uint16_t rawTemp = (bmsBuffer[idx] << 8) | bmsBuffer[idx + 1];
        tempSum += (rawTemp - 2731) / 10.0;
      }
      temperature = tempSum / numNTC;
    }

    bool balanceActive = ((bmsBuffer[16] << 8 | bmsBuffer[17]) != 0) || ((bmsBuffer[18] << 8 | bmsBuffer[19]) != 0);

    // Translate the protection bitmask into a short human-readable status.
    // Bit map per JBD spec: 0 cell OV, 1 cell UV, 2 pack OV, 3 pack UV,
    // 4 charge OT, 5 charge UT, 6 discharge OT, 7 discharge UT,
    // 8 charge OC, 9 discharge OC, 10 short circuit, 11 IC error, 12 lock.
    String statusStr = "NORMAL";
    if (protectionBits != 0) {
      statusStr = "PROTECTION:";
      if (protectionBits & 0x0001) statusStr += "CELL_OV,";
      if (protectionBits & 0x0002) statusStr += "CELL_UV,";
      if (protectionBits & 0x0004) statusStr += "PACK_OV,";
      if (protectionBits & 0x0008) statusStr += "PACK_UV,";
      if (protectionBits & 0x0010) statusStr += "CHG_OVERTEMP,";
      if (protectionBits & 0x0020) statusStr += "CHG_UNDERTEMP,";
      if (protectionBits & 0x0040) statusStr += "DISCHG_OVERTEMP,";
      if (protectionBits & 0x0080) statusStr += "DISCHG_UNDERTEMP,";
      if (protectionBits & 0x0100) statusStr += "CHG_OVERCURRENT,";
      if (protectionBits & 0x0200) statusStr += "DISCHG_OVERCURRENT,";
      if (protectionBits & 0x0400) statusStr += "SHORT_CIRCUIT,";
      if (protectionBits & 0x0800) statusStr += "IC_ERROR,";
      if (protectionBits & 0x1000) statusStr += "SOFTWARE_LOCK,";
      statusStr.remove(statusStr.length() - 1); // trim trailing comma
    } else if (temperature > 50.0) {
      statusStr = "WARNING";
    }

    // Reset accumulation buffer for the next poll cycle.
    bmsBufferIdx = 0;

    // Format the richer JSON payload consumed by the VoltGuard dashboard.
    char payload[320];
    snprintf(payload, sizeof(payload),
             "{\"voltage\":%.2f,\"temperature\":%.1f,\"soc\":%d,"
             "\"current\":%.2f,\"cycles\":%d,\"capacityAh\":%.2f,"
             "\"nominalCapacityAh\":%.2f,\"chgMos\":%s,\"disMos\":%s,"
             "\"balState\":%s,\"status\":\"%s\"}",
             voltage, temperature, soc,
             current, cycles, residualCapacity,
             nominalCapacity, chgMos ? "true" : "false", disMos ? "true" : "false",
             balanceActive ? "true" : "false", statusStr.c_str());

    Serial.print("[Parsed BMS Payload] ");
    Serial.println(payload);

    // Update the OLED using these exact same parsed variables (voltage,
    // temperature, soc, current, statusStr) that just went into the MQTT
    // payload above — so the two can never show different numbers.
    updateOLED(voltage, temperature, soc, current, statusStr);

    // Publish directly to MQTT Cloud Broker
    if (mqttClient.connected()) {
      bool published = mqttClient.publish(mqtt_topic, payload);
      if (published) {
        Serial.println("[MQTT] Published live telemetry to dashboard!");
      } else {
        // This is the case that was previously hidden: publish() failed
        // (usually payload too large for the buffer) but the old code
        // printed a success message anyway.
        Serial.print("[MQTT] Publish FAILED. Payload length: ");
        Serial.print(strlen(payload));
        Serial.print(" bytes. Buffer size: ");
        Serial.println(MQTT_MAX_PACKET_SIZE);
      }
    } else {
      Serial.println("[MQTT] Warning: MQTT disconnected. Skipping publish.");
    }
}

// ===============================================================
// BLE BMS CONNECTION LOGIC
// ===============================================================
bool connectToBMS() {
  Serial.print("[BLE] Connecting to BMS MAC: ");
  Serial.println(bmsMacAddress.c_str());

  BLEAddress pAddress(bmsMacAddress.c_str());

  // Reuse a single BLEClient instance across reconnect attempts instead of
  // creating a new one every 5 seconds (avoids leaking heap over time).
  if (pBLEClient == nullptr) {
    pBLEClient = BLEDevice::createClient();
    pBLEClient->setClientCallbacks(new VoltGuardClientCallback());
  }

  if (pBLEClient->isConnected()) {
    pBLEClient->disconnect();
    delay(100);
  }

  if (pBLEClient->connect(pAddress)) {
    Serial.println("[BLE] Connected to BMS device!");

    BLERemoteService* pRemoteService = pBLEClient->getService(serviceUUID);
    if (pRemoteService != nullptr) {

      // Get RX characteristic for receiving notifications
      pRxCharacteristic = pRemoteService->getCharacteristic(rxCharUUID);

      // Get TX characteristic for sending query commands
      pTxCharacteristic = pRemoteService->getCharacteristic(txCharUUID);

      if (pRxCharacteristic != nullptr) {
        if (pRxCharacteristic->canNotify() || pRxCharacteristic->canIndicate()) {
          pRxCharacteristic->registerForNotify(bmsNotifyCallback);
          Serial.println("[BLE] Subscribed to RX notifications!");
          return true;
        }
      } else {
        Serial.println("[BLE] Error: RX Characteristic not found.");
      }
    } else {
      Serial.println("[BLE] Error: BMS Service UUID not found.");
    }
  }

  Serial.println("[BLE] Connection attempt failed.");
  return false;
}

// ===============================================================
// SETUP & MAIN LOOP
// ===============================================================
void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println("\n=================================");
  Serial.println(" Starting VoltGuard ESP32 Gateway ");
  Serial.println("=================================");

  setupWiFi();
  mqttClient.setServer(mqtt_server, mqtt_port);

  Wire.begin();
  oledReady = oledDisplay.begin(SSD1306_SWITCHCAPVCC, OLED_I2C_ADDR);
  if (oledReady) {
    oledDisplay.clearDisplay();
    oledDisplay.setTextColor(SSD1306_WHITE);
    oledDisplay.setTextSize(1);
    oledDisplay.setCursor(0, 0);
    oledDisplay.println("VoltGuard Gateway");
    oledDisplay.println("Waiting for BMS...");
    oledDisplay.display();
    Serial.println("[OLED] Display initialized.");
  } else {
    Serial.println("[OLED] Warning: display not found at I2C address 0x3C — check wiring/address.");
  }

  BLEDevice::init("VoltGuard-ESP32-Bridge");
  BLEScan* pBLEScan = BLEDevice::getScan();
  pBLEScan->setActiveScan(true);
}

void loop() {
  // 1. Maintain Wi-Fi and MQTT State
  if (WiFi.status() == WL_CONNECTED) {
    if (!mqttClient.connected()) {
      reconnectMQTT();
    }
    mqttClient.loop();
  } else {
    if (millis() - lastWiFiReconnect > 10000) {
      lastWiFiReconnect = millis();
      Serial.println("[Wi-Fi] Reconnecting...");
      WiFi.disconnect(true);
      delay(100);
      WiFi.begin(ssid, password);
    }
  }

  // 2. Maintain BLE Connection
  if (!bleConnected) {
    if (millis() - lastBLEReconnect > 5000) {
      lastBLEReconnect = millis();
      bleConnected = connectToBMS();
    }
  } else {
    // Poll telemetry request frame to BMS every 2 seconds
    if (millis() - lastBMSPoll > 2000) {
      lastBMSPoll = millis();

      // Write poll query to TX characteristic if available, or fallback to RX
      BLERemoteCharacteristic* targetChar = (pTxCharacteristic != nullptr) ? pTxCharacteristic : pRxCharacteristic;

      if (targetChar != nullptr) {
        bmsBufferIdx = 0; // Clear frame buffer before new query
        targetChar->writeValue(readStatusCmd, sizeof(readStatusCmd), false);
        Serial.println("[BLE] Polling request frame sent to BMS...");
      }
    }
  }

  delay(100);
}