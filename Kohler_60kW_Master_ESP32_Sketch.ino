#include <SPI.h>
#include <Ethernet.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <Adafruit_ADS1X15.h>
#include <Preferences.h>
#include <OneWire.h>
#include <DallasTemperature.h>

Preferences prefs;

// =================================================================
// 1. NETWORK CONFIGURATION (MOSQUITTO ON SOLAR ROOM PC)
// =================================================================
const char* WIFI_SSID     = "Hotchkin";
const char* WIFI_PASSWORD = "aaronjulie";

const char* MQTT_SERVER   = "192.168.68.91"; // Solar Room PC
const int   MQTT_PORT     = 1883;
const char* MQTT_USER     = ""; // Blank for anonymous Mosquitto connection
const char* MQTT_PASS     = "";

const float TANK_CAPACITY_GALLONS = 500.0;
const unsigned long PULSES_PER_REV = 31UL;
const float BATT_DIVIDER = 5.598;

#define RELAY_ON  LOW
#define RELAY_OFF HIGH
#define ENABLE_EG4_INVERTER_AUTOSTART true

// =================================================================
// 2. HARDWARE PIN DEFINITIONS
// =================================================================
#define SDA_PIN 21
#define SCL_PIN 22
#define RELAY_START_PIN     26
#define RELAY_HEATER_PIN    27
#define VICTRON_CHARGER_PIN 13
#define DS18B20_TEMP_PIN    25
#define OPT_RPM_SENSE_PIN   18
#define OPT_18KPV_PIN       19
#define W5500_SCLK_PIN 14
#define W5500_MISO_PIN 12
#define W5500_MOSI_PIN 23
#define W5500_CS_PIN   5
#define W5500_RST_PIN  4

volatile unsigned long rpmPulseCount = 0;
void IRAM_ATTR rpmPulseISR() { rpmPulseCount++; }

OneWire oneWire(DS18B20_TEMP_PIN);
DallasTemperature sensors(&oneWire);

// =================================================================
// 3. MQTT TOPICS
// =================================================================
EthernetClient ethClient;
WiFiClient wifiClient;
PubSubClient client;

Adafruit_ADS1115 ads1;
Adafruit_ADS1115 ads2;

const char* topicCommand     = "kohler/generator-command";
const char* topicStatus      = "kohler/generator-status";
const char* topicOil         = "kohler/oil-pressure";
const char* topicTemp        = "kohler/water-temp";
const char* topicBlockTemp   = "kohler/block-temp";
const char* topicBatt        = "kohler/battery-voltage";
const char* topicBattHealth  = "kohler/battery-health";
const char* topicCrankMin    = "kohler/crank-min-volts";
const char* topicHoldHours   = "kohler/charger-hold-hours";
const char* topicSolar48v    = "kohler/solar-battery-48v";
const char* topicFuel        = "kohler/fuel-level";
const char* topicBurnRate    = "kohler/burn-rate";
const char* topicLifetime    = "kohler/lifetime-fuel";
const char* topicRpm         = "kohler/engine-rpm";
const char* topicHeaterCmd   = "kohler/coolant-heater-cmd";
const char* topicHeater      = "kohler/coolant-heater";
const char* topicChargerCmd  = "kohler/victron-charger-cmd";
const char* topicCharger     = "kohler/victron-charger";
const char* topicAutoEnable  = "kohler/heater-auto-enable";
const char* topicSetOnTemp   = "kohler/heater-set-on-temp";
const char* topicSetOffTemp  = "kohler/heater-set-off-temp";
const char* topicSetMaxMins  = "kohler/heater-set-max-mins";

const char* topicChargerAutoEnable  = "kohler/charger-auto-enable";
const char* topicChargerSetOnVolts  = "kohler/charger-set-on-volts";
const char* topicChargerSetMaxMins  = "kohler/charger-set-max-mins";
const char* topicChargerSetRestMins = "kohler/charger-set-rest-mins";

// =================================================================
// 4. SYSTEM STATE VARIABLES
// =================================================================
bool isGeneratorRunning = false;
bool manualStopRequested = false;
bool overcrankFault = false;

// --- Coolant heater ---
bool manualHeaterOn = false;
bool autoHeaterOn = false;
bool autoHeaterEnabled = true;
bool heaterLockout = false;
float heaterOnTemp = 38.0;
float heaterOffTemp = 50.0;
unsigned long heaterMaxRunMinutes = 120;
unsigned long autoHeaterStartTimeMs = 0;
unsigned long manualHeaterStartTimeMs = 0;

// --- Victron charger (timer based: start at voltage, run for time, rest, repeat) ---
bool manualChargerOn = false;
bool autoChargerOn = false;
bool autoChargerEnabled = true;
float chargerOnVolts = 12.5;
unsigned long chargerMaxRunMinutes = 120;
unsigned long chargerRestMinutes = 30;
unsigned long autoChargerStartTimeMs = 0;
unsigned long autoChargerStopTimeMs = 0;
unsigned long manualChargerStartTimeMs = 0;
bool chargerEverStopped = false;   // a stop time exists, so the rest period applies
bool haveChargeStop = false;       // a clean stop-to-next-start interval is being timed

// --- Battery health ---
float lastHoldHours = -1.0;        // -1 = not measured yet
float lastCrankMinVolts = 0.0;     // 0 = no crank recorded yet
float crankMinVolts = 99.0;
bool wasCranking = false;
unsigned long lastCrankSampleMs = 0;
String battHealthStr = "UNKNOWN";

// --- General ---
bool ads1Present = false;
bool ads2Present = false;
bool w5500Present = false;
String runSource = "Stopped";
unsigned long lastSensorReadTime = 0;
unsigned long lastReconnectAttempt = 0;
unsigned long crankStartTimeMs = 0;
const unsigned long MAX_CRANK_TIME_MS = 15000;

float currentBurnRateGph = 0.0;
float sessionGallonsBurned = 0.0;
float lifetimeGallonsBurned = 0.0;
int currentRpm = 0;
float currentWaterTemp = 30.0;
float currentBlockTemp = 30.0;

float prevFuelGallons = -1.0;
unsigned long prevFuelTimeMs = 0;

// =================================================================
// 5. MQTT CALLBACK
// =================================================================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String message;
  for (unsigned int i = 0; i < length; i++) message += (char)payload[i];
  message.trim();
  String t = String(topic);

  if (t == topicCommand) {
    if (message == "START") {
      overcrankFault = false;
      manualStopRequested = false;
      digitalWrite(RELAY_START_PIN, RELAY_ON);
      crankStartTimeMs = millis();
      runSource = "App Remote Manual";
    } else if (message == "STOP") {
      overcrankFault = false;
      manualStopRequested = true;
      digitalWrite(RELAY_START_PIN, RELAY_OFF);
      runSource = "Stopped";
      isGeneratorRunning = false;
    }
  } else if (t == topicHeaterCmd) {
    manualHeaterOn = (message == "ON");
    if (manualHeaterOn) manualHeaterStartTimeMs = millis();
  } else if (t == topicChargerCmd) {
    manualChargerOn = (message == "ON");
    if (manualChargerOn) manualChargerStartTimeMs = millis();
  } else if (t == topicAutoEnable) {
    autoHeaterEnabled = (message == "ON");
    prefs.putBool("autoEnable", autoHeaterEnabled);
  } else if (t == topicSetOnTemp) {
    heaterOnTemp = message.toFloat();
    prefs.putFloat("onTemp", heaterOnTemp);
  } else if (t == topicSetOffTemp) {
    heaterOffTemp = message.toFloat();
    prefs.putFloat("offTemp", heaterOffTemp);
  } else if (t == topicSetMaxMins) {
    heaterMaxRunMinutes = message.toInt();
    prefs.putULong("maxMins", heaterMaxRunMinutes);
  } else if (t == topicChargerAutoEnable) {
    autoChargerEnabled = (message == "ON");
    prefs.putBool("autoChgEna", autoChargerEnabled);
  } else if (t == topicChargerSetOnVolts) {
    chargerOnVolts = message.toFloat();
    prefs.putFloat("chgOnV", chargerOnVolts);
  } else if (t == topicChargerSetMaxMins) {
    chargerMaxRunMinutes = message.toInt();
    prefs.putULong("chgMaxM", chargerMaxRunMinutes);
  } else if (t == topicChargerSetRestMins) {
    chargerRestMinutes = message.toInt();
    prefs.putULong("chgRestM", chargerRestMinutes);
  }
}

// =================================================================
// 6. SETUP FUNCTION
// =================================================================
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n=== KOHLER 60kW GENSET - MOSQUITTO CLIENT MODE ===");

  prefs.begin("kohler_cfg", false);
  autoHeaterEnabled     = prefs.getBool("autoEnable", true);
  heaterOnTemp          = prefs.getFloat("onTemp", 38.0);
  heaterOffTemp         = prefs.getFloat("offTemp", 50.0);
  heaterMaxRunMinutes   = prefs.getULong("maxMins", 120);

  autoChargerEnabled    = prefs.getBool("autoChgEna", true);
  chargerOnVolts        = prefs.getFloat("chgOnV", 12.5);
  chargerMaxRunMinutes  = prefs.getULong("chgMaxM", 120);
  chargerRestMinutes    = prefs.getULong("chgRestM", 30);

  lastHoldHours         = prefs.getFloat("holdHrs", -1.0);
  lastCrankMinVolts     = prefs.getFloat("crankMinV", 0.0);
  lifetimeGallonsBurned = prefs.getFloat("lifetimeFuel", 0.0);

  Serial.printf("Charger cfg: on<=%.2fV run=%lum rest=%lum auto=%d\n",
                chargerOnVolts, chargerMaxRunMinutes, chargerRestMinutes, autoChargerEnabled);

  pinMode(RELAY_START_PIN, OUTPUT);
  pinMode(RELAY_HEATER_PIN, OUTPUT);
  pinMode(VICTRON_CHARGER_PIN, OUTPUT);

  digitalWrite(RELAY_START_PIN, RELAY_OFF);
  digitalWrite(RELAY_HEATER_PIN, RELAY_OFF);
  digitalWrite(VICTRON_CHARGER_PIN, LOW);

  pinMode(OPT_RPM_SENSE_PIN, INPUT_PULLUP);
  pinMode(OPT_18KPV_PIN, INPUT_PULLUP);
  pinMode(DS18B20_TEMP_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(OPT_RPM_SENSE_PIN), rpmPulseISR, FALLING);

  // DS18B20 in non-blocking mode
  sensors.begin();
  sensors.setWaitForConversion(false);
  sensors.requestTemperatures();

  pinMode(W5500_RST_PIN, OUTPUT);
  digitalWrite(W5500_RST_PIN, LOW);
  delay(50);
  digitalWrite(W5500_RST_PIN, HIGH);
  delay(50);

  pinMode(W5500_CS_PIN, OUTPUT);
  SPI.begin(W5500_SCLK_PIN, W5500_MISO_PIN, W5500_MOSI_PIN, W5500_CS_PIN);
  Ethernet.init(W5500_CS_PIN);

  byte mac[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0xFE, 0xED };
  IPAddress ip(192, 168, 68, 199);
  IPAddress gateway(192, 168, 68, 1);
  IPAddress subnet(255, 255, 255, 0);
  IPAddress dns(192, 168, 68, 1);

  Ethernet.begin(mac, ip, dns, gateway, subnet);

  if (Ethernet.hardwareStatus() == EthernetNoHardware || Ethernet.localIP() == IPAddress(0, 0, 0, 0)) {
    Serial.println("W5500 Ethernet SPI inactive. Enabling Wi-Fi backup...");
    w5500Present = false;
    client.setClient(wifiClient);
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  } else {
    w5500Present = true;
    client.setClient(ethClient);
    Serial.print("W5500 Hardwired Ethernet ACTIVE! IP: ");
    Serial.println(Ethernet.localIP());
  }

  Wire.begin(SDA_PIN, SCL_PIN);
  if (ads1.begin(0x48)) {
    ads1Present = true;
    ads1.setGain(GAIN_ONE);
  }
  if (ads2.begin(0x49)) {
    ads2Present = true;
    ads2.setGain(GAIN_ONE);
  }

  client.setServer(MQTT_SERVER, MQTT_PORT);
  client.setCallback(mqttCallback);
}

// =================================================================
// 7. HELPERS
// =================================================================

// Non-blocking MQTT maintenance: control logic keeps running if the broker is down.
void maintainMqtt() {
  if (client.connected()) {
    client.loop();
    return;
  }
  unsigned long now = millis();
  if (lastReconnectAttempt != 0 && now - lastReconnectAttempt < 5000) return;
  lastReconnectAttempt = now;
  if (!w5500Present && WiFi.status() != WL_CONNECTED) return;

  String clientId = "KohlerESP32_" + String(random(0xffff), HEX);
  if (client.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)) {
    client.subscribe(topicCommand);
    client.subscribe(topicHeaterCmd);
    client.subscribe(topicChargerCmd);
    client.subscribe(topicAutoEnable);
    client.subscribe(topicSetOnTemp);
    client.subscribe(topicSetOffTemp);
    client.subscribe(topicSetMaxMins);
    client.subscribe(topicChargerAutoEnable);
    client.subscribe(topicChargerSetOnVolts);
    client.subscribe(topicChargerSetMaxMins);
    client.subscribe(topicChargerSetRestMins);
  }
}

// Fast (100ms) battery sampling while cranking to catch the true voltage sag.
void sampleCrankSag(unsigned long now, bool startSignal) {
  bool cranking = startSignal && (currentRpm <= 400);

  if (cranking) {
    if (!wasCranking) {
      crankMinVolts = 99.0;
      lastCrankSampleMs = 0;
    }
    if (ads1Present && (now - lastCrankSampleMs >= 100)) {
      lastCrankSampleMs = now;
      float v = ads1.computeVolts(ads1.readADC_SingleEnded(2)) * BATT_DIVIDER;
      if (v > 5.0 && v < crankMinVolts) crankMinVolts = v;
    }
  } else if (wasCranking && crankMinVolts < 99.0) {
    lastCrankMinVolts = crankMinVolts;
    prefs.putFloat("crankMinV", lastCrankMinVolts);
  }
  wasCranking = cranking;
}

int healthRank(const String& s) {
  if (s == "WEAK") return 2;
  if (s == "FAIR") return 1;
  return 0;
}

// =================================================================
// 8. MAIN LOOP
// =================================================================
void loop() {
  maintainMqtt();

  unsigned long now = millis();
  bool startRelayEngaged = (digitalRead(RELAY_START_PIN) == RELAY_ON);
  bool optInverterStart  = (digitalRead(OPT_18KPV_PIN) == LOW);
  bool startSignal       = startRelayEngaged || optInverterStart;

  sampleCrankSag(now, startSignal);

  unsigned long telemetryInterval = (isGeneratorRunning || startSignal) ? 1000 : 10000;
  if (now - lastSensorReadTime < telemetryInterval) return;

  unsigned long elapsedMs = now - lastSensorReadTime;
  lastSensorReadTime = now;

  // --- A. DS18B20 BLOCK TEMP (non-blocking) ---
  float ds18b20Read = sensors.getTempFByIndex(0);
  sensors.requestTemperatures();

  if (ds18b20Read > -40.0 && ds18b20Read < 250.0) {
    currentBlockTemp = ds18b20Read;
  } else {
    currentBlockTemp = (currentWaterTemp > 20.0) ? (currentWaterTemp + 2.0) : 29.0;
  }

  // --- B. ENGINE RPM & STATUS ---
  noInterrupts();
  unsigned long pulses = rpmPulseCount;
  rpmPulseCount = 0;
  interrupts();

  currentRpm = (pulses * 60000UL) / (PULSES_PER_REV * elapsedMs);

  // Over-crank fault latch
  if (startRelayEngaged && (currentRpm <= 400) && (now - crankStartTimeMs >= MAX_CRANK_TIME_MS)) {
    digitalWrite(RELAY_START_PIN, RELAY_OFF);
    startRelayEngaged = false;
    overcrankFault = true;
  }

  String currentStatusStr = "STOPPED";
  if (overcrankFault) {
    currentStatusStr = "OVERCRANK FAULT";
  } else if (currentRpm > 400) {
    isGeneratorRunning = true;
    currentStatusStr = manualStopRequested ? "COOLDOWN" : "RUNNING";
  } else if (startRelayEngaged) {
    isGeneratorRunning = false;
    currentStatusStr = "CRANKING";
  } else {
    isGeneratorRunning = false;
    currentStatusStr = "STOPPED";
  }

  if (ENABLE_EG4_INVERTER_AUTOSTART && optInverterStart && !overcrankFault) {
    runSource = "EG4 18kPV Auto-Start";
    // Passive sense: the inverter closes Kohler terminals 3 & 4 directly
  }

  // --- C. ADS1115 #1 (0x48) ENGINE SENSORS ---
  float oilPressure = 0.0;
  float batteryVoltage = 0.0;
  float solar48v = 0.0;

  if (ads1Present) {
    float volts0 = ads1.computeVolts(ads1.readADC_SingleEnded(0));
    float volts1 = ads1.computeVolts(ads1.readADC_SingleEnded(1));
    float volts2 = ads1.computeVolts(ads1.readADC_SingleEnded(2));
    float volts3 = ads1.computeVolts(ads1.readADC_SingleEnded(3));

    oilPressure = (volts0 - 0.5) * 12.513;
    if (oilPressure < 0 || volts0 < 0.2) oilPressure = 0;

    currentWaterTemp = 181.19 - (volts1 * 35.34);
    if (volts1 < 0.1 || currentWaterTemp < 0) currentWaterTemp = 0.0;

    batteryVoltage = volts2 * BATT_DIVIDER;
    if (volts2 < 0.3) batteryVoltage = 0.0;

    solar48v = volts3 * 18.663;
    if (volts3 < 0.3) solar48v = 0.0;
  }

  // --- D. ADS1115 #2 (0x49) FUEL TRANSDUCER ---
  float fuelLevelPct = 100.0;
  if (ads2Present) {
    float fuelVolts = ads2.computeVolts(ads2.readADC_SingleEnded(0));

    if (fuelVolts >= 0.45) {
      fuelLevelPct = ((fuelVolts - 0.5) / 1.40) * 100.0;
      if (fuelLevelPct <= 1.5) fuelLevelPct = 0.0;
      if (fuelLevelPct > 100.0) fuelLevelPct = 100.0;
    } else {
      fuelLevelPct = 0.0;
    }
  }

  float currentFuelGallons = (fuelLevelPct / 100.0) * TANK_CAPACITY_GALLONS;
  if (isGeneratorRunning) {
    if (prevFuelGallons < 0.0) {
      prevFuelGallons = currentFuelGallons;
      prevFuelTimeMs = now;
      currentBurnRateGph = 2.4;
    } else {
      unsigned long fuelElapsedMs = now - prevFuelTimeMs;
      if (fuelElapsedMs >= 60000) {
        float gallonsBurned = prevFuelGallons - currentFuelGallons;
        float hoursElapsed = fuelElapsedMs / 3600000.0;
        float rawGph = gallonsBurned / hoursElapsed;

        if (rawGph >= 0.0 && rawGph <= 6.0) {
          currentBurnRateGph = (currentBurnRateGph * 0.8) + (rawGph * 0.2);
          sessionGallonsBurned += gallonsBurned;
          lifetimeGallonsBurned += gallonsBurned;
          prefs.putFloat("lifetimeFuel", lifetimeGallonsBurned);
        } else {
          currentBurnRateGph = 2.4;
        }
        prevFuelGallons = currentFuelGallons;
        prevFuelTimeMs = now;
      }
    }
  } else {
    currentBurnRateGph = 0.0;
    prevFuelGallons = -1.0;
  }

  // --- E. COOLANT HEATER THERMOSTAT WITH LOCKOUT ---
  float activeThermostatTemp = (currentBlockTemp > 1.0) ? currentBlockTemp : currentWaterTemp;

  if (activeThermostatTemp > heaterOnTemp) heaterLockout = false;

  if (manualHeaterOn && (now - manualHeaterStartTimeMs >= (heaterMaxRunMinutes * 60000UL))) {
    manualHeaterOn = false;
  }

  if (autoHeaterEnabled && !isGeneratorRunning && ads1Present && activeThermostatTemp > 1.0) {
    if (activeThermostatTemp <= heaterOnTemp && !heaterLockout) {
      if (!autoHeaterOn) {
        autoHeaterOn = true;
        autoHeaterStartTimeMs = now;
      }
    } else if (activeThermostatTemp >= heaterOffTemp) {
      autoHeaterOn = false;
      heaterLockout = false;
    }

    if (autoHeaterOn && (now - autoHeaterStartTimeMs >= (heaterMaxRunMinutes * 60000UL))) {
      autoHeaterOn = false;
      heaterLockout = true; // latch off until the engine warms up naturally
    }
  } else {
    autoHeaterOn = false;
  }

  bool finalHeaterState = manualHeaterOn || autoHeaterOn;
  digitalWrite(RELAY_HEATER_PIN, finalHeaterState ? RELAY_ON : RELAY_OFF);

  // --- F. VICTRON CHARGER (timer based, with rest period) ---
  if (manualChargerOn && (now - manualChargerStartTimeMs >= (chargerMaxRunMinutes * 60000UL))) {
    manualChargerOn = false;
  }

  // Anything besides the auto charger adding charge makes hold-time meaningless
  if (manualChargerOn || isGeneratorRunning || startSignal) haveChargeStop = false;

  if (autoChargerEnabled && ads1Present && batteryVoltage > 5.0) {
    if (!autoChargerOn) {
      bool restDone = !chargerEverStopped ||
                      (now - autoChargerStopTimeMs >= (chargerRestMinutes * 60000UL));
      if (batteryVoltage <= chargerOnVolts && restDone) {
        autoChargerOn = true;
        autoChargerStartTimeMs = now;
        if (haveChargeStop) {
          lastHoldHours = (now - autoChargerStopTimeMs) / 3600000.0;
          prefs.putFloat("holdHrs", lastHoldHours);
          haveChargeStop = false;
        }
      }
    } else if (now - autoChargerStartTimeMs >= (chargerMaxRunMinutes * 60000UL)) {
      autoChargerOn = false;
      autoChargerStopTimeMs = now;
      chargerEverStopped = true;
      haveChargeStop = true;
    }
  } else {
    autoChargerOn = false;
    haveChargeStop = false;
  }

  bool finalChargerState = manualChargerOn || autoChargerOn;
  digitalWrite(VICTRON_CHARGER_PIN, finalChargerState ? HIGH : LOW);

  // --- F2. BATTERY HEALTH (worse of crank sag and charger hold time) ---
  String crankH = "UNKNOWN";
  if (lastCrankMinVolts > 0.0) {
    crankH = (lastCrankMinVolts >= 10.0) ? "GOOD" : (lastCrankMinVolts >= 9.0 ? "FAIR" : "WEAK");
  }
  String holdH = "UNKNOWN";
  if (lastHoldHours >= 0.0) {
    holdH = (lastHoldHours >= 12.0) ? "GOOD" : (lastHoldHours >= 4.0 ? "FAIR" : "WEAK");
  }

  if (crankH == "UNKNOWN" && holdH == "UNKNOWN") battHealthStr = "UNKNOWN";
  else if (crankH == "UNKNOWN") battHealthStr = holdH;
  else if (holdH == "UNKNOWN") battHealthStr = crankH;
  else battHealthStr = (healthRank(crankH) >= healthRank(holdH)) ? crankH : holdH;

  Serial.printf("CHG: batt=%.2fV on<=%.2f auto=%d autoOn=%d manual=%d | hold=%.1fh crank=%.2fV health=%s\n",
                batteryVoltage, chargerOnVolts, autoChargerEnabled, autoChargerOn,
                manualChargerOn, lastHoldHours, lastCrankMinVolts, battHealthStr.c_str());

  // --- G. PUBLISH TELEMETRY ---
  if (client.connected()) {
    client.publish(topicStatus, currentStatusStr.c_str());
    client.publish(topicOil, String(oilPressure, 1).c_str());
    client.publish(topicTemp, String(currentWaterTemp, 1).c_str());
    client.publish(topicBlockTemp, String(currentBlockTemp, 1).c_str());
    client.publish(topicBatt, String(batteryVoltage, 2).c_str());
    client.publish(topicBattHealth, battHealthStr.c_str());
    client.publish(topicCrankMin, String(lastCrankMinVolts, 2).c_str());
    client.publish(topicHoldHours, String(lastHoldHours, 1).c_str());
    client.publish(topicSolar48v, String(solar48v, 1).c_str());
    client.publish(topicFuel, String(fuelLevelPct, 0).c_str());
    client.publish(topicBurnRate, String(currentBurnRateGph, 1).c_str());
    client.publish(topicLifetime, String(lifetimeGallonsBurned, 1).c_str());
    client.publish(topicRpm, String(currentRpm).c_str());
    client.publish(topicHeater, finalHeaterState ? "ON" : "OFF");
    client.publish(topicCharger, finalChargerState ? "ON" : "OFF");
  }
}