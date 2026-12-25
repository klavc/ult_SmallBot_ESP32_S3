#include <Arduino.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <ESPAsyncWebServer.h>
#include <ESPmDNS.h>
#include <ETH.h>
#include <SPI.h>
#include <SPIFFS.h>
#include <TelnetStream.h>
#include <TimerMs.h>
#include <Update.h>
#include <WiFi.h>
#include <Wire.h>
#include <SparkFunSX1509.h>

#include "config.h"
#include "secrets.h"

struct PinState
{
    char type[20];
    int val1;
    int val2;
};

PinState allPins[ALL_PINS_COUNT + 1];

AsyncWebServer server(HTTP_PORT);
AsyncWebSocket webSocket("/ws");
WiFiServer tcpServer(TCP_PORT);
HardwareSerial rs485Serial(2);

SemaphoreHandle_t jsonMutex = nullptr;
SemaphoreHandle_t commandMutex = nullptr;
SemaphoreHandle_t logMutex = nullptr;

TimerMs strobeDelayTimers[ALL_PINS_COUNT + 1];
TimerMs strobeFlashTimers[ALL_PINS_COUNT + 1];
TimerMs bootOtaTimer(OTA_BOOT_WAIT_MS, 1, 1);
TimerMs wsCleanupTimer(WS_CLEANUP_INTERVAL_MS, 1, 0);

SX1509 expanders[4];
bool expanderReady[4] = {false, false, false, false};

bool spiffsReady = false;
bool shouldReboot = false;

void bootLog(const String &msg)
{
    Serial.println(msg);
#if ARDUINO_USB_CDC_ON_BOOT
    Serial0.println(msg);
#endif
}

void printToAllChannels(const String &msg)
{
    if (logMutex && xSemaphoreTake(logMutex, pdMS_TO_TICKS(MUTEX_TIMEOUT_MS)) == pdTRUE)
    {
        bootLog(msg);
        TelnetStream.println(msg);
        if (webSocket.count() > 0)
            webSocket.textAll(msg.c_str());
        xSemaphoreGive(logMutex);
    }
}

bool pinTypeUsesVal2(const char *type)
{
    return strcmp(type, "StrobePin") == 0;
}

bool isAudioCommand(const String &cmd)
{
    return cmd.startsWith("Play_Effect") || cmd.startsWith("Music_");
}

void ioAnalogWrite(uint8_t pin, uint8_t value)
{
    if (pin < 1 || pin > ALL_PINS_COUNT)
        return;
    const int devIdx = (pin - 1) / 16;
    const uint8_t localPin = (pin - 1) % 16;
    if (expanderReady[devIdx])
        expanders[devIdx].analogWrite(localPin, 255 - value);
}

void applyPinHardware(int pin, const char *type, int val1, int val2)
{
    if (pin < 1 || pin > ALL_PINS_COUNT)
        return;
    if (strcmp(type, "SimplePin") == 0 || strcmp(type, "SlavePin") == 0)
    {
        strobeDelayTimers[pin].stop();
        strobeFlashTimers[pin].stop();
        ioAnalogWrite(pin, val1 == 0 ? 0 : 255);
    }
    else if (strcmp(type, "LightPin") == 0)
    {
        strobeDelayTimers[pin].stop();
        strobeFlashTimers[pin].stop();
        ioAnalogWrite(pin, constrain(val1, 0, 255));
    }
    else if (strcmp(type, "StrobePin") == 0)
    {
        if (val1 == 0 || val2 == 0)
        {
            strobeDelayTimers[pin].stop();
            strobeFlashTimers[pin].stop();
            ioAnalogWrite(pin, 0);
        }
        else
        {
            strobeDelayTimers[pin].setTime(val1);
            strobeDelayTimers[pin].start();
            strobeFlashTimers[pin].setTime(val2);
            strobeFlashTimers[pin].start();
        }
    }
}

uint8_t sxReadByte(uint8_t devAddr, uint8_t reg)
{
    Wire.beginTransmission(devAddr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0)
        return 0xFF;
    Wire.requestFrom(devAddr, (uint8_t)1);
    return Wire.available() ? Wire.read() : 0xFF;
}

uint16_t sxReadWord(uint8_t devAddr, uint8_t reg)
{
    Wire.beginTransmission(devAddr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0)
        return 0xFFFF;
    Wire.requestFrom(devAddr, (uint8_t)2);
    if (Wire.available() < 2)
        return 0xFFFF;
    uint16_t msb = Wire.read();
    uint16_t lsb = Wire.read();
    return (msb << 8) | lsb;
}

void sxWriteByte(uint8_t devAddr, uint8_t reg, uint8_t val)
{
    Wire.beginTransmission(devAddr);
    Wire.write(reg);
    Wire.write(val);
    Wire.endTransmission();
}

void blinkExpanderFirstPin(int boardNum)
{
    if (boardNum < 1 || boardNum > 4)
        return;
    const int devIdx = boardNum - 1;
    const int globalPin = devIdx * 16 + 1;

    if (!expanderReady[devIdx])
    {
        bootLog("[TEST] Board #" + String(boardNum) + " NOT FOUND");
        return;
    }

    bootLog("[TEST] Blinking 10x Board #" + String(boardNum) + " IO0 (ch " + String(globalPin) + ")");
    for (int i = 0; i < 10; i++)
    {
        ioAnalogWrite(globalPin, 255);
        delay(150);
        ioAnalogWrite(globalPin, 0);
        delay(150);
    }
    applyPinHardware(globalPin, allPins[globalPin].type, allPins[globalPin].val1, allPins[globalPin].val2);
    bootLog("[TEST] Done Board #" + String(boardNum));
}
void initDefaultPins()
{
    for (int i = 1; i <= ALL_PINS_COUNT; i++)
    {
        snprintf(allPins[i].type, sizeof(allPins[i].type), "SimplePin");
        allPins[i].val1 = 0;
        allPins[i].val2 = 0;
    }
}

void savePinsStateToFile()
{
    DynamicJsonDocument doc(JSON_CAPACITY);
    if (xSemaphoreTake(jsonMutex, pdMS_TO_TICKS(MUTEX_TIMEOUT_MS)) == pdTRUE)
    {
        for (int i = 1; i <= ALL_PINS_COUNT; i++)
        {
            if (strlen(allPins[i].type) > 0)
            {
                String key = String(allPins[i].type) + "#" + String(i);
                JsonArray arr = doc.createNestedArray(key);
                arr.add(allPins[i].val1);
                arr.add(allPins[i].val2);
            }
        }
        xSemaphoreGive(jsonMutex);
    }

    File file = SPIFFS.open(SAVED_STATE_PATH, FILE_WRITE);
    if (!file)
        return;
    serializeJson(doc, file);
    file.close();
}

void loadPinsStateFromFile()
{
    if (!SPIFFS.exists(SAVED_STATE_PATH))
    {
        initDefaultPins();
        savePinsStateToFile();
        return;
    }

    File file = SPIFFS.open(SAVED_STATE_PATH, FILE_READ);
    if (!file)
        return;

    DynamicJsonDocument doc(JSON_CAPACITY);
    DeserializationError err = deserializeJson(doc, file);
    file.close();
    if (err)
        return;

    if (xSemaphoreTake(jsonMutex, pdMS_TO_TICKS(MUTEX_TIMEOUT_MS)) == pdTRUE)
    {
        for (JsonPair kv : doc.as<JsonObject>())
        {
            String key = kv.key().c_str();
            int hashPos = key.indexOf('#');
            if (hashPos == -1)
                continue;

            String typeStr = key.substring(0, hashPos);
            int num = key.substring(hashPos + 1).toInt();
            if (num < 1 || num > ALL_PINS_COUNT)
                continue;

            JsonArray values = kv.value().as<JsonArray>();
            strncpy(allPins[num].type, typeStr.c_str(), sizeof(allPins[num].type) - 1);
            allPins[num].type[sizeof(allPins[num].type) - 1] = '\0';
            allPins[num].val1 = values[0] | 0;
            allPins[num].val2 = pinTypeUsesVal2(allPins[num].type) ? (values[1] | 0) : 0;
        }
        xSemaphoreGive(jsonMutex);
    }
}

bool saveNetworkToFile(const IPAddress &ip, const IPAddress &gw, const IPAddress &mask)
{
    if (!spiffsReady)
        return false;
    StaticJsonDocument<256> doc;
    doc["ip"] = ip.toString();
    doc["gateway"] = gw.toString();
    doc["subnet"] = mask.toString();

    File file = SPIFFS.open(NETWORK_PATH, FILE_WRITE);
    if (!file)
        return false;
    serializeJsonPretty(doc, file);
    file.close();
    return true;
}

void checkFactoryNetworkResetButton()
{
    pinMode(NET_RESET_PIN, INPUT_PULLUP);
    delay(50);
    if (digitalRead(NET_RESET_PIN) != LOW)
        return;

    bootLog("[NET] Reset button pressed on GPIO " + String(NET_RESET_PIN) + ". Hold 10s for factory IP...");
    uint32_t startMs = millis();
    uint32_t lastSec = 0;

    while (digitalRead(NET_RESET_PIN) == LOW)
    {
        uint32_t elapsed = millis() - startMs;
        uint32_t sec = elapsed / 1000;
        if (sec != lastSec)
        {
            lastSec = sec;
            bootLog("[NET] Holding: " + String(sec) + " / 10 s");
        }
        if (elapsed >= NET_RESET_HOLD_MS)
        {
            saveNetworkToFile(FACTORY_ETH_IP, FACTORY_ETH_GW, FACTORY_ETH_MASK);
            bootLog("[NET] FACTORY RESET DONE -> " + FACTORY_ETH_IP.toString());
            while (digitalRead(NET_RESET_PIN) == LOW)
                delay(50);
            return;
        }
        delay(20);
    }
    bootLog("[NET] Reset button released early, keeping saved IP.");
}

void loadNetworkFromFile(IPAddress &ip, IPAddress &gw, IPAddress &mask)
{
    ip = FACTORY_ETH_IP;
    gw = FACTORY_ETH_GW;
    mask = FACTORY_ETH_MASK;

    if (!spiffsReady)
        return;
    if (!SPIFFS.exists(NETWORK_PATH))
    {
        saveNetworkToFile(ip, gw, mask);
        return;
    }

    File file = SPIFFS.open(NETWORK_PATH, FILE_READ);
    if (!file)
        return;

    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, file);
    file.close();
    if (err)
        return;

    IPAddress parsedIp, parsedGw, parsedMask;
    const char *ipStr = doc["ip"] | "";
    if (strlen(ipStr) > 0 && parsedIp.fromString(ipStr))
    {
        ip = parsedIp;
        const char *gwStr = doc["gateway"] | "";
        if (strlen(gwStr) > 0 && parsedGw.fromString(gwStr))
            gw = parsedGw;
        else
            gw = IPAddress(ip[0], ip[1], ip[2], 1);

        const char *maskStr = doc["subnet"] | "";
        if (strlen(maskStr) > 0 && parsedMask.fromString(maskStr))
            mask = parsedMask;
    }
}
void executeCommand(String raw)
{
    raw.trim();
    if (raw.isEmpty() || raw.length() > 64)
        return;
    if (raw == "Save_settings")
    {
        savePinsStateToFile();
        return;
    }
    if (raw == "Reboot")
    {
        printToAllChannels("Rebooting by command...");
        shouldReboot = true;
        return;
    }
    if (isAudioCommand(raw))
    {
        printToAllChannels(raw);
        return;
    }
    if (raw.indexOf('#') == -1)
        return;

    String parts[4];
    int idx = 0, start = 0, pos = 0;
    while ((pos = raw.indexOf('#', start)) > 0 && idx < 3)
    {
        parts[idx++] = raw.substring(start, pos);
        start = pos + 1;
    }
    parts[idx] = raw.substring(start);

    const String &cmdType = parts[0];
    if (cmdType == "SetIP")
    {
        IPAddress newIp, newGw, newMask;
        if (!newIp.fromString(parts[1]))
        {
            printToAllChannels("SetIP: invalid IP");
            return;
        }
        if (parts[2].isEmpty() || !newGw.fromString(parts[2]))
            newGw = IPAddress(newIp[0], newIp[1], newIp[2], 1);
        if (parts[3].isEmpty() || !newMask.fromString(parts[3]))
            newMask = FACTORY_ETH_MASK;

        if (saveNetworkToFile(newIp, newGw, newMask))
        {
            printToAllChannels("SetIP OK -> " + newIp.toString() + ", rebooting...");
            shouldReboot = true;
        }
        return;
    }

    const int pin = parts[1].toInt();
    const int v1 = parts[2].toInt();
    const int v2 = parts[3].toInt();

    if (pin < 1 || pin > ALL_PINS_COUNT)
    {
        printToAllChannels("pin Out of range");
        return;
    }

    if (xSemaphoreTake(jsonMutex, pdMS_TO_TICKS(MUTEX_TIMEOUT_MS)) == pdTRUE)
    {
        applyPinHardware(pin, cmdType.c_str(), v1, v2);
        strncpy(allPins[pin].type, cmdType.c_str(), sizeof(allPins[pin].type) - 1);
        allPins[pin].type[sizeof(allPins[pin].type) - 1] = '\0';
        allPins[pin].val1 = v1;
        allPins[pin].val2 = pinTypeUsesVal2(allPins[pin].type) ? v2 : 0;
        xSemaphoreGive(jsonMutex);
    }

    if (cmdType == "SlavePin")
        printToAllChannels("SimplePin#" + String(pin) + "#" + String(v1) + "#" + String(v2) + "#");
    else
        printToAllChannels(raw);
}

void sendToRS485(const String &payload)
{
    digitalWrite(RS485_DE_PIN, HIGH);
    delay(2);
    rs485Serial.println(payload);
    rs485Serial.flush();
    delay(2);
    digitalWrite(RS485_DE_PIN, LOW);
}

void ethInit()
{
    bootLog("--- Ethernet W5500 Init ---");
    IPAddress ip, gw, mask;
    loadNetworkFromFile(ip, gw, mask);

    SPI.begin(ETH_SPI_SCK, ETH_SPI_MISO, ETH_SPI_MOSI, ETH_PHY_CS);
    if (ETH.begin(ETH_PHY_W5500, ETH_PHY_ADDR, ETH_PHY_CS, ETH_PHY_IRQ, ETH_PHY_RST, SPI))
    {
        ETH.config(ip, gw, mask);
        bootLog("[OK] W5500 | MAC: " + ETH.macAddress() +
                " | IP: " + ETH.localIP().toString() +
                " | GW: " + ETH.gatewayIP().toString() +
                " | Link: " + String(ETH.linkUp() ? "UP" : "DOWN"));
    }
    else
    {
        bootLog("[FAIL] W5500 init failed");
    }
}

void wifiInit()
{
    WiFi.setHostname(HOSTNAME);
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
}

void sx1509Init()
{
    bootLog("--- SX1509 Expanders Init (SDA=" + String(I2C_SDA_PIN) + ", SCL=" + String(I2C_SCL_PIN) + ") ---");
    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN, I2C_FREQ_HZ);

    for (int d = 0; d < 4; d++)
    {
        const int chFrom = d * 16 + 1;
        const int chTo = (d + 1) * 16;
        const uint8_t addr = SX1509_ADDR[d];
        char addrHex[8];
        snprintf(addrHex, sizeof(addrHex), "0x%02X", addr);

        expanderReady[d] = expanders[d].begin(addr, Wire);
        if (expanderReady[d])
        {
            expanders[d].reset(false);
            delay(5);
            expanders[d].begin(addr, Wire);

            for (uint8_t localPin = 0; localPin < 16; localPin++)
            {
                expanders[d].ledDriverInit(localPin, 7);
                expanders[d].analogWrite(localPin, 255);
            }
            sxWriteByte(addr, 0x1E, 0x40);
            bootLog("[OK]   Board #" + String(d + 1) + " (" + String(addrHex) + ") -> ch " +
                    String(chFrom) + ".." + String(chTo) + " initialized (all OFF)");
        }
        else
        {
            bootLog("[FAIL] Board #" + String(d + 1) + " (" + String(addrHex) + ") -> ch " +
                    String(chFrom) + ".." + String(chTo) + " NOT FOUND");
        }
    }
}

void onWsEvent(AsyncWebSocket *srv, AsyncWebSocketClient *client, AwsEventType type,
               void *arg, uint8_t *data, size_t len)
{
    if (type == WS_EVT_CONNECT)
    {
        DynamicJsonDocument doc(JSON_CAPACITY);
        if (xSemaphoreTake(jsonMutex, pdMS_TO_TICKS(MUTEX_TIMEOUT_MS)) == pdTRUE)
        {
            for (int i = 1; i <= ALL_PINS_COUNT; i++)
            {
                if (strlen(allPins[i].type) > 0)
                {
                    String key = String(allPins[i].type) + "#" + String(i);
                    JsonArray arr = doc.createNestedArray(key);
                    arr.add(allPins[i].val1);
                    arr.add(allPins[i].val2);
                }
            }
            xSemaphoreGive(jsonMutex);
        }
        size_t jsonLen = measureJson(doc);
        AsyncWebSocketMessageBuffer *buf = srv->makeBuffer(12 + jsonLen + 1);
        if (buf)
        {
            uint8_t *ptr = buf->get();
            memcpy(ptr, "AllPinsState", 12);
            serializeJson(doc, reinterpret_cast<char *>(ptr + 12), jsonLen + 1);
            client->text(buf);
        }
        if (SPIFFS.exists(CONFIG_PATH))
        {
            File f = SPIFFS.open(CONFIG_PATH, FILE_READ);
            if (f)
            {
                String cfg = "Settings" + f.readString();
                f.close();
                client->text(cfg.c_str());
            }
        }
    }
    else if (type == WS_EVT_DATA)
    {
        AwsFrameInfo *info = reinterpret_cast<AwsFrameInfo *>(arg);
        if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT)
        {
            String msg(reinterpret_cast<char *>(data), len);
            if (msg == "ping")
            {
                client->text("pong");
                return;
            }
            if (xSemaphoreTake(commandMutex, pdMS_TO_TICKS(MUTEX_TIMEOUT_MS)) == pdTRUE)
            {
                executeCommand(msg);
                xSemaphoreGive(commandMutex);
            }
        }
    }
}

void onFileUpload(AsyncWebServerRequest *request, String filename, size_t index,
                  uint8_t *data, size_t len, bool final)
{
    static File uploadFile;
    if (!index)
        uploadFile = SPIFFS.open("/" + filename, FILE_WRITE);
    if (uploadFile && len)
        uploadFile.write(data, len);
    if (final && uploadFile)
        uploadFile.close();
}

void webInit()
{
    webSocket.onEvent(onWsEvent);
    server.addHandler(&webSocket);
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request)
              {
                  if (SPIFFS.exists("/index.html"))
                      request->send(SPIFFS, "/index.html", "text/html");
                  else
                      request->send(200, "text/plain", "SmallBot ESP32-S3 + W5500 ready");
              });
    server.on("/heap", HTTP_GET, [](AsyncWebServerRequest *request)
              { request->send(200, "text/plain", String(ESP.getFreeHeap())); });
    server.on("/upload", HTTP_POST,
              [](AsyncWebServerRequest *request) { request->send(200, "text/plain", "OK"); },
              onFileUpload);
    server.on("/update", HTTP_POST,
              [](AsyncWebServerRequest *request)
              {
                  shouldReboot = !Update.hasError();
                  request->send(200, "text/plain", shouldReboot ? "OK" : "FAIL");
              },
              [](AsyncWebServerRequest *request, String filename, size_t index,
                 uint8_t *data, size_t len, bool final)
              {
                  if (!index)
                      Update.begin((ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000);
                  if (!Update.hasError())
                      Update.write(data, len);
                  if (final)
                      Update.end(true);
              });
    server.serveStatic("/fs", SPIFFS, "/");
    server.begin();
}

void handleSerialChar(int ch)
{
    if (ch >= '1' && ch <= '4')
    {
        blinkExpanderFirstPin(ch - '0');
    }
}

void setup()
{
    Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
    Serial0.begin(115200);
#endif
    delay(500);
    bootLog("\n=== SmallBot ESP32-S3 Boot ===");

    jsonMutex = xSemaphoreCreateMutex();
    commandMutex = xSemaphoreCreateMutex();
    logMutex = xSemaphoreCreateMutex();

    spiffsReady = SPIFFS.begin(true);
    bootLog(String("SPIFFS: ") + (spiffsReady ? "OK" : "FAIL"));

    checkFactoryNetworkResetButton();

    wifiInit();
    ethInit();

    ArduinoOTA.setPassword(OTA_PASS);
    ArduinoOTA.begin();
    TelnetStream.begin();
    webInit();
    tcpServer.begin();
    MDNS.begin(HOSTNAME);

    bootOtaTimer.restart();
    while (!bootOtaTimer.tick())
    {
        ArduinoOTA.handle();
        delay(1);
    }

    sx1509Init();
    pinMode(RS485_DE_PIN, OUTPUT);
    digitalWrite(RS485_DE_PIN, LOW);
    rs485Serial.begin(RS485_BAUD, SERIAL_8N1, RS485_RX_PIN, RS485_TX_PIN);

    if (spiffsReady)
    {
        loadPinsStateFromFile();
        for (int i = 1; i <= ALL_PINS_COUNT; i++)
            applyPinHardware(i, allPins[i].type, allPins[i].val1, allPins[i].val2);
    }
    printToAllChannels("Pult SmallBot ESP32-S3 + W5500 ready");
}

void loop()
{
    if (shouldReboot)
    {
        delay(200);
        ESP.restart();
    }
    ArduinoOTA.handle();

    while (Serial.available() > 0)
        handleSerialChar(Serial.read());
#if ARDUINO_USB_CDC_ON_BOOT
    while (Serial0.available() > 0)
handleSerialChar(Serial0.read());
#endif
for (int i = 1; i <= ALL_PINS_COUNT; i++)
{
if (strobeDelayTimers[i].tick())
{
ioAnalogWrite(i, 255);
strobeFlashTimers[i].start();
}
if (strobeFlashTimers[i].tick())
ioAnalogWrite(i, 0);
}
if (wsCleanupTimer.tick())
webSocket.cleanupClients();
if (!spiffsReady)
{
delay(1000);
return;
}
WiFiClient tcpClient = tcpServer.accept();
if (tcpClient && tcpClient.connected() && tcpClient.available())
{
String line = tcpClient.readStringUntil('\n');
tcpClient.println(line);
tcpClient.stop();
if (xSemaphoreTake(commandMutex, pdMS_TO_TICKS(MUTEX_TIMEOUT_MS)) == pdTRUE)
{
executeCommand(line);
xSemaphoreGive(commandMutex);
}
}
while (rs485Serial.available() > 0)
{
String inData = rs485Serial.readStringUntil('\n');
if (xSemaphoreTake(commandMutex, pdMS_TO_TICKS(MUTEX_TIMEOUT_MS)) == pdTRUE)
{
executeCommand(inData);
xSemaphoreGive(commandMutex);
}
}
}