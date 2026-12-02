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
const char* MQTT_USER     = ""; // Blank for Anonymous Mosquitto connection
const char* MQTT_PASS     = "";

const float TANK_CAPACITY_GALLONS = 500.0;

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

const char* topicChargerAutoEnable = "kohler/charger-auto-enable";
const char* topicChargerSetOnVolts = "kohler/charger-set-on-volts";
const char* topicChargerSetOffVolts = "kohler/charger-set-off-volts";
const char* topicChargerSetMaxMins = "kohler/charger-set-max-mins";

// =================================================================
// 4. SYSTEM STATE VARIABLES
// =================================================================
bool isGeneratorRunning = false;
bool manualStopRequested = false;
bool overcrankFault = false;

bool manualHeaterOn = false;
bool autoHeaterOn = false;
bool autoHeaterEnabled = true;
bool heaterLockout = false;

bool manualChargerOn = false;
bool autoChargerOn = false;
bool autoChargerEnabled = true;
bool chargerLockout = false;

float heaterOnTemp = 38.0;
float heaterOffTemp = 50.0;
unsigned long heaterMaxRunMinutes = 120;
unsigned long autoHeaterStartTimeMs = 0;
unsigned long manualHeaterStartTimeMs = 0;

float chargerOnVolts = 12.2;
float chargerOffVolts = 13.8;
unsigned long chargerMaxRunMinutes = 120;
unsigned long autoChargerStartTimeMs = 0;
unsigned long manualChargerStartTimeMs = 0;

float minCrankVolts = 15.0;
String battHealthStr = "HEALTHY";

bool ads1Present = false;
bool ads2Present = false;
bool w5500Present = false;
String runSource = "Stopped";
unsigned long lastSensorReadTime = 0;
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
      overcrankFault = false; // Clear fault on new start
      manualStopRequested = false;
      digitalWrite(RELAY_START_PIN, RELAY_ON);
      crankStartTimeMs = millis();
      runSource = "App Remote Manual";
    } else if (message == "STOP") {
      overcrankFault = false; // Clear fault on stop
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
  } else if (t == topicChargerSetOffVolts) {
    chargerOffVolts = message.toFloat();
    prefs.putFloat("chgOffV", chargerOffVolts);
  } else if (t == topicChargerSetMaxMins) {
    chargerMaxRunMinutes = message.toInt();
    prefs.putULong("chgMaxM", chargerMaxRunMinutes);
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
  chargerOnVolts        = prefs.getFloat("chgOnV", 12.2);
  chargerOffVolts       = prefs.getFloat("chgOffV", 13.8);
  chargerMaxRunMinutes  = prefs.getULong("chgMaxM", 120);

  lifetimeGallonsBurned = prefs.getFloat("lifetimeFuel", 0.0);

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

  // Initialize DS18B20 1-Wire Digital Temp Sensors (NON-BLOCKING MODE!)
  sensors.begin();
  sensors.setWaitForConversion(false);
  sensors.requestTemperatures(); // Fire first async request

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
// 7. MQTT RECONNECT LOGIC
// =================================================================
void reconnectMqtt() {
  while (!client.connected()) {
    if (!w5500Present && WiFi.status() != WL_CONNECTED) {
      delay(2000);
      continue;
    }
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
      client.subscribe(topicChargerSetOffVolts);
      client.subscribe(topicChargerSetMaxMins);
    } else {
      delay(3000);
    }
  }
}

// =================================================================
// 8. MAIN LOOP
// =================================================================
void loop() {
  if (!client.connected()) {
    reconnectMqtt();
  }
  client.loop();

  unsigned long now = millis();
  bool startRelayEngaged = (digitalRead(RELAY_START_PIN) == RELAY_ON);
  unsigned long telemetryInterval = (isGeneratorRunning || startRelayEngaged) ? 1000 : 10000;

  if (now - lastSensorReadTime >= telemetryInterval) {
    lastSensorReadTime = now;

    // --- A. READ 3-WIRE DS18B20 DIGITAL TEMP PROBE (Non-Blocking) ---
    float ds18b20Read = sensors.getTempFByIndex(0);
    sensors.requestTemperatures(); // Request next reading (non-blocking)

    if (ds18b20Read > -40.0 && ds18b20Read < 250.0) {
      currentBlockTemp = ds18b20Read; // Note: Calibration if needed can be done in app or here
    } else {
      currentBlockTemp = (currentWaterTemp > 20.0) ? (currentWaterTemp + 2.0) : 29.0;
    }

    // --- B. READ ENGINE RPM & INVERTER STATE ---
    bool optInverterStart = (digitalRead(OPT_18KPV_PIN) == LOW);

    noInterrupts();
    unsigned long pulses = rpmPulseCount;
    rpmPulseCount = 0;
    interrupts();

    // Elapsed time calculation for correct RPM if idle time was 10 seconds instead of 1
    currentRpm = (pulses * 60000UL) / (31UL * telemetryInterval);

    // OVER-CRANK FAULT LATCH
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
      // Passive sense: The inverter closes Kohler Terminals 3 & 4 directly
    }

    // --- C. READ ADS1115 ADC #1 (0x48) ENGINE SENSORS ---
    float oilPressure = 0.0;
    float batteryVoltage = 0.0;
    float solar48v = 0.0;

    if (ads1Present) {
      int16_t adc0 = ads1.readADC_SingleEnded(0);
      int16_t adc1 = ads1.readADC_SingleEnded(1);
      int16_t adc2 = ads1.readADC_SingleEnded(2);
      int16_t adc3 = ads1.readADC_SingleEnded(3);

      float volts0 = ads1.computeVolts(adc0);
      float volts1 = ads1.computeVolts(adc1);
      float volts2 = ads1.computeVolts(adc2);
      float volts3 = ads1.computeVolts(adc3);

      oilPressure = (volts0 - 0.5) * 12.513;
      if (oilPressure < 0 || volts0 < 0.2) oilPressure = 0;

      currentWaterTemp = 181.19 - (volts1 * 35.34);
      if (volts1 < 0.1 || currentWaterTemp < 0) currentWaterTemp = 0.0;

      batteryVoltage = volts2 * 5.598;
      if (volts2 < 0.3) batteryVoltage = 0.0;

      if (startRelayEngaged && batteryVoltage > 5.0) {
        if (batteryVoltage < minCrankVolts) minCrankVolts = batteryVoltage;
      }
      if (minCrankVolts >= 10.0 || batteryVoltage >= 12.5) {
        battHealthStr = "HEALTHY";
      } else if (minCrankVolts >= 9.0) {
        battHealthStr = "FAIR";
      } else if (minCrankVolts < 9.0 && minCrankVolts > 5.0) {
        battHealthStr = "WEAK";
      }

      solar48v = volts3 * 18.663;
      if (volts3 < 0.3) solar48v = 0.0;
    }

    // --- D. READ ADS1115 ADC #2 (0x49) FUEL TRANSDUCER ---
    float fuelLevelPct = 100.0;
    if (ads2Present) {
      int16_t fuelAdc = ads2.readADC_SingleEnded(0);
      float fuelVolts = ads2.computeVolts(fuelAdc);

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
        unsigned long elapsedMs = now - prevFuelTimeMs;
        if (elapsedMs >= 60000) {
          float gallonsBurned = prevFuelGallons - currentFuelGallons;
          float hoursElapsed = elapsedMs / 3600000.0;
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

    // --- E. COOLANT HEATER THERMOSTAT CONTROL WITH LOCKOUT ---
    float activeThermostatTemp = (currentBlockTemp > 1.0) ? currentBlockTemp : currentWaterTemp;

    // Check reset conditions for safety lockouts
    if (activeThermostatTemp > heaterOnTemp) heaterLockout = false;

    // Manual Timeout Safety (120 mins)
    if (manualHeaterOn && (now - manualHeaterStartTimeMs >= (heaterMaxRunMinutes * 60000))) {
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

      // Max run safety cutoff
      if (autoHeaterOn && (now - autoHeaterStartTimeMs >= (heaterMaxRunMinutes * 60000))) {
        autoHeaterOn = false;
        heaterLockout = true; // Latch off until engine warms up naturally
      }
    } else {
      autoHeaterOn = false;
    }

    bool finalHeaterState = manualHeaterOn || autoHeaterOn;
    digitalWrite(RELAY_HEATER_PIN, finalHeaterState ? RELAY_ON : RELAY_OFF);

    // --- F. VICTRON SMART CHARGER WITH LOCKOUT ---
    if (batteryVoltage > chargerOffVolts) chargerLockout = false;

    if (manualChargerOn && (now - manualChargerStartTimeMs >= (chargerMaxRunMinutes * 60000))) {
      manualChargerOn = false;
    }

    if (autoChargerEnabled && ads1Present && batteryVoltage > 5.0) {
      if (batteryVoltage <= chargerOnVolts && !chargerLockout) {
        if (!autoChargerOn) {
          autoChargerOn = true;
          autoChargerStartTimeMs = now;
        }
      } else if (batteryVoltage >= chargerOffVolts) {
        autoChargerOn = false;
        chargerLockout = false;
      }

      if (autoChargerOn && (now - autoChargerStartTimeMs >= (chargerMaxRunMinutes * 60000))) {
        autoChargerOn = false;
        chargerLockout = true;
      }
    } else {
      autoChargerOn = false;
    }

    bool finalChargerState = manualChargerOn || autoChargerOn;
    digitalWrite(VICTRON_CHARGER_PIN, finalChargerState ? HIGH : LOW);

    // --- G. PUBLISH TELEMETRY ---
    client.publish(topicStatus, currentStatusStr.c_str());
    client.publish(topicOil, String(oilPressure, 1).c_str());
    client.publish(topicTemp, String(currentWaterTemp, 1).c_str());
    client.publish(topicBlockTemp, String(currentBlockTemp, 1).c_str());
    client.publish(topicBatt, String(batteryVoltage, 2).c_str());
    client.publish(topicBattHealth, battHealthStr.c_str());
    client.publish(topicSolar48v, String(solar48v, 1).c_str());
    client.publish(topicFuel, String(fuelLevelPct, 0).c_str());
    client.publish(topicBurnRate, String(currentBurnRateGph, 1).c_str());
    client.publish(topicLifetime, String(lifetimeGallonsBurned, 1).c_str());
    client.publish(topicRpm, String(currentRpm).c_str());
    client.publish(topicHeater, finalHeaterState ? "ON" : "OFF");
    client.publish(topicCharger, finalChargerState ? "ON" : "OFF");
  }
}
```