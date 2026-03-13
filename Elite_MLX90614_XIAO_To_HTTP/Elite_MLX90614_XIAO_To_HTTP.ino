#include <Arduino.h>

#if ESP_ARDUINO_VERSION < ESP_ARDUINO_VERSION_VAL(3,0,0)
#include <ETHClass2.h>
#define ETH ETH2
#else
#include <ETH.h>
#endif

#include <SPI.h>
#include <SD.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Wire.h>
#include <Adafruit_MLX90614.h>
#include "utilities.h"

// =========================
// XIAO 受信データ構造体
// XIAO 側と完全一致
// =========================
typedef struct __attribute__((packed)) {
    uint32_t seq;
    float distance;
    float breath;
    float heart;
} SensorPacket;

// =========================
// グローバル
// =========================
static bool eth_connected = false;
WebServer server(80);

Adafruit_MLX90614 mlx = Adafruit_MLX90614();

volatile bool packet_received = false;
volatile uint32_t latest_seq = 0;

SensorPacket latestPacket = {0, 0.0f, 0.0f, 0.0f};
uint8_t latestSenderMac[6] = {0};

bool mlxInitOk = false;

unsigned long bootMillis = 0;
unsigned long nextSendMillis = 0;
unsigned long lastHeartbeatMs = 0;

uint32_t lastPostedSeq = 0;
bool firstPostDone = false;

// =========================
// 補助
// =========================
String macToString(const uint8_t *mac)
{
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(buf);
}

void printBanner()
{
    Serial.println();
    Serial.println("==================================================");
    Serial.println("===== ELITE ESPNOW + MLX90614 + HTTP START =======");
    Serial.println("==================================================");
}

bool isValidTemp(float t)
{
    return !isnan(t) && t >= MIN_VALID_TEMP_C && t <= MAX_VALID_TEMP_C;
}

bool isValidBreath(float v)
{
    return !isnan(v) && v >= MIN_VALID_BREATH && v <= MAX_VALID_BREATH;
}

bool isValidHeart(float v)
{
    return !isnan(v) && v >= MIN_VALID_HEART && v <= MAX_VALID_HEART;
}

String jsonEscape(const String &input)
{
    String out;
    out.reserve(input.length() + 8);

    for (size_t i = 0; i < input.length(); i++) {
        char c = input[i];
        switch (c) {
        case '\"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b";  break;
        case '\f': out += "\\f";  break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:   out += c;      break;
        }
    }
    return out;
}

String postureFromDistance(float distanceCm)
{
    if (isnan(distanceCm) || distanceCm <= 0.0f) {
        return "unknown";
    }

    if (distanceCm <= STANDING_MAX_DISTANCE_CM) {
        return "standing";
    }

    if (distanceCm <= SITTING_MAX_DISTANCE_CM) {
        return "sitting";
    }

    return "unknown";
}

bool readMLX90614Averaged(float &ambientC, float &objectC)
{
    float ambSum = 0.0f;
    float objSum = 0.0f;
    int validCount = 0;

    for (int i = 0; i < SENSOR_SAMPLES; i++) {
        float amb = mlx.readAmbientTempC();
        float obj = mlx.readObjectTempC();

        if (isValidTemp(amb) && isValidTemp(obj)) {
            ambSum += amb;
            objSum += obj;
            validCount++;
        }

        delay(SENSOR_SAMPLE_DELAY_MS);
    }

    if (validCount == 0) {
        return false;
    }

    ambientC = ambSum / validCount;
    objectC  = objSum / validCount;
    return true;
}

// =========================
// HTTPサーバ表示
// =========================
void handleRoot()
{
    String msg;
    msg += "hello from t-eth-elite merged version!\n";
    msg += "eth_ip=" + ETH.localIP().toString() + "\n";
    msg += "packet_received=" + String(packet_received ? "true" : "false") + "\n";
    msg += "last_seq=" + String(latestPacket.seq) + "\n";
    msg += "distance=" + String(latestPacket.distance, 2) + "\n";
    msg += "breath=" + String(latestPacket.breath, 2) + "\n";
    msg += "heart=" + String(latestPacket.heart, 2) + "\n";
    msg += "sender_mac=" + macToString(latestSenderMac) + "\n";
    server.send(200, "text/plain", msg);
}

void handleNotFound()
{
    String message = "File Not Found\n\n";
    message += "URI: ";
    message += server.uri();
    message += "\nMethod: ";
    message += (server.method() == HTTP_GET) ? "GET" : "POST";
    message += "\nArguments: ";
    message += server.args();
    message += "\n";

    for (uint8_t i = 0; i < server.args(); i++) {
        message += " " + server.argName(i) + ": " + server.arg(i) + "\n";
    }

    server.send(404, "text/plain", message);
}

// =========================
// Ethernetイベント
// =========================
void WiFiEvent(arduino_event_id_t event)
{
    switch (event) {
    case ARDUINO_EVENT_ETH_START:
        Serial.println("ETH Started");
        ETH.setHostname(NODE_ID);
        break;

    case ARDUINO_EVENT_ETH_CONNECTED:
        Serial.println("ETH Connected");
        break;

    case ARDUINO_EVENT_ETH_GOT_IP:
        Serial.print("ETH MAC: ");
        Serial.print(ETH.macAddress());
        Serial.print(", IPv4: ");
        Serial.print(ETH.localIP());

        if (ETH.fullDuplex()) {
            Serial.print(", FULL_DUPLEX");
        }

        Serial.print(", ");
        Serial.print(ETH.linkSpeed());
        Serial.println("Mbps");

        eth_connected = true;
        break;

    case ARDUINO_EVENT_ETH_DISCONNECTED:
        Serial.println("ETH Disconnected");
        eth_connected = false;
        break;

    case ARDUINO_EVENT_ETH_STOP:
        Serial.println("ETH Stopped");
        eth_connected = false;
        break;

    default:
        break;
    }
}

// =========================
// ESP-NOW 受信
// =========================
void onEspNowRecv(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len)
{
    if (len != (int)sizeof(SensorPacket)) {
        Serial.print("[ESPNOW] Invalid packet size: ");
        Serial.println(len);
        return;
    }

    memcpy((void *)&latestPacket, data, sizeof(SensorPacket));
    memcpy((void *)latestSenderMac, recv_info->src_addr, 6);

    latest_seq = latestPacket.seq;
    packet_received = true;

    Serial.println("=== ESP-NOW RX ===");
    Serial.print("from      : ");
    Serial.println(macToString(latestSenderMac));
    Serial.print("seq       : ");
    Serial.println(latestPacket.seq);
    Serial.print("distance  : ");
    Serial.println(latestPacket.distance, 2);
    Serial.print("breath    : ");
    Serial.println(latestPacket.breath, 2);
    Serial.print("heart     : ");
    Serial.println(latestPacket.heart, 2);
}

bool initEspNow()
{
    Serial.println("[ESPNOW] init start");

    WiFi.mode(WIFI_STA);
    WiFi.disconnect(true, true);
    delay(100);

    Serial.print("Elite WiFi STA MAC: ");
    Serial.println(WiFi.macAddress());

    esp_err_t err;

    err = esp_wifi_set_promiscuous(true);
    if (err != ESP_OK) {
        Serial.print("esp_wifi_set_promiscuous(true) failed: ");
        Serial.println(err);
        return false;
    }

    err = esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
    if (err != ESP_OK) {
        Serial.print("esp_wifi_set_channel failed: ");
        Serial.println(err);
        return false;
    }

    err = esp_wifi_set_promiscuous(false);
    if (err != ESP_OK) {
        Serial.print("esp_wifi_set_promiscuous(false) failed: ");
        Serial.println(err);
        return false;
    }

    if (esp_now_init() != ESP_OK) {
        Serial.println("ESP-NOW init failed");
        return false;
    }

    if (esp_now_register_recv_cb(onEspNowRecv) != ESP_OK) {
        Serial.println("ESP-NOW register recv cb failed");
        return false;
    }

    esp_now_peer_info_t peerInfo = {};
    memset(peerInfo.peer_addr, 0xFF, 6);
    peerInfo.channel = ESPNOW_CHANNEL;
    peerInfo.encrypt = false;
    peerInfo.ifidx = WIFI_IF_STA;

    err = esp_now_add_peer(&peerInfo);
    if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
        Serial.print("ESP-NOW add broadcast peer failed: ");
        Serial.println(err);
        return false;
    }

    Serial.println("ESP-NOW receiver ready");
    Serial.print("ESP-NOW channel = ");
    Serial.println(ESPNOW_CHANNEL);
    return true;
}

// =========================
// MLX90614
// =========================
bool initMLX()
{
    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);

    Serial.print("[I2C] SDA = ");
    Serial.print(I2C_SDA_PIN);
    Serial.print(", SCL = ");
    Serial.println(I2C_SCL_PIN);

    bool ok = mlx.begin(MLX90614_I2C_ADDR, &Wire);

    Serial.print("[MLX90614] begin = ");
    Serial.println(ok ? "OK" : "NG");

    return ok;
}

// =========================
// JSON生成
// =========================
String buildMergedPayload(float ambientC, float objectC, bool tempOk)
{
    float distanceCm = latestPacket.distance;
    float breathBpm  = latestPacket.breath;
    float heartBpm   = latestPacket.heart;

    String posture = postureFromDistance(distanceCm);
    bool validForStressEval = (posture == "standing" && tempOk);

    String ipStr  = ETH.localIP().toString();
    String macStr = ETH.macAddress();

    String json = "{";
    json += "\"node_id\":\"" + jsonEscape(String(NODE_ID)) + "\",";
    json += "\"sow_id\":\"" + jsonEscape(String(SOW_ID)) + "\",";
    json += "\"barn_id\":\"" + jsonEscape(String(BARN_ID)) + "\",";
    json += "\"device_type\":\"t-eth-elite\",";
    json += "\"sensor_type\":\"MLX90614+MR60BHA2\",";
    json += "\"transport\":\"http\",";
    json += "\"firmware\":\"Elite_MLX90614_XIAO_To_HTTP_v1\",";
    json += "\"uptime_sec\":" + String((millis() - bootMillis) / 1000UL) + ",";
    json += "\"ip\":\"" + jsonEscape(ipStr) + "\",";
    json += "\"mac\":\"" + jsonEscape(macStr) + "\",";
    json += "\"sender_mac\":\"" + jsonEscape(macToString(latestSenderMac)) + "\",";
    json += "\"seq\":" + String(latestPacket.seq) + ",";

    if (tempOk) {
        json += "\"surface_temp_c\":" + String(objectC, 2) + ",";
        json += "\"ambient_temp_c\":" + String(ambientC, 2) + ",";
        json += "\"sensor_ok\":true,";
    } else {
        json += "\"surface_temp_c\":null,";
        json += "\"ambient_temp_c\":null,";
        json += "\"sensor_ok\":false,";
    }

    if (!isnan(distanceCm) && distanceCm > 0.0f) {
        json += "\"distance_cm\":" + String(distanceCm, 2) + ",";
    } else {
        json += "\"distance_cm\":null,";
    }

    json += "\"posture\":\"" + posture + "\",";
    json += "\"valid_for_stress_eval\":";
    json += (validForStressEval ? "true" : "false");
    json += ",";

    if (isValidBreath(breathBpm)) {
        json += "\"breath_bpm\":" + String(breathBpm, 2) + ",";
    } else {
        json += "\"breath_bpm\":null,";
    }

    if (isValidHeart(heartBpm)) {
        json += "\"heart_bpm\":" + String(heartBpm, 2);
    } else {
        json += "\"heart_bpm\":null";
    }

    json += "}";
    return json;
}

// =========================
// HTTP POST
// =========================
bool postMergedPacket()
{
    if (!eth_connected) {
        Serial.println("[POST] ETH not connected");
        return false;
    }

    if (!packet_received) {
        Serial.println("[POST] Skip: no ESP-NOW packet yet");
        return false;
    }

    if (!firstPostDone) {
        Serial.println("[POST] first post path");
    } else if (latestPacket.seq == lastPostedSeq) {
        Serial.println("[POST] Skip: seq unchanged");
        return false;
    }

    float ambientC = NAN;
    float objectC  = NAN;
    bool tempOk = false;

    if (mlxInitOk) {
        tempOk = readMLX90614Averaged(ambientC, objectC);
    }

    if (tempOk) {
        Serial.print("[MLX90614] Ambient C = ");
        Serial.print(ambientC, 2);
        Serial.print(", Object C = ");
        Serial.println(objectC, 2);
    } else {
        Serial.println("[MLX90614] Read failed");
    }

    HTTPClient http;
    http.setTimeout(HTTP_TIMEOUT_MS);
    http.begin(SERVER_URL);
    http.addHeader("Content-Type", "application/json");

    String payload = buildMergedPayload(ambientC, objectC, tempOk);

    Serial.print("[POST] URL = ");
    Serial.println(SERVER_URL);
    Serial.print("[POST] payload = ");
    Serial.println(payload);

    int httpCode = http.POST(payload);

    Serial.print("[POST] HTTP code = ");
    Serial.println(httpCode);

    if (httpCode > 0) {
        String response = http.getString();
        Serial.print("[POST] response = ");
        Serial.println(response);

        if (httpCode >= 200 && httpCode < 300) {
            lastPostedSeq = latestPacket.seq;
            firstPostDone = true;
            http.end();
            return true;
        }
    } else {
        Serial.print("[POST] failed: ");
        Serial.println(http.errorToString(httpCode));
    }

    http.end();
    return false;
}

// =========================
// setup
// =========================
void setup()
{
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW);

    Serial.begin(115200);

    unsigned long serialWaitStart = millis();
    while (!Serial && (millis() - serialWaitStart < 8000)) {
        delay(10);
    }

    delay(500);
    bootMillis = millis();

    printBanner();
    Serial.println("Booting Elite merged bridge...");

#ifdef SD_MISO_PIN
    pinMode(SD_MISO_PIN, INPUT_PULLUP);
    SPI.begin(SD_SCLK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);

    if (!SD.begin(SD_CS_PIN)) {
        Serial.println("SDCard MOUNT FAIL");
    } else {
        uint32_t cardSize = SD.cardSize() / (1024 * 1024);
        Serial.print("SDCard Size: ");
        Serial.print(cardSize);
        Serial.println("MB");
    }
#endif

    Serial.println("[SETUP] before initEspNow()");
    if (!initEspNow()) {
        Serial.println("ESP-NOW init failed. Halt.");
        while (true) {
            delay(1000);
            Serial.println("[HALT] ESP-NOW init failed");
        }
    }
    Serial.println("[SETUP] after initEspNow()");

    WiFi.onEvent(WiFiEvent);

#ifdef ETH_POWER_PIN
    pinMode(ETH_POWER_PIN, OUTPUT);
    digitalWrite(ETH_POWER_PIN, HIGH);
#endif

    Serial.println("[SETUP] before ETH.begin()");

#if CONFIG_IDF_TARGET_ESP32
    if (!ETH.begin(ETH_TYPE, ETH_ADDR, ETH_MDC_PIN,
                   ETH_MDIO_PIN, ETH_RESET_PIN, ETH_CLK_MODE)) {
        Serial.println("ETH start Failed!");
    }
#else
    if (!ETH.begin(ETH_PHY_W5500, 1, ETH_CS_PIN, ETH_INT_PIN, ETH_RST_PIN,
                   SPI3_HOST,
                   ETH_SCLK_PIN, ETH_MISO_PIN, ETH_MOSI_PIN)) {
        Serial.println("ETH start Failed!");
    }
#endif

    while (!eth_connected) {
        Serial.println("Wait for network connect ...");
        delay(500);
    }

    if (MDNS.begin("esp32")) {
        Serial.println("MDNS responder started");
    }

    server.on("/", handleRoot);

    server.on("/inline", []() {
        server.send(200, "text/plain", "this works as well");
    });

    server.onNotFound(handleNotFound);

    server.begin();
    Serial.println("HTTP server started");

    mlxInitOk = initMLX();

    nextSendMillis = millis() + FIRST_SEND_DELAY_MS;
    Serial.print("[SETUP] first send in ms = ");
    Serial.println(FIRST_SEND_DELAY_MS);
}

// =========================
// loop
// =========================
void loop()
{
    static unsigned long lastBlinkMs = 0;
    static bool ledState = false;

    server.handleClient();

    if (millis() - lastBlinkMs >= 500) {
        lastBlinkMs = millis();
        ledState = !ledState;
        digitalWrite(LED_PIN, ledState ? HIGH : LOW);
    }

    if (millis() >= nextSendMillis) {
        bool posted = postMergedPacket();

        Serial.print("[RESULT] posted = ");
        Serial.println(posted ? "true" : "false");
        Serial.println("--------------------------------------");

        nextSendMillis = millis() + SEND_INTERVAL_MS;
        Serial.print("[SEND] next send millis = ");
        Serial.println(nextSendMillis);
    }

    if (millis() - lastHeartbeatMs >= 5000) {
        lastHeartbeatMs = millis();
        Serial.print("[HEARTBEAT] eth_connected=");
        Serial.print(eth_connected ? "true" : "false");
        Serial.print(", packet_received=");
        Serial.print(packet_received ? "true" : "false");
        Serial.print(", last_seq=");
        Serial.print(latestPacket.seq);
        Serial.print(", distance=");
        Serial.print(latestPacket.distance, 2);
        Serial.print(", posture=");
        Serial.println(postureFromDistance(latestPacket.distance));
    }

    delay(2);
}