
//  ZAQUAFLOW — Irrigation-Aware Pump Intelligence System
#include <SPIFFS.h>
#include <WiFi.h>
#include <WebServer.h>

// ---------- WiFi CREDENTIALS ----------
const char* ssid     = "USERNAME";
const char* password = "PASSWORD";

// ---------- PIN DEFINITIONS ----------
#define SOIL_PIN       34
#define FLOW_PIN       18
#define CURRENT_PIN    35
#define RELAY_PIN      19

// ---------- RELAY LOGIC ----------
#define PUMP_ON   HIGH
#define PUMP_OFF  LOW

// ---------- CALIBRATION CONSTANTS ----------
#define AIR_VALUE          3271
#define WATER_VALUE        1080
#define ZERO_OFFSET        2950
#define PULSES_PER_LITRE   517.0
#define SENSITIVITY        0.100

// ---------- CONTROL THRESHOLDS ----------
#define MOISTURE_ON        40.0
#define MOISTURE_OFF       70.0

// ---------- FAULT THRESHOLDS ----------
#define DRY_RUN_FLOW       0.05
#define DRY_RUN_DELAY      5000
#define OVERLOAD_CURRENT   3.5
#define BLOCKAGE_CURRENT   2.5
#define BLOCKAGE_FLOW      0.3
#define LEAKAGE_SRIT       0.02

// ---------- RECOVERY SETTINGS ----------
#define RECOVERY_CHECK_INTERVAL  5000   // check soil every 5 sec
#define RECOVERY_STABLE_THRESHOLD 1.0  // % change considered stable
#define RECOVERY_STABLE_COUNT     3    // must be stable 3 checks in a row
#define RECOVERY_TIMEOUT         300000 // 5 min max wait

// ---------- DIIS NORMALIZATION ----------
#define ECI_MAX    2.0
#define HCI_MAX    1.0
#define SRIT_MAX   0.5
#define EUI_MAX    5.0

// ---------- DATA FILE ----------
#define DATA_FILE "/data.csv"

// ---------- GLOBALS ----------
volatile long pulseCount = 0;
bool pumpState           = false;
int  cycleID             = 0;

float  soilBefore        = 0;
float  soilAfter         = 0;
long   cycleStartPulses  = 0;
float  currentSum        = 0;
int    currentSamples    = 0;
float  flowReadings[300];
int    flowIndex         = 0;
unsigned long cycleStart = 0;
unsigned long dryRunStart= 0;
bool   dryRunTimer       = false;

bool faultDryRun   = false;
bool faultOverload = false;
bool faultBlockage = false;
bool faultLeakage  = false;

unsigned long lastFaultTime = 0;
#define FAULT_COOLDOWN  5000

WebServer server(80);

// ---------- INTERRUPT ----------
void IRAM_ATTR flowISR() { pulseCount++; }

// ---------- SPIFFS ----------
void initSPIFFS() {
  if (!SPIFFS.begin(true)) {
    Serial.println("SPIFFS mount failed!");
    return;
  }
  if (!SPIFFS.exists(DATA_FILE)) {
    File f = SPIFFS.open(DATA_FILE, FILE_WRITE);
    if (f) {
      f.println("cycle_id,duration_sec,soil_before,soil_after,recovery_time_sec,ECI,HCI,SRIt,EUI,DIIS,fault");
      f.close();
      Serial.println("Created new data.csv with header");
    }
  } else {
    Serial.println("Existing data.csv found — appending");
  }
}

void logToSPIFFS(int cid, float dur, float sb, float sa, float recTime,
                 float eci, float hci, float srit, float eui,
                 float diis, String fault) {
  File f = SPIFFS.open(DATA_FILE, FILE_APPEND);
  if (!f) { Serial.println("Failed to open data.csv!"); return; }
  f.print(cid);      f.print(",");
  f.print(dur, 1);   f.print(",");
  f.print(sb, 1);    f.print(",");
  f.print(sa, 1);    f.print(",");
  f.print(recTime, 1); f.print(",");
  f.print(eci, 3);   f.print(",");
  f.print(hci, 3);   f.print(",");
  f.print(srit, 4);  f.print(",");
  f.print(eui, 3);   f.print(",");
  f.print(diis, 3);  f.print(",");
  f.println(fault);
  f.close();
  Serial.println(">>> Saved to SPIFFS");
}

// ---------- RECOVERY TIME MEASUREMENT ----------
float measureRecoveryTime() {
  Serial.println(">>> Measuring soil recovery time...");
  unsigned long recoveryStart = millis();
  float prevSoil = readSoilMoisture();  // declared below, forward ref ok
  int stableCount = 0;

  while (millis() - recoveryStart < RECOVERY_TIMEOUT) {
    server.handleClient();  // keep web server alive during wait
    delay(RECOVERY_CHECK_INTERVAL);

    float currentSoil = readSoilMoisture();
    float change = abs(currentSoil - prevSoil);

    Serial.print("  Recovery check — Soil: ");
    Serial.print(currentSoil, 1);
    Serial.print("% | Change: ");
    Serial.print(change, 2);
    Serial.println("%");

    if (change < RECOVERY_STABLE_THRESHOLD) {
      stableCount++;
      if (stableCount >= RECOVERY_STABLE_COUNT) {
        float recoveryTime = (millis() - recoveryStart) / 1000.0;
        Serial.print(">>> Soil stabilized. Recovery time: ");
        Serial.print(recoveryTime, 1);
        Serial.println(" sec");
        return recoveryTime;
      }
    } else {
      stableCount = 0;  // reset if soil still changing
    }
    prevSoil = currentSoil;
  }

  // Timeout — soil still changing after 5 min
  Serial.println(">>> Recovery timeout (>300 sec)");
  return 300.0;
}

// ---------- WEB SERVER ----------
void handleRoot() {
  int rows = 0;
  File f = SPIFFS.open(DATA_FILE, FILE_READ);
  if (f) {
    while (f.available()) { if (f.readStringUntil('\n').length() > 0) rows++; }
    f.close();
  }
  rows = max(0, rows - 1);

  String html = "<!DOCTYPE html><html><head>";
  html += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  html += "<title>ZAQUAFLOW</title>";
  html += "<style>body{font-family:monospace;background:#0d1117;color:#e6edf3;padding:20px;}";
  html += "h1{color:#58a6ff;}.btn{display:inline-block;padding:12px 24px;margin:8px;";
  html += "border-radius:6px;font-size:1em;text-decoration:none;font-weight:bold;}";
  html += ".dl{background:#3fb950;color:#000;}.cl{background:#f85149;color:#fff;}";
  html += ".stat{background:#161b22;border:1px solid #30363d;padding:16px;border-radius:8px;margin:16px 0;}";
  html += "</style></head><body>";
  html += "<h1>&#127793 ZAQUAFLOW Data Server</h1>";
  html += "<div class='stat'>";
  html += "<b>Cycles logged:</b> " + String(rows) + "<br>";
  html += "<b>Pump status:</b> " + String(pumpState ? "ON &#128994;" : "OFF &#9898;") + "<br>";
  html += "<b>Current cycle:</b> #" + String(cycleID) + "<br>";
  html += "<b>Columns:</b> cycle_id, duration, soil_before, soil_after, <b>recovery_time</b>, ECI, HCI, SRIt, EUI, DIIS, fault";
  html += "</div>";
  html += "<a class='btn dl' href='/data.csv'>&#11015; Download CSV</a><br>";
  html += "<a class='btn cl' href='/clear'>&#128465; Clear Data</a>";
  html += "<p style='color:#7d8590;font-size:0.8em'>ZAQUAFLOW</p>";
  html += "</body></html>";
  server.send(200, "text/html", html);
}

void handleCSV() {
  File f = SPIFFS.open(DATA_FILE, FILE_READ);
  if (!f) { server.send(500, "text/plain", "File not found"); return; }
  server.streamFile(f, "text/csv");
  f.close();
}

void handleClear() {
  SPIFFS.remove(DATA_FILE);
  File f = SPIFFS.open(DATA_FILE, FILE_WRITE);
  if (f) {
    f.println("cycle_id,duration_sec,soil_before,soil_after,recovery_time_sec,ECI,HCI,SRIt,EUI,DIIS,fault");
    f.close();
  }
  cycleID = 0;
  server.send(200, "text/html",
    "<html><body style='background:#0d1117;color:#3fb950;font-family:monospace;padding:20px'>"
    "<h2>&#128465; Data cleared. <a style='color:#58a6ff' href='/'>Back</a></h2></body></html>");
  Serial.println(">>> Data cleared via web");
}

void initWiFi() {
  Serial.print("Connecting to WiFi: "); Serial.println(ssid);
  WiFi.begin(ssid, password);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 20) {
    delay(500); Serial.print("."); tries++;
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n✅ WiFi connected!");
    Serial.print(">>> Open in browser: http://");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\n &#9888; WiFi failed — running offline, data saved to SPIFFS");
  }
  server.on("/", handleRoot);
  server.on("/data.csv", handleCSV);
  server.on("/clear", handleClear);
  server.begin();
}

// ---------- SENSOR READS ----------
float readSoilMoisture() {
  long sum = 0;
  for (int i = 0; i < 10; i++) { sum += analogRead(SOIL_PIN); delay(5); }
  int raw = sum / 10;
  float pct = map(raw, AIR_VALUE, WATER_VALUE, 0, 100);
  return constrain(pct, 0.0, 100.0);
}

float readCurrent() {
  delay(100);
  long sum = 0;
  for (int i = 0; i < 20; i++) { sum += analogRead(CURRENT_PIN); delay(5); }
  int raw = sum / 20;
  float voltage  = (raw / 4095.0) * 3.3;
  float zeroVolt = (ZERO_OFFSET / 4095.0) * 3.3;
  return abs((voltage - zeroVolt) / SENSITIVITY);
}

float readFlowRate() {
  long p1 = pulseCount; delay(1000); long p2 = pulseCount;
  return ((p2 - p1) / PULSES_PER_LITRE) * 60.0;
}

// ---------- PUMP CONTROL ----------
void pumpON()  { digitalWrite(RELAY_PIN, PUMP_ON);  pumpState = true; }
void pumpOFF() {
  digitalWrite(RELAY_PIN, PUMP_OFF);
  pumpState = false;
  lastFaultTime = millis();
}

// ---------- FAULT DETECTION ----------
String checkFaults(float soil, float flow, float current, unsigned long now) {
  String fault = "NONE";

  if (current > OVERLOAD_CURRENT) {
    faultOverload = true; pumpOFF();
    Serial.println(">>> FAULT: OVERLOAD — Pump stopped!");
    return "OVERLOAD";
  }

  if (flow < DRY_RUN_FLOW) {
    if (!dryRunTimer) { dryRunStart = now; dryRunTimer = true; }
    else if (now - dryRunStart > DRY_RUN_DELAY) {
      faultDryRun = true; pumpOFF();
      Serial.println(">>> FAULT: DRY RUN — Pump stopped!");
      return "DRY_RUN";
    }
  } else { dryRunTimer = false; }

  if (current >= BLOCKAGE_CURRENT && flow < BLOCKAGE_FLOW) {
    faultBlockage = true;
    fault = "BLOCKAGE";
    Serial.println(">>> FAULT: BLOCKAGE — Check tube!");
  }
  return fault;
}

// ---------- KPI + DIIS + RECOVERY ----------
void computeAndLog(float duration_sec) {
  long totalPulses  = pulseCount - cycleStartPulses;
  float totalLitres = totalPulses / PULSES_PER_LITRE;
  float avgCurrent  = (currentSamples > 0) ? (currentSum / currentSamples) : 0.01;

  float ECI = totalLitres / avgCurrent;

  float meanFlow = 0, stdFlow = 0;
  for (int i = 0; i < flowIndex; i++) meanFlow += flowReadings[i];
  meanFlow /= max(flowIndex, 1);
  for (int i = 0; i < flowIndex; i++)
    stdFlow += pow(flowReadings[i] - meanFlow, 2);
  stdFlow = sqrt(stdFlow / max(flowIndex, 1));
  float HCI = (meanFlow > 0) ? constrain(1.0 - (stdFlow / meanFlow), 0.0, 1.0) : 0;

  float SRIt = (duration_sec > 0) ? max((soilAfter - soilBefore) / duration_sec, 0.0f) : 0;
  float energyWh = (12.0 * avgCurrent * duration_sec) / 3600.0;
  float EUI = (energyWh > 0) ? (totalLitres / energyWh) : 0;

  float ECI_n  = constrain(ECI  / ECI_MAX,  0.0, 1.0);
  float HCI_n  = constrain(HCI  / HCI_MAX,  0.0, 1.0);
  float SRIt_n = constrain(SRIt / SRIT_MAX, 0.0, 1.0);
  float EUI_n  = constrain(EUI  / EUI_MAX,  0.0, 1.0);
  float DIIS   = 0.25*ECI_n + 0.25*HCI_n + 0.25*SRIt_n + 0.25*EUI_n;

  if (SRIt < LEAKAGE_SRIT && totalLitres > 0.1) {
    faultLeakage = true;
    Serial.println(">>> FAULT: LEAKAGE SUSPECTED!");
  }

  String faultSummary = "";
  if (faultDryRun)   faultSummary += "DRY_RUN|";
  if (faultOverload) faultSummary += "OVERLOAD|";
  if (faultBlockage) faultSummary += "BLOCKAGE|";
  if (faultLeakage)  faultSummary += "LEAKAGE|";
  if (faultSummary == "") faultSummary = "NONE";

  // Measure recovery time AFTER pump off
  float recoveryTime = measureRecoveryTime();

  // Serial output
  Serial.println("============================================");
  Serial.print("CYCLE #"); Serial.println(cycleID);
  Serial.print("Total Water (L):    "); Serial.println(totalLitres, 3);
  Serial.print("Duration (sec):     "); Serial.println(duration_sec, 1);
  Serial.print("Recovery Time (sec):"); Serial.println(recoveryTime, 1);
  Serial.print("Avg Current (A):    "); Serial.println(avgCurrent, 3);
  Serial.print("ECI:  "); Serial.println(ECI, 3);
  Serial.print("HCI:  "); Serial.println(HCI, 3);
  Serial.print("SRIt: "); Serial.println(SRIt, 4);
  Serial.print("EUI:  "); Serial.println(EUI, 3);
  Serial.print(">>> DIIS SCORE: "); Serial.println(DIIS, 3);
  Serial.print("Faults: "); Serial.println(faultSummary);
  Serial.println("============================================");

  // CSV to Serial
  Serial.print("CSV,");
  Serial.print(cycleID); Serial.print(",");
  Serial.print(duration_sec, 1); Serial.print(",");
  Serial.print(soilBefore, 1); Serial.print(",");
  Serial.print(soilAfter, 1); Serial.print(",");
  Serial.print(recoveryTime, 1); Serial.print(",");
  Serial.print(ECI, 3); Serial.print(",");
  Serial.print(HCI, 3); Serial.print(",");
  Serial.print(SRIt, 4); Serial.print(",");
  Serial.print(EUI, 3); Serial.print(",");
  Serial.print(DIIS, 3); Serial.print(",");
  Serial.println(faultSummary);

  // Save to SPIFFS
  logToSPIFFS(cycleID, duration_sec, soilBefore, soilAfter, recoveryTime,
              ECI, HCI, SRIt, EUI, DIIS, faultSummary);
}

// ---------- SETUP ----------
void setup() {
  Serial.begin(115200);
  delay(500);
  pinMode(FLOW_PIN, INPUT_PULLUP);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, PUMP_OFF);
  attachInterrupt(digitalPinToInterrupt(FLOW_PIN), flowISR, RISING);
  initSPIFFS();
  initWiFi();
  Serial.println("============================================");
  Serial.println("  ZAQUAFLOW v4 — Ready");
  Serial.println("============================================");
}

// ---------- MAIN LOOP ----------
void loop() {
  server.handleClient();

  float soil    = readSoilMoisture();
  float flow    = readFlowRate();
  float current = readCurrent();
  unsigned long now = millis();

  String fault = "NONE";

  if (!pumpState && soil < MOISTURE_ON && (now - lastFaultTime > FAULT_COOLDOWN)) {
    cycleID++;
    soilBefore = soil; cycleStartPulses = pulseCount;
    currentSum = 0; currentSamples = 0;
    flowIndex = 0; cycleStart = now;
    faultDryRun = faultOverload = faultBlockage = faultLeakage = false;
    dryRunTimer = false;
    pumpON();
    Serial.print(">>> PUMP ON — Cycle #"); Serial.println(cycleID);
    Serial.print("    Soil before: "); Serial.print(soil); Serial.println("%");
  }

  if (pumpState) {
    currentSum += current; currentSamples++;
    if (flowIndex < 300) flowReadings[flowIndex++] = flow;
    fault = checkFaults(soil, flow, current, now);

    Serial.print(cycleID); Serial.print(",");
    Serial.print(now); Serial.print(",");
    Serial.print(soil, 1); Serial.print(",");
    Serial.print(flow, 3); Serial.print(",");
    Serial.print(current, 3); Serial.print(",");
    Serial.print("ON,"); Serial.println(fault);

    if (soil >= MOISTURE_OFF && fault == "NONE") {
      soilAfter = soil;
      float duration = (now - cycleStart) / 1000.0;
      pumpOFF();
      Serial.print(">>> PUMP OFF — Soil: "); Serial.println(soil);
      computeAndLog(duration);
    }
  } else {
    Serial.print("0,"); Serial.print(now); Serial.print(",");
    Serial.print(soil, 1); Serial.print(",");
    Serial.print(flow, 3); Serial.print(",");
    Serial.print(current, 3); Serial.println(",OFF,NONE");
  }
}
