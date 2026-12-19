#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Update.h>
#include <PubSubClient.h>
#include <NimBLEDevice.h>
#include <FastLED.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <inttypes.h>
#include <math.h>
#include "secrets.h"

// ============================================================================
// HARDWARE-DEFINITIONEN (M5Stack Atom Lite - ESP32-PICO-D4)
// ============================================================================
#define PIN_LED             27
#define NUM_LEDS            1
#define PIN_BUTTON          39  // Input-only, externer Pull-Up auf PCB

// ============================================================================
// VERIFIZIERTE DIMPLEX MAPLETON 100 HANDLES
// ============================================================================
static const uint16_t HANDLE_SESSION_CLK    = 0x0012; // Session-Clock Init
static const uint16_t HANDLE_HEAT_MODE      = 0x0014; // 06 00..=Heizung AUS, 02 00..=Heizen EIN
static const uint16_t HANDLE_TARGET_TEMP    = 0x0018; // Zieltemperatur 1 (15..30 C, 2 Bytes LE)
static const uint16_t HANDLE_TARGET_TEMP2   = 0x0034; // Zieltemperatur 2 (15..30 C, 2 Bytes LE)
static const uint16_t HANDLE_POWER          = 0x0040; // 0x00=Aus, 0x01=Heizen+Flamme, 0x06=Nur Flamme
static const uint16_t HANDLE_FLAME_LEVEL    = 0x0042; // Flammenhoehe (1..6)
static const uint16_t HANDLE_CURRENT_TEMP   = 0x0055; // Raumtemperatur (3 Bytes: 01, Grad, Zehntel)
static const uint16_t HANDLE_HEATER_STATE   = 0x005F; // Heizluefter-Status (Byte 1 == 0x01 -> heizt)
static const uint16_t HANDLE_SOUND_VOL      = 0x0074; // Knistergeraeusch (0=Aus, 1..5=Lautstaerke)
static const uint16_t HANDLE_SESSION_UNLOCK = 0x0087; // Session-Unlock Handshake

// ============================================================================
// GLOBALE OBJEKTE & ZUSTANDSVARIABLEN
// ============================================================================
CRGB leds[NUM_LEDS];
WiFiClient g_wifi;
PubSubClient g_mqtt(g_wifi);
WebServer g_web(80);
Preferences prefs;

static NimBLEClient* g_client = nullptr;
static NimBLERemoteCharacteristic* g_heatMode = nullptr; // 0x0014
static NimBLERemoteCharacteristic* g_temp     = nullptr; // 0x0018
static NimBLERemoteCharacteristic* g_temp2    = nullptr; // 0x0034
static NimBLERemoteCharacteristic* g_ctrl     = nullptr; // 0x0040
static NimBLERemoteCharacteristic* g_lvl      = nullptr; // 0x0042
static NimBLERemoteCharacteristic* g_currTemp = nullptr; // 0x0055
static NimBLERemoteCharacteristic* g_heatSt   = nullptr; // 0x005F
static NimBLERemoteCharacteristic* g_vol      = nullptr; // 0x0074
static NimBLERemoteCharacteristic* g_h12      = nullptr; // 0x0012
static NimBLERemoteCharacteristic* g_h87      = nullptr; // 0x0087

// Thread-safe Flags zwischen Core 0 (NimBLE) und Core 1 (loop)
static volatile bool g_connected = false;
static volatile bool g_paired    = false;
static volatile bool g_evtConn   = false;
static volatile bool g_evtDisc   = false;
static volatile bool g_evtAuth   = false;
static volatile bool g_evtPinReq = false;
static volatile int  g_lastDiscReason = 0;

static bool g_ready      = false;
static bool g_initDone   = false;
static bool g_webStarted = false;

static uint32_t activePasskey   = DIMPLEX_DEFAULT_PIN;
static bool     useBondingFlag  = true;
static bool     bleAutoConnect  = true;  // True = Auto-Reconnect, False = Original-FB frei
static bool     triggerBleNow   = true;
static uint32_t lastBleTryMs    = 0;
static int      bleRssi         = 0;

// Fester C-Char-Ringpuffer fuer Log (keine Heap-Fragmentierung)
#define LOG_MAX_LINES 24
#define LOG_LINE_LEN  128
static char logLines[LOG_MAX_LINES][LOG_LINE_LEN];
static int  logHead = 0;
static char lastStatusMsg[LOG_LINE_LEN] = "System gestartet";

// On-Demand GATT-Dumper & Diff-Tool (nur auf manuellen Klick im Web-UI)
#define MAX_DUMP_CHARS   100
#define MAX_CHAR_VAL_LEN 32

struct CharEntry {
    uint16_t handle;
    char     uuid[40];
    uint8_t  props;
    uint8_t  len;
    uint8_t  val[MAX_CHAR_VAL_LEN];
};

static CharEntry snapBase[MAX_DUMP_CHARS];
static int       snapBaseCount = 0;
static CharEntry snapCurr[MAX_DUMP_CHARS];
static int       snapCurrCount = 0;

// Kamin-Zustaende
static uint8_t  stateMode          = 0x00;  // 0x00=Aus, 0x06=Nur Flamme, 0x01=Heizen+Flamme
static bool     statePower         = false;
static bool     stateWarmingUp     = false;
static uint32_t warmingUpStartMs   = 0;
static uint8_t  stateFlameLevel    = 3;     // 1..6
static uint8_t  stateSoundLevel    = 0;     // 0..5
static uint8_t  stateTargetTemp    = 21;    // 15..30 C
static float    stateCurrentTemp   = 21.0f; // Live-Raumtemperatur aus 0x0055
static bool     stateHeaterRunning = false; // Live-Heizluefter-Status aus 0x005F

// Sicherheits-Watchdogs & Ausfallsicheres Abschalten
static uint32_t heatActiveStartMs   = 0;
static bool     isHeatingActive     = false;
static uint32_t userTimerDurationMs = 0;
static uint32_t userTimerStartMs    = 0;
static bool     userTimerActive     = false;
static bool     pendingPowerOff     = false;
static uint32_t mqttConnectedAtMs   = 0;

// ============================================================================
// LOGGER & BLE SECURITY
// ============================================================================
void addLog(const char* fmt, ...) {
    char msg[104];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);

    snprintf(logLines[logHead], LOG_LINE_LEN, "[%5lu s] %s", millis() / 1000UL, msg);
    strlcpy(lastStatusMsg, msg, sizeof(lastStatusMsg));
    Serial.println(logLines[logHead]);
    logHead = (logHead + 1) % LOG_MAX_LINES;
}

void applyBleSecurity() {
    NimBLEDevice::setSecurityAuth(useBondingFlag, true, false);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_DISPLAY);
    NimBLEDevice::setSecurityPasskey(activePasskey);
    addLog("Security: PIN=%06" PRIu32 ", Bond=%s", activePasskey, useBondingFlag ? "ON" : "OFF");
}

// ============================================================================
// NIMBLE 2.x CALLBACKS (CORE 0 -> NUR ATOMARE FLAGS!)
// ============================================================================
class ClientCB : public NimBLEClientCallbacks {
    void onConnect(NimBLEClient*) override {
        g_connected = true;
        g_evtConn   = true;
    }

    void onDisconnect(NimBLEClient*, int reason) override {
        g_lastDiscReason = reason;
        g_connected = false;
        g_paired    = false;
        g_ready     = false;
        g_initDone  = false;
        g_heatMode = g_temp = g_temp2 = g_ctrl = g_lvl = g_currTemp = g_heatSt = g_vol = g_h12 = g_h87 = nullptr;
        g_evtDisc   = true;
    }

    void onPassKeyEntry(NimBLEConnInfo& ci) override {
        g_evtPinReq = true;
        NimBLEDevice::injectPassKey(ci, activePasskey);
    }

    void onConfirmPasskey(NimBLEConnInfo& ci, uint32_t) override {
        NimBLEDevice::injectConfirmPasskey(ci, true);
    }

    void onAuthenticationComplete(NimBLEConnInfo& ci) override {
        g_paired  = ci.isEncrypted();
        g_evtAuth = true;
    }
};

static ClientCB g_clientCB;

// ============================================================================
// LED-STATUSANZEIGE (GPIO27 SK6812)
// ============================================================================
void updateStatusLed(bool isConnectingNow) {
    static uint32_t lastLedMs = 0;
    static bool blinkPhase = false;
    uint32_t now = millis();
    if (!isConnectingNow && (uint32_t)(now - lastLedMs) < 250) return;
    lastLedMs = now;
    blinkPhase = !blinkPhase;

    if (isConnectingNow) {
        leds[0] = CRGB(0, 0, 255); // Hellblau = Verbindungsaufbau
    } else if (g_ready) {
        if (isHeatingActive) {
            leds[0] = stateHeaterRunning ? CRGB(255, 0, 0) : CRGB(180, 30, 0);
        } else if (statePower) {
            leds[0] = stateWarmingUp ? (blinkPhase ? CRGB(255, 100, 0) : CRGB(60, 20, 0)) : CRGB(255, 90, 0);
        } else {
            leds[0] = CRGB(0, 60, 0); // Gruen = Verbunden & Standby
        }
    } else if (WiFi.status() != WL_CONNECTED || !g_mqtt.connected()) {
        leds[0] = blinkPhase ? CRGB(180, 140, 0) : CRGB(20, 15, 0); // Gelb pulsierend
    } else if (!bleAutoConnect) {
        leds[0] = CRGB(50, 0, 50); // Lila = Original-Fernbedienung frei
    } else {
        leds[0] = CRGB(0, 0, 45);  // Dunkelblau = Wartet auf Reconnect
    }
    FastLED.show();
}

// ============================================================================
// BLE GATT RESOLVE, SESSION INIT & ON-DEMAND DUMPER
// ============================================================================
static void sendInit() {
    uint8_t i12[] = {0x14, 0x13, 0x01, 0x01, 0x00, 0x0a, 0x01, 0x07};
    uint8_t a87[] = {0x01, 0x01, 0x00};
    uint8_t b87[] = {0x00, 0x00, 0x00};

    addLog("Sende Session-Init Handshake (0x0012 & 0x0087)...");
    if (g_h12) g_h12->writeValue(i12, sizeof(i12), true);
    if (g_h87) {
        g_h87->writeValue(a87, sizeof(a87), true);
        delay(120);
        g_h87->writeValue(b87, sizeof(b87), true);
    }
    g_initDone = true;
}

static bool resolveChars() {
    g_heatMode = g_temp = g_temp2 = g_ctrl = g_lvl = g_currTemp = g_heatSt = g_vol = g_h12 = g_h87 = nullptr;
    for (auto* s : g_client->getServices(true)) {
        for (auto* c : s->getCharacteristics(true)) {
            uint16_t h = c->getHandle();
            if      (h == HANDLE_HEAT_MODE)      g_heatMode = c;
            else if (h == HANDLE_TARGET_TEMP)    g_temp     = c;
            else if (h == HANDLE_TARGET_TEMP2)   g_temp2    = c;
            else if (h == HANDLE_POWER)          g_ctrl     = c;
            else if (h == HANDLE_FLAME_LEVEL)    g_lvl      = c;
            else if (h == HANDLE_CURRENT_TEMP)   g_currTemp = c;
            else if (h == HANDLE_HEATER_STATE)   g_heatSt   = c;
            else if (h == HANDLE_SOUND_VOL)      g_vol      = c;
            else if (h == HANDLE_SESSION_CLK)    g_h12      = c;
            else if (h == HANDLE_SESSION_UNLOCK) g_h87      = c;
        }
    }
    addLog("Handles OK: 14=%d 18=%d 34=%d 40=%d 42=%d 55=%d 5F=%d 74=%d",
           g_heatMode != nullptr, g_temp != nullptr, g_temp2 != nullptr,
           g_ctrl != nullptr, g_lvl != nullptr, g_currTemp != nullptr,
           g_heatSt != nullptr, g_vol != nullptr);
    return (g_ctrl != nullptr);
}

static void readAllCharacteristics(bool saveAsBase) {
    if (!g_client || !g_client->isConnected()) {
        addLog("Dump nicht moeglich: BLE nicht verbunden!");
        return;
    }
    addLog("Lese alle GATT-Register%s...", saveAsBase ? " (+ Snapshot)" : "");
    snapCurrCount = 0;

    for (auto* s : g_client->getServices(false)) {
        for (auto* c : s->getCharacteristics(false)) {
            if (snapCurrCount >= MAX_DUMP_CHARS) break;
            CharEntry& e = snapCurr[snapCurrCount++];
            e.handle = c->getHandle();
            strlcpy(e.uuid, c->getUUID().toString().c_str(), sizeof(e.uuid));

            e.props = 0;
            if (c->canRead())            e.props |= 0x01;
            if (c->canWrite())           e.props |= 0x02;
            if (c->canWriteNoResponse()) e.props |= 0x04;
            if (c->canNotify())          e.props |= 0x08;
            if (c->canIndicate())        e.props |= 0x10;

            e.len = 0;
            if (c->canRead()) {
                NimBLEAttValue val = c->readValue();
                size_t copyLen = val.length();
                if (copyLen > MAX_CHAR_VAL_LEN) copyLen = MAX_CHAR_VAL_LEN;
                if (copyLen > 0) memcpy(e.val, val.data(), copyLen);
                e.len = (uint8_t)copyLen;
            }
        }
    }

    if (saveAsBase || snapBaseCount == 0) {
        memcpy(snapBase, snapCurr, sizeof(CharEntry) * snapCurrCount);
        snapBaseCount = snapCurrCount;
    }
    addLog("Fertig: %d Register gelesen!", snapCurrCount);
}

static void formatHex(const uint8_t* data, uint8_t len, char* out, size_t outSize) {
    size_t pos = 0;
    out[0] = '\0';
    for (uint8_t i = 0; i < len && pos + 4 < outSize; i++) {
        pos += snprintf(out + pos, outSize - pos, "%02X ", data[i]);
    }
    if (len == 0) strlcpy(out, "(leer/write-only)", outSize);
}

// ============================================================================
// SCHALT-FUNKTIONEN (VERIFIZIERT FUER MAPLETON 100)
// ============================================================================
static void bleSetTargetTemp(uint8_t temp) {
    if (!g_ready) return;
    if (!g_initDone) sendInit();
    if (temp < 15) temp = 15;
    if (temp > 30) temp = 30;
    stateTargetTemp = temp;
    uint8_t buf[2] = { temp, 0x00 };
    if (g_temp)  g_temp->writeValue(buf, sizeof(buf), true);
    if (g_temp2) g_temp2->writeValue(buf, sizeof(buf), true);
    addLog("Zieltemperatur (0x0018 & 0x0034) -> %u C (%02X 00)", temp, temp);
}

static bool bleSetMode(uint8_t newMode) {
    if (!g_ready || !g_ctrl) {
        addLog("FEHLER: Kamin nicht verbunden!");
        return false;
    }
    if (!g_initDone) sendInit();

    bool wasOff = (stateMode == 0x00);

    if (newMode == 0x00) {
        uint8_t hmOff[6] = { 0x06, 0x00, 0x00, 0x00, 0x00, 0x00 };
        if (g_heatMode) g_heatMode->writeValue(hmOff, sizeof(hmOff), true);
        delay(60);
        uint8_t pOff = 0x00;
        bool ok = g_ctrl->writeValue(&pOff, 1, true);

        if (ok) {
            stateMode          = 0x00;
            statePower         = false;
            isHeatingActive    = false;
            stateHeaterRunning = false;
            stateWarmingUp     = false;
            pendingPowerOff    = false;
            addLog("Modus -> ALLES AUS (0x0014=06, 0x0040=00)");
        }
        return ok;

    } else if (newMode == 0x01) {
        pendingPowerOff = false;
        uint8_t tBuf[2] = { stateTargetTemp, 0x00 };
        if (g_temp)  g_temp->writeValue(tBuf, sizeof(tBuf), true);
        if (g_temp2) g_temp2->writeValue(tBuf, sizeof(tBuf), true);

        uint8_t hmOn[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x00 };
        if (g_heatMode) g_heatMode->writeValue(hmOn, sizeof(hmOn), true);
        delay(60);
        uint8_t pHeat = 0x01;
        bool ok = g_ctrl->writeValue(&pHeat, 1, true);

        if (ok) {
            if (wasOff) {
                stateWarmingUp = true;
                warmingUpStartMs = millis();
            }
            if (!isHeatingActive) heatActiveStartMs = millis();
            stateMode       = 0x01;
            statePower      = true;
            isHeatingActive = true;
            addLog("Modus -> HEIZEN EIN (0x0014=02, 0x0040=01, Soll=%u C)", stateTargetTemp);
        }
        return ok;

    } else {
        pendingPowerOff = false;
        uint8_t hmOff[6] = { 0x06, 0x00, 0x00, 0x00, 0x00, 0x00 };
        if (g_heatMode) g_heatMode->writeValue(hmOff, sizeof(hmOff), true);
        delay(60);
        uint8_t pFlame = 0x06;
        bool ok = g_ctrl->writeValue(&pFlame, 1, true);

        if (ok) {
            if (wasOff) {
                stateWarmingUp = true;
                warmingUpStartMs = millis();
            }
            stateMode          = 0x06;
            statePower         = true;
            isHeatingActive    = false;
            stateHeaterRunning = false;
            addLog("Modus -> NUR FLAMME / HEIZUNG AUS (0x0014=06, 0x0040=06)");
        }
        return ok;
    }
}

static void bleSetLevel(uint8_t level) {
    if (!g_ready || !g_lvl) return;
    if (!g_initDone) sendInit();
    if (level < 1) level = 1;
    if (level > 6) level = 6;
    stateFlameLevel = level;
    g_lvl->writeValue(&level, 1, true);
    addLog("Flammenhoehe (0x0042) -> %u", level);
}

static void bleSetVolume(uint8_t v) {
    if (!g_ready || !g_vol) return;
    if (!g_initDone) sendInit();
    if (v > 5) v = 5;
    stateSoundLevel = v;
    g_vol->writeValue(&v, 1, true);
    addLog("Knistergeraeusch (0x0074) -> %u", v);
}

static void bleWriteRawHandle(uint16_t targetHandle, const uint8_t* data, size_t len) {
    if (!g_ready || !g_client || !g_client->isConnected()) return;
    if (!g_initDone) sendInit();
    for (auto* s : g_client->getServices(false)) {
        for (auto* c : s->getCharacteristics(false)) {
            if (c->getHandle() == targetHandle) {
                bool ok = c->writeValue(data, len, true);
                addLog("RAW Write 0x%04X (%u B) -> %s", targetHandle, (unsigned)len, ok ? "OK" : "FAIL");
                return;
            }
        }
    }
    addLog("RAW Write: Handle 0x%04X nicht gefunden!", targetHandle);
}

void publishState(); // Forward-Deklaration

void triggerEmergencyOff(const char* reason) {
    addLog("NOT-AUS / TIMER: %s", reason);
    userTimerActive = false;
    pendingPowerOff = true;
    if (g_ready && g_ctrl) {
        if (bleSetMode(0x00)) {
            pendingPowerOff = false;
        }
    } else {
        addLog("BLE gerade getrennt -> schalte sofort nach Reconnect ab!");
    }
    publishState();
}

// ============================================================================
// MQTT STATE & HOME ASSISTANT AUTO-DISCOVERY
// ============================================================================
void publishBleAvailability() {
    if (!g_mqtt.connected()) return;
    g_mqtt.publish("dimplex_mapleton/ble_avail", g_ready ? "online" : "offline", true);
}

void publishState() {
    if (!g_mqtt.connected()) return;

    JsonDocument doc;
    doc["power"]        = statePower ? "ON" : "OFF";
    doc["warming_up"]   = stateWarmingUp ? "ON" : "OFF";
    doc["flame_level"]  = stateFlameLevel;
    doc["sound_level"]  = stateSoundLevel;
    doc["climate_mode"] = isHeatingActive ? "heat" : "off";
    doc["target_temp"]  = stateTargetTemp;
    doc["current_temp"] = roundf(stateCurrentTemp * 10.0f) / 10.0f;

    const char* hvacAct = "off";
    if (isHeatingActive) {
        hvacAct = stateHeaterRunning ? "heating" : "idle";
    }
    doc["hvac_action"]  = hvacAct;

    doc["ble_auto"]     = bleAutoConnect ? "ON" : "OFF";
    doc["ble_rssi"]     = bleRssi;

    uint32_t remMin = 0;
    if (userTimerActive) {
        uint32_t elapsed = millis() - userTimerStartMs;
        if (elapsed < userTimerDurationMs) {
            remMin = (userTimerDurationMs - elapsed + 59999UL) / 60000UL;
        }
    }
    doc["timer_remaining_min"] = remMin;
    doc["ble_status"] = g_ready ? "Verbunden" : (!bleAutoConnect ? "Pausiert (FB aktiv)" : (g_connected ? "Authentifiziere..." : "Getrennt"));
    doc["last_disc_reason"] = g_lastDiscReason;
    doc["last_log"] = lastStatusMsg;

    char buf[768];
    serializeJson(doc, buf, sizeof(buf));
    g_mqtt.publish("dimplex_mapleton/state", buf, false);
}

static void buildDeviceJson(char* out, size_t outSize) {
    snprintf(out, outSize,
             "\"dev\":{\"ids\":[\"dimplex_mapleton\"],\"name\":\"Dimplex Mapleton 100\","
             "\"mf\":\"Dimplex\",\"mdl\":\"Mapleton 100 Opti-myst (Atom BLE Bridge)\","
             "\"sw\":\"V3.2\",\"cu\":\"http://%s/\"}",
             WiFi.localIP().toString().c_str());
}

void publishDiscoveryLight() {
    char devJson[256];
    buildDeviceJson(devJson, sizeof(devJson));

    char payload[1280];
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Flammeneffekt\",\"uniq_id\":\"dimplex_mapleton_light\","
             "\"avty\":[{\"t\":\"dimplex_mapleton/status\"},{\"t\":\"dimplex_mapleton/ble_avail\"}],\"avty_mode\":\"all\","
             "\"cmd_t\":\"dimplex_mapleton/cmd/light_power\","
             "\"stat_t\":\"dimplex_mapleton/state\",\"stat_val_tpl\":\"{{ value_json.power }}\","
             "\"bri_cmd_t\":\"dimplex_mapleton/cmd/flame\","
             "\"bri_stat_t\":\"dimplex_mapleton/state\",\"bri_val_tpl\":\"{{ value_json.flame_level }}\","
             "\"bri_scl\":6,\"on_cmd_type\":\"first\","
             "\"ic\":\"mdi:fireplace\",%s}",
             devJson);

    g_mqtt.publish("homeassistant/light/dimplex_mapleton/flame/config", payload, true);
}

void publishDiscoveryClimate() {
    char devJson[256];
    buildDeviceJson(devJson, sizeof(devJson));

    char payload[1536];
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Kaminheizung\",\"uniq_id\":\"dimplex_mapleton_climate\","
             "\"avty\":[{\"t\":\"dimplex_mapleton/status\"},{\"t\":\"dimplex_mapleton/ble_avail\"}],\"avty_mode\":\"all\","
             "\"modes\":[\"off\",\"heat\"],"
             "\"mode_cmd_t\":\"dimplex_mapleton/cmd/climate_mode\","
             "\"mode_stat_t\":\"dimplex_mapleton/state\",\"mode_stat_tpl\":\"{{ value_json.climate_mode }}\","
             "\"temp_cmd_t\":\"dimplex_mapleton/cmd/target_temp\","
             "\"temp_stat_t\":\"dimplex_mapleton/state\",\"temp_stat_tpl\":\"{{ value_json.target_temp }}\","
             "\"curr_temp_t\":\"dimplex_mapleton/state\",\"curr_temp_tpl\":\"{{ value_json.current_temp }}\","
             "\"act_t\":\"dimplex_mapleton/state\",\"act_tpl\":\"{{ value_json.hvac_action }}\","
             "\"min_temp\":15,\"max_temp\":30,\"temp_step\":1,\"temp_unit\":\"C\","
             "\"ic\":\"mdi:radiator\",%s}",
             devJson);

    g_mqtt.publish("homeassistant/climate/dimplex_mapleton/heater/config", payload, true);
}

void publishDiscoveryEntity(const char* component, const char* objId, const char* name,
                            const char* cmdPart, const char* valTpl,
                            const char* extraJson, bool requireBle, const char* entCat) {
    char topic[128];
    snprintf(topic, sizeof(topic), "homeassistant/%s/dimplex_mapleton/%s/config", component, objId);

    const char* avtyPart = requireBle
        ? "\"avty\":[{\"t\":\"dimplex_mapleton/status\"},{\"t\":\"dimplex_mapleton/ble_avail\"}],\"avty_mode\":\"all\","
        : "\"avty_t\":\"dimplex_mapleton/status\",";

    char statPart[192] = "";
    if (valTpl != nullptr) {
        snprintf(statPart, sizeof(statPart), "\"stat_t\":\"dimplex_mapleton/state\",\"val_tpl\":\"%s\",", valTpl);
    }

    char catPart[64] = "";
    if (entCat != nullptr) {
        snprintf(catPart, sizeof(catPart), "\"ent_cat\":\"%s\",", entCat);
    }

    char devJson[256];
    buildDeviceJson(devJson, sizeof(devJson));

    char payload[1280];
    snprintf(payload, sizeof(payload),
             "{\"name\":\"%s\",\"uniq_id\":\"dimplex_mapleton_%s\","
             "%s%s%s%s%s%s}",
             name, objId,
             avtyPart,
             statPart,
             cmdPart ? cmdPart : "",
             catPart,
             extraJson ? extraJson : "",
             devJson);

    g_mqtt.publish(topic, payload, true);
}

void publishHaAutoDiscovery() {
    publishDiscoveryLight();
    publishDiscoveryClimate();

    publishDiscoveryEntity("sensor", "room_temp", "Raumtemperatur (Kamin)",
                           nullptr, "{{ value_json.current_temp }}",
                           "\"dev_cla\":\"temperature\",\"stat_cla\":\"measurement\",\"unit_of_meas\":\"°C\",", true, nullptr);

    publishDiscoveryEntity("number", "sound", "Knistergeräusch",
                           "\"cmd_t\":\"dimplex_mapleton/cmd/sound\",",
                           "{{ value_json.sound_level }}",
                           "\"min\":0,\"max\":5,\"step\":1,\"mode\":\"slider\",\"ic\":\"mdi:volume-high\",", true, nullptr);

    publishDiscoveryEntity("number", "timer_min", "Abschalt-Timer",
                           "\"cmd_t\":\"dimplex_mapleton/cmd/timer_min\",",
                           "{{ value_json.timer_remaining_min }}",
                           "\"min\":0,\"max\":480,\"step\":1,\"mode\":\"box\",\"unit_of_meas\":\"min\",\"ic\":\"mdi:timer-outline\",", true, nullptr);

    publishDiscoveryEntity("binary_sensor", "warming_up", "Aufwärmphase (45s)",
                           nullptr, "{{ value_json.warming_up }}",
                           "\"dev_cla\":\"running\",\"ic\":\"mdi:progress-clock\",", true, nullptr);

    publishDiscoveryEntity("switch", "ble_auto", "BLE-Verbindung aktiv (AUS = Original-FB frei)",
                           "\"cmd_t\":\"dimplex_mapleton/cmd/ble_auto\",",
                           "{{ value_json.ble_auto }}",
                           "\"ic\":\"mdi:bluetooth-settings\",", false, "config");

    publishDiscoveryEntity("button", "connect_now", "BLE sofort neu verbinden",
                           "\"cmd_t\":\"dimplex_mapleton/cmd/connect_now\",\"pl_prs\":\"PRESS\",",
                           nullptr,
                           "\"ic\":\"mdi:bluetooth-connect\",", false, "config");

    publishDiscoveryEntity("sensor", "ble_status", "BLE Status",
                           nullptr, "{{ value_json.ble_status }}",
                           "\"ic\":\"mdi:bluetooth\",", false, "diagnostic");

    publishDiscoveryEntity("sensor", "ble_rssi", "BLE Signalstärke",
                           nullptr, "{{ value_json.ble_rssi }}",
                           "\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\",", true, "diagnostic");

    publishDiscoveryEntity("sensor", "last_log", "Diagnose-Log",
                           nullptr, "{{ value_json.last_log }}",
                           "\"ic\":\"mdi:console\",", false, "diagnostic");

    publishDiscoveryEntity("sensor", "smp_status", "Letzter Disconnect-Code",
                           nullptr, "{{ value_json.last_disc_reason }}",
                           "\"ic\":\"mdi:shield-key\",", false, "diagnostic");

    addLog("MQTT Auto-Discovery (V3.2) an Home Assistant gesendet!");
}

// ============================================================================
// SCHNELLES LIVE-POLLING
// ============================================================================
static void pollAndPublish() {
    if (!g_ready || !g_ctrl) return;

    if (g_client && g_client->isConnected()) {
        bleRssi = g_client->getRssi();
    }

    uint8_t hm = 0x06;
    if (g_heatMode) {
        NimBLEAttValue hmv = g_heatMode->readValue();
        if (hmv.length() >= 1) hm = hmv[0];
    }

    NimBLEAttValue v = g_ctrl->readValue();
    if (v.length() >= 1) {
        uint8_t m = v[0];
        bool nowPower = (m != 0x00);
        bool nowHeat  = (nowPower && (m == 0x01 || hm == 0x02));

        if (!statePower && nowPower) {
            stateWarmingUp = true;
            warmingUpStartMs = millis();
        } else if (!nowPower) {
            stateWarmingUp = false;
        }
        if (!isHeatingActive && nowHeat) {
            heatActiveStartMs = millis();
        }

        stateMode       = nowHeat ? 0x01 : (nowPower ? 0x06 : 0x00);
        statePower      = nowPower;
        isHeatingActive = nowHeat;
    }

    if (g_lvl) {
        NimBLEAttValue lv = g_lvl->readValue();
        if (lv.length() >= 1 && lv[0] >= 1 && lv[0] <= 6) stateFlameLevel = lv[0];
    }

    if (g_temp) {
        NimBLEAttValue tv = g_temp->readValue();
        if (tv.length() >= 1 && tv[0] >= 15 && tv[0] <= 30) stateTargetTemp = tv[0];
    }

    if (g_currTemp) {
        NimBLEAttValue cv = g_currTemp->readValue();
        if (cv.length() >= 3 && cv[1] < 60 && cv[2] <= 9) {
            stateCurrentTemp = (float)cv[1] + ((float)cv[2] / 10.0f);
        }
    }

    if (g_heatSt) {
        NimBLEAttValue hv = g_heatSt->readValue();
        if (hv.length() >= 2) {
            stateHeaterRunning = (isHeatingActive && hv[1] == 0x01);
        }
    }

    if (g_vol) {
        NimBLEAttValue vv = g_vol->readValue();
        if (vv.length() >= 1 && vv[0] <= 5) stateSoundLevel = vv[0];
    }

    publishState();
}

// ============================================================================
// STREAMING WEB-KONSOLE (STEUERUNG, REGISTER-DIFF & WEB-OTA)
// ============================================================================
void handleWebRoot() {
    g_web.setContentLength(CONTENT_LENGTH_UNKNOWN);
    g_web.send(200, "text/html", "");

    g_web.sendContent(
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Dimplex Mapleton 100 - V3.2</title>"
        "<style>body{font-family:sans-serif;max-width:900px;margin:14px auto;padding:0 12px;background:#181a1b;color:#eee}"
        "h2{color:#ff7b00}.card{background:#242729;padding:12px;border-radius:8px;margin-bottom:12px}"
        ".btn{display:inline-block;padding:8px 12px;margin:3px;background:#ff7b00;color:#fff;text-decoration:none;border-radius:6px;font-weight:bold;border:none;cursor:pointer}"
        ".sec{background:#3a3f44}.grn{background:#28a745}.red{background:#c82333}.blu{background:#007bff}"
        "pre{background:#111;padding:10px;border-radius:6px;overflow-x:auto;font-size:12px;color:#0f0;line-height:1.4}"
        ".diff{color:#ffeb3b;font-weight:bold}input{padding:6px;border-radius:4px;border:1px solid #555;background:#111;color:#fff}</style></head><body>"
        "<h2>Dimplex Mapleton 100 - V3.2 Home Assistant Bridge</h2>"
    );

    char buf[512];
    const char* modeTxt = isHeatingActive ? (stateHeaterRunning ? "HEIZT AKTIV" : "HEIZMODUS (BEREIT)") : (statePower ? "NUR FLAMME" : "AUS");
    snprintf(buf, sizeof(buf),
             "<div class='card'><b>BLE:</b> %s (%d dBm) &nbsp;|&nbsp; <b>Modus:</b> <code>%s</code>"
             " &nbsp;|&nbsp; <b>Ist:</b> <code>%.1f &deg;C</code> &nbsp;|&nbsp; <b>Soll:</b> <code>%u &deg;C</code>"
             " &nbsp;|&nbsp; <b>Flamme:</b> <code>%u/6</code> &nbsp;|&nbsp; <b>Sound:</b> <code>%u/5</code></div>",
             g_ready ? "<span style='color:#28a745'>VERBUNDEN</span>" : "<span style='color:#ff5252'>GETRENNT</span>",
             bleRssi, modeTxt, stateCurrentTemp, stateTargetTemp, stateFlameLevel, stateSoundLevel);
    g_web.sendContent(buf);

    g_web.sendContent(
        "<div class='card'><b>1. Schnellsteuerung &amp; BLE:</b><br>"
        "<a class='btn grn' href='/act?mode=flame'>Nur Flamme</a> "
        "<a class='btn red' href='/act?mode=heat'>Heizen EIN</a> "
        "<a class='btn sec' href='/act?mode=off'>Alles AUS</a><br><br>"
        "<a class='btn blu' href='/act?cmd=connect'>BLE Verbinden</a> "
        "<a class='btn sec' href='/act?cmd=disconnect'>BLE Trennen (Original-FB frei)</a> "
        "<a class='btn sec' href='/'>Refresh</a></div>"
    );

    g_web.sendContent(
        "<div class='card'><b>2. Firmware-Update per Browser (Web-OTA):</b><br>"
        "<form method='POST' action='/update' enctype='multipart/form-data' style='margin-top:8px'>"
        "<input type='file' name='update' accept='.bin'> "
        "<button type='submit' class='btn blu'>.bin hochladen &amp; flashen</button></form></div>"
    );

    g_web.sendContent("<div class='card'><b>3. Diagnose-Log:</b><pre>");
    for (int i = 0; i < LOG_MAX_LINES; i++) {
        int idx = (logHead + i) % LOG_MAX_LINES;
        if (logLines[idx][0] != '\0') {
            g_web.sendContent(logLines[idx]);
            g_web.sendContent("\n");
        }
    }
    g_web.sendContent("</pre></div>");

    g_web.sendContent(
        "<div class='card'><b>4. Register-Diff &amp; RAW-Write (Experten-Werkzeug):</b><br>"
        "<a class='btn blu' href='/act?cmd=snap'>1. Snapshot speichern</a> "
        "<a class='btn' href='/act?cmd=read'>2. Neu lesen &amp; DIFF zeigen</a>"
        "<form action='/act' method='get' style='margin-top:10px'>"
        "RAW Handle (Hex): <input type='text' name='rawh' placeholder='0074' style='width:70px'> "
        "Bytes (Hex): <input type='text' name='rawd' placeholder='03' style='width:120px'> "
        "<button type='submit' class='btn sec'>Senden</button></form>"
        "<pre class='diff'>"
    );

    int diffCount = 0;
    for (int i = 0; i < snapCurrCount; i++) {
        const CharEntry& c = snapCurr[i];
        const CharEntry* b = nullptr;
        for (int j = 0; j < snapBaseCount; j++) {
            if (snapBase[j].handle == c.handle) { b = &snapBase[j]; break; }
        }
        bool changed = (!b) || (b->len != c.len) || (c.len > 0 && memcmp(b->val, c.val, c.len) != 0);
        if (changed) {
            diffCount++;
            char oldHex[104], newHex[104];
            if (b) formatHex(b->val, b->len, oldHex, sizeof(oldHex));
            else strlcpy(oldHex, "(neu)", sizeof(oldHex));
            formatHex(c.val, c.len, newHex, sizeof(newHex));
            snprintf(buf, sizeof(buf), "0x%04X (%s):\n  VORHER:  %s\n  NACHHER: %s\n\n",
                     c.handle, c.uuid, oldHex, newHex);
            g_web.sendContent(buf);
        }
    }
    if (snapCurrCount == 0) g_web.sendContent("(Kein Dump geladen)\n");
    else if (diffCount == 0) g_web.sendContent("(Keine Aenderungen seit Snapshot)\n");
    g_web.sendContent("</pre></div></body></html>");
    g_web.sendContent("");
}

void handleWebAct() {
    if (g_web.hasArg("mode")) {
        String m = g_web.arg("mode");
        if      (m == "flame") bleSetMode(0x06);
        else if (m == "heat")  bleSetMode(0x01);
        else if (m == "off")   bleSetMode(0x00);
    }
    if (g_web.hasArg("cmd")) {
        String c = g_web.arg("cmd");
        if (c == "connect") {
            bleAutoConnect = true;
            triggerBleNow = true;
            addLog("Web: BLE aktiviert");
        } else if (c == "disconnect") {
            bleAutoConnect = false;
            if (g_client && g_client->isConnected()) g_client->disconnect();
            addLog("Web: BLE getrennt (Original-FB frei)");
        } else if (c == "snap") {
            readAllCharacteristics(true);
        } else if (c == "read") {
            readAllCharacteristics(false);
        }
    }
    if (g_web.hasArg("rawh") && g_web.hasArg("rawd")) {
        uint16_t h = (uint16_t)strtoul(g_web.arg("rawh").c_str(), nullptr, 16);
        String dStr = g_web.arg("rawd");
        uint8_t data[16];
        size_t len = 0;
        const char* p = dStr.c_str();
        while (*p && len < sizeof(data)) {
            while (*p == ' ' || *p == ',') p++;
            if (!*p) break;
            char* endp = nullptr;
            unsigned long b = strtoul(p, &endp, 16);
            if (endp == p) break;
            data[len++] = (uint8_t)b;
            p = endp;
        }
        if (h > 0 && len > 0) bleWriteRawHandle(h, data, len);
    }
    publishState();
    g_web.sendHeader("Location", "/");
    g_web.send(303);
}

// ============================================================================
// MQTT CALLBACK
// ============================================================================
void onMqttMessage(char* topic, byte* payload, unsigned int length) {
    if (length == 0 || length >= 128) return;
    if ((uint32_t)(millis() - mqttConnectedAtMs) < 2000UL) return;

    char msg[128];
    memcpy(msg, payload, length);
    msg[length] = '\0';

    if (strcmp(topic, "dimplex_mapleton/cmd/connect_now") == 0) {
        bleAutoConnect = true;
        triggerBleNow = true;
        addLog("MQTT: BLE sofort verbinden");
    } else if (strcmp(topic, "dimplex_mapleton/cmd/ble_auto") == 0) {
        bleAutoConnect = (strcasecmp(msg, "ON") == 0);
        if (bleAutoConnect) {
            triggerBleNow = true;
            addLog("MQTT: BLE aktiviert");
        } else {
            if (g_client && g_client->isConnected()) g_client->disconnect();
            addLog("MQTT: BLE pausiert (Original-FB frei)");
        }
    } else if (strcmp(topic, "dimplex_mapleton/cmd/light_power") == 0) {
        bool on = (strcasecmp(msg, "ON") == 0);
        if (on) {
            if (stateMode == 0x00) bleSetMode(0x06);
        } else {
            bleSetMode(0x00);
        }
    } else if (strcmp(topic, "dimplex_mapleton/cmd/flame") == 0) {
        int lvl = atoi(msg);
        if (lvl <= 0) {
            bleSetMode(0x00);
        } else {
            if (stateMode == 0x00) bleSetMode(0x06);
            bleSetLevel((uint8_t)lvl);
        }
    } else if (strcmp(topic, "dimplex_mapleton/cmd/climate_mode") == 0) {
        if (strcasecmp(msg, "heat") == 0) {
            bleSetMode(0x01);
        } else if (strcasecmp(msg, "off") == 0) {
            if (isHeatingActive) bleSetMode(0x06);
        }
    } else if (strcmp(topic, "dimplex_mapleton/cmd/target_temp") == 0) {
        int t = (int)lroundf(atof(msg));
        if (t < 15) t = 15;
        if (t > 30) t = 30;
        bleSetTargetTemp((uint8_t)t);
    } else if (strcmp(topic, "dimplex_mapleton/cmd/sound") == 0) {
        bleSetVolume((uint8_t)atoi(msg));
    } else if (strcmp(topic, "dimplex_mapleton/cmd/timer_min") == 0) {
        int mins = (int)lroundf(atof(msg));
        if (mins <= 0) {
            userTimerActive = false;
            pendingPowerOff = false;
            addLog("Abschalt-Timer geloescht");
        } else {
            if (mins > 480) mins = 480;
            userTimerDurationMs = (uint32_t)mins * 60000UL;
            userTimerStartMs = millis();
            userTimerActive = true;
            pendingPowerOff = false;
            addLog("Abschalt-Timer gestellt: %d Min.", mins);
        }
    }
    publishState();
}

// ============================================================================
// BLE CONNECT & HARDWARE-TASTER
// ============================================================================
static void bleConnectOnce() {
    if (g_connected) return;
    lastBleTryMs = millis();

    if (!g_client) {
        g_client = NimBLEDevice::createClient();
        g_client->setClientCallbacks(&g_clientCB, false);
        g_client->setConnectTimeout(3000);
    }

    updateStatusLed(true);
    NimBLEAddress target(DIMPLEX_BLE_MAC, BLE_ADDR_PUBLIC);
    addLog("BLE Connect -> %s...", DIMPLEX_BLE_MAC);

    if (!g_client->connect(target)) {
        addLog("BLE Connect fehlgeschlagen (retry in 20s)");
        updateStatusLed(false);
        return;
    }

    if (!g_client->secureConnection()) {
        addLog("BLE Auth fehlgeschlagen (Code %d)", g_lastDiscReason);
        updateStatusLed(false);
        return;
    }
    updateStatusLed(false);
}

void handleButtonGpio39() {
    static bool lastBtnState = HIGH;
    static uint32_t pressStartMs = 0;
    static bool longPressHandled = false;

    bool currentBtn = digitalRead(PIN_BUTTON);
    uint32_t now = millis();

    if (lastBtnState == HIGH && currentBtn == LOW) {
        pressStartMs = now;
        longPressHandled = false;
    } else if (currentBtn == LOW && !longPressHandled) {
        if ((uint32_t)(now - pressStartMs) >= 5000UL) {
            longPressHandled = true;
            addLog("5s Taster -> Loesche BLE-Bonds & Reboot!");
            leds[0] = CRGB(255, 0, 255);
            FastLED.show();
            NimBLEDevice::deleteAllBonds();
            delay(300);
            ESP.restart();
        }
    } else if (lastBtnState == LOW && currentBtn == HIGH) {
        uint32_t heldMs = now - pressStartMs;
        if (heldMs >= 50 && !longPressHandled) {
            bleAutoConnect = !bleAutoConnect;
            if (bleAutoConnect) {
                addLog("Taster -> BLE aktivieren!");
                triggerBleNow = true;
            } else {
                addLog("Taster -> BLE trennen (Original-FB frei)!");
                if (g_client && g_client->isConnected()) g_client->disconnect();
            }
            publishState();
        }
    }
    lastBtnState = currentBtn;
}

// ============================================================================
// SETUP & LOOP
// ============================================================================
void setup() {
    Serial.begin(115200);
    delay(300);
    memset(logLines, 0, sizeof(logLines));
    addLog("Dimplex Mapleton 100 Bridge V3.2 gestartet");

    pinMode(PIN_BUTTON, INPUT);

    FastLED.addLeds<SK6812, PIN_LED, GRB>(leds, NUM_LEDS);
    FastLED.setBrightness(60);
    leds[0] = CRGB(180, 140, 0);
    FastLED.show();

    prefs.begin("dimplex", false);
    activePasskey  = prefs.getUInt("passkey", DIMPLEX_DEFAULT_PIN);
    useBondingFlag = prefs.getBool("bond", true);

    NimBLEDevice::init("dimplex-atom");
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
    applyBleSecurity();

    WiFi.mode(WIFI_STA);
    WiFi.setHostname("dimplex-atom-bridge");
    WiFi.setSleep(false);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    g_mqtt.setBufferSize(2048);
    g_mqtt.setServer(MQTT_HOST, MQTT_PORT);
    g_mqtt.setCallback(onMqttMessage);

    g_web.on("/", handleWebRoot);
    g_web.on("/act", handleWebAct);

    g_web.on("/update", HTTP_POST, []() {
        bool ok = !Update.hasError();
        String msg = ok ? "OTA OK! Atom startet neu..." : ("OTA FEHLER: " + String(Update.errorString()));
        g_web.send(200, "text/plain", msg);
        delay(500);
        if (ok) ESP.restart();
    }, []() {
        HTTPUpload& upload = g_web.upload();
        if (upload.status == UPLOAD_FILE_START) {
            addLog("OTA Start: %s", upload.filename.c_str());
            if (g_client && g_client->isConnected()) g_client->disconnect();
            if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
        } else if (upload.status == UPLOAD_FILE_WRITE) {
            if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) Update.printError(Serial);
        } else if (upload.status == UPLOAD_FILE_END) {
            if (Update.end(true)) addLog("OTA fertig (%u B)!", upload.totalSize);
            else Update.printError(Serial);
        }
    });
}

void loop() {
    uint32_t now = millis();

    handleButtonGpio39();
    updateStatusLed(false);

    if (g_evtConn) { g_evtConn = false; addLog("BLE physisch verbunden!"); }
    if (g_evtPinReq) { g_evtPinReq = false; addLog("Passkey angefordert -> Sende %06" PRIu32, activePasskey); }
    if (g_evtAuth) { g_evtAuth = false; addLog("SMP Auth fertig -> Encrypted = %d", g_paired); }
    if (g_evtDisc) {
        g_evtDisc = false;
        addLog("BLE getrennt (Reason: %d / 0x%03X)", g_lastDiscReason, g_lastDiscReason);
        publishBleAvailability();
        publishState();
    }

    // Sicherheits-Watchdogs
    if (isHeatingActive && (uint32_t)(now - heatActiveStartMs) >= (MAX_HEAT_RUNTIME_MIN * 60000UL)) {
        triggerEmergencyOff("Heiz-Watchdog abgelaufen!");
    }
    if (userTimerActive && (uint32_t)(now - userTimerStartMs) >= userTimerDurationMs) {
        triggerEmergencyOff("Countdown-Timer abgelaufen!");
    }
    if (stateWarmingUp && (uint32_t)(now - warmingUpStartMs) >= 45000UL) {
        stateWarmingUp = false;
        publishState();
    }

    // WLAN, Web-Server & MQTT
    if (WiFi.status() == WL_CONNECTED) {
        if (!g_webStarted) {
            g_web.begin();
            g_webStarted = true;
            addLog("WLAN OK! Web-Konsole: http://%s/", WiFi.localIP().toString().c_str());
        }
        g_web.handleClient();

        if (!g_mqtt.connected()) {
            static uint32_t lastMqttTry = 0;
            if ((uint32_t)(now - lastMqttTry) >= 4000UL) {
                lastMqttTry = now;
                if (g_mqtt.connect("dimplex_atom_mapleton", MQTT_USER, MQTT_PASSWORD,
                                   "dimplex_mapleton/status", 1, true, "offline")) {
                    mqttConnectedAtMs = millis();
                    g_mqtt.publish("dimplex_mapleton/status", "online", true);
                    publishBleAvailability();
                    g_mqtt.subscribe("dimplex_mapleton/cmd/#", 1);
                    publishHaAutoDiscovery();
                    publishState();
                }
            }
        } else {
            g_mqtt.loop();
        }
    }

    // BLE Auto-Reconnect (alle 20 Sekunden)
    if (!g_connected && WiFi.status() == WL_CONNECTED) {
        if (triggerBleNow || (bleAutoConnect && (uint32_t)(now - lastBleTryMs) >= 20000UL)) {
            triggerBleNow = false;
            bleConnectOnce();
            publishState();
        }
    }

    // Nach erfolgreicher Authentifizierung
    if (g_connected && g_paired && !g_ready) {
        if (resolveChars()) {
            g_ready = true;
            sendInit();
            addLog("Mapleton 100 bereit!");
            publishBleAvailability();
            pollAndPublish();
        }
    }

    // Ausstehendes Abschalten (Timer / Watchdog) nach Reconnect sofort nachholen
    if (pendingPowerOff && g_ready && g_ctrl) {
        addLog("Hole ausstehendes Abschalten (Timer/Watchdog) nach!");
        if (bleSetMode(0x00)) {
            pendingPowerOff = false;
            publishState();
        }
    }

    // Schnelles Live-Polling alle 6 Sekunden
    static uint32_t lastPoll = 0;
    if (g_ready && (uint32_t)(now - lastPoll) >= 6000UL) {
        lastPoll = now;
        pollAndPublish();
    }
}
