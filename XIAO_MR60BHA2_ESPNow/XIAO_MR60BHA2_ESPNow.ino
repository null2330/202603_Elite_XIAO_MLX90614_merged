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
#include "utilities.h"

// =========================
// server2 側
// =========================
static const char *SERVER_URL = "http://192.168.8.222:5000/ingest";

// =========================
// ESP-NOW 設定
// XIAO 側と必ず一致
// =========================
static const uint8_t ESPNOW_CHANNEL = 1;

// =========================
// 受信データ構造体
// XIAO側と完全一致
// =========================
typedef struct __attribute__((packed)) {
    uint32_t seq;
    float distance;
    float breath;
    float heart;
} SensorPacket;

// =========================
// Ethernet / HTTP
// =========================
static bool eth_connected = false;
WebServer server(80);

// =========================
// 最新受信データ保持
// =========================
volatile bool packet_received = false;
volatile uint32_t latest_seq = 0;

SensorPacket latestPacket = {0, 0.0f, 0.0f, 0.0f};
uint8_t latestSenderMac[6] = {0};

unsigned long lastPostMs = 0;
static const unsigned long POST_INTERVAL_MS = 2000;

unsigned long lastHeartbeatMs = 0;
static const unsigned long HEARTBEAT_INTERVAL_MS = 5000;

uint32_t lastPostedSeq = 0;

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
    Serial.println("===== ELITE ESPNOW HTTP VERSION START ============");
    Serial.println("==================================================");
}

// =========================
// HTTPサーバ表示
// =========================
void handleRoot()
{
    String msg;
    msg += "hello from t-eth-elite!\n";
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
        ETH.setHostname("t-eth-elite");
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
// ESP-NOW 受信コールバック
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

// =========================
// ESP-NOW 初期化
// =========================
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
// HTTP POST
// =========================
void postLatestPacket()
{
    if (!eth_connected) {
        Serial.println("[POST] ETH not connected");
        return;
    }

    if (!packet_received) {
        return;
    }

    if (latestPacket.seq == lastPostedSeq) {
        return;
    }

    HTTPClient http;
    http.begin(SERVER_URL);
    http.addHeader("Content-Type", "application/json");

    String payload = "{";
    payload += "\"device\":\"t-eth-elite\",";
    payload += "\"sender_mac\":\"" + macToString(latestSenderMac) + "\",";
    payload += "\"seq\":" + String(latestPacket.seq) + ",";
    payload += "\"distance\":" + String(latestPacket.distance, 2) + ",";
    payload += "\"breath\":" + String(latestPacket.breath, 2) + ",";
    payload += "\"heart\":" + String(latestPacket.heart, 2);
    payload += "}";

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
        lastPostedSeq = latestPacket.seq;
    } else {
        Serial.print("[POST] failed: ");
        Serial.println(http.errorToString(httpCode));
    }

    http.end();
}

// =========================
// setup
// =========================
void setup()
{
    Serial.begin(115200);

    unsigned long serialWaitStart = millis();
    while (!Serial && (millis() - serialWaitStart < 8000)) {
        delay(10);
    }

    delay(500);
    printBanner();
    Serial.println("Booting Elite ESP-NOW -> HTTP bridge...");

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
}

// =========================
// loop
// =========================
void loop()
{
    server.handleClient();

    if (millis() - lastPostMs >= POST_INTERVAL_MS) {
        lastPostMs = millis();
        postLatestPacket();
    }

    if (millis() - lastHeartbeatMs >= HEARTBEAT_INTERVAL_MS) {
        lastHeartbeatMs = millis();
        Serial.print("[HEARTBEAT] eth_connected=");
        Serial.print(eth_connected ? "true" : "false");
        Serial.print(", packet_received=");
        Serial.print(packet_received ? "true" : "false");
        Serial.print(", last_seq=");
        Serial.println(latestPacket.seq);
    }

    delay(2);
}