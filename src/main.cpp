#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <time.h>

// -------------------- WLAN --------------------
const char* WIFI_SSID = "WG_Fit_GmbH";
const char* WIFI_PASS = "Liebdochwenduwillst18";

// -------------------- Stepper (28BYJ-48 + ULN2003) --------------------
// Pins am ESP32 (anpassen!)
const int IN1 = 26;
const int IN2 = 25;
const int IN3 = 33;
const int IN4 = 32;

// Half-step Sequenz (8 Schritte)
const uint8_t SEQ[8][4] = {
  {1,0,0,0},
  {1,1,0,0},
  {0,1,0,0},
  {0,1,1,0},
  {0,0,1,0},
  {0,0,1,1},
  {0,0,0,1},
  {1,0,0,1}
};

int seqIndex = 0;

// Fütterparameter (Default, werden über Web geändert + persistent gespeichert)
int feedSteps = 512;         // Kalibrierwert: wie viele half-steps pro Fütterung
int stepDelayUs = 1200;      // Speed/Power: höher = langsamer, leiser, weniger Last

// Zeitplan: bis zu 6 Fütterzeiten (HH:MM)
static const int MAX_TIMES = 6;
String feedTimes[MAX_TIMES] = {"08:00", "12:00", "18:00", "", "", ""};

// Pro Minute nur einmal triggern
int lastTriggerMinute = -1;

// -------------------- Tageslimit (NEU) --------------------
// Checkbox im UI: Tageslimit aktivieren
bool limitPerDayEnabled = false;  // true = maxFeedsPerDay gilt, false = unbegrenzt
int  maxFeedsPerDay = 1;          // wenn aktiv: max. Fütterungen pro Tag

// Laufzeit-Zähler für "heute"
int feedsToday = 0;
int feedsYday = -1;               // zu welchem tm_yday gehört feedsToday

// -------------------- Web & Storage --------------------
WebServer server(80);
Preferences prefs;

// -------------------- Hilfsfunktionen --------------------
void setCoils(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  digitalWrite(IN1, a);
  digitalWrite(IN2, b);
  digitalWrite(IN3, c);
  digitalWrite(IN4, d);
}

void motorOff() {
  setCoils(0,0,0,0);
}

// steps: positive = vorwärts, negative = rückwärts
void stepMotor(int steps) {
  int dir = (steps >= 0) ? 1 : -1;
  int n = abs(steps);

  for (int i = 0; i < n; i++) {
    seqIndex = (seqIndex + dir) % 8;
    if (seqIndex < 0) seqIndex += 8;

    setCoils(SEQ[seqIndex][0], SEQ[seqIndex][1], SEQ[seqIndex][2], SEQ[seqIndex][3]);
    delayMicroseconds(stepDelayUs);
  }

  // optional: Motor danach stromlos (weniger warm)
  motorOff();
}

bool validHHMM(const String& s) {
  if (s.length() != 5) return false;
  if (s[2] != ':') return false;
  if (!isDigit(s[0]) || !isDigit(s[1]) || !isDigit(s[3]) || !isDigit(s[4])) return false;
  int hh = s.substring(0,2).toInt();
  int mm = s.substring(3,5).toInt();
  return (hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59);
}

int hhmmToMinute(const String& s) {
  int hh = s.substring(0,2).toInt();
  int mm = s.substring(3,5).toInt();
  return hh * 60 + mm;
}

String htmlEscape(const String& in) {
  String out = in;
  out.replace("&", "&amp;");
  out.replace("<", "&lt;");
  out.replace(">", "&gt;");
  out.replace("\"", "&quot;");
  out.replace("'", "&#39;");
  return out;
}

String nowString() {
  struct tm tm;
  if (!getLocalTime(&tm)) return "Zeit nicht verfügbar (NTP?)";
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
  return String(buf);
}

String scheduleString() {
  String s;
  for (int i = 0; i < MAX_TIMES; i++) {
    if (feedTimes[i].length()) {
      if (s.length()) s += ", ";
      s += feedTimes[i];
    }
  }
  if (!s.length()) s = "(keine Zeiten gesetzt)";
  return s;
}

// Tageswechsel erkennen und Zähler resetten
void ensureDailyCounterUpToDate() {
  struct tm tm;
  if (!getLocalTime(&tm)) return;

  if (tm.tm_yday != feedsYday) {
    feedsYday = tm.tm_yday;
    feedsToday = 0;
    lastTriggerMinute = -1;
  }
}

// -------------------- Persistenz --------------------
void loadConfig() {
  prefs.begin("feeder", true);
  feedSteps = prefs.getInt("steps", feedSteps);
  stepDelayUs = prefs.getInt("delayus", stepDelayUs);

  // Tageslimit (neu)
  limitPerDayEnabled = prefs.getBool("lim_en", limitPerDayEnabled);
  maxFeedsPerDay      = prefs.getInt("maxday", maxFeedsPerDay);

  for (int i = 0; i < MAX_TIMES; i++) {
    String key = "t" + String(i);
    feedTimes[i] = prefs.getString(key.c_str(), feedTimes[i]);
  }
  prefs.end();

  // invalid times leeren
  for (int i = 0; i < MAX_TIMES; i++) {
    if (feedTimes[i].length() && !validHHMM(feedTimes[i])) feedTimes[i] = "";
  }

  // sane bounds
  if (maxFeedsPerDay < 1) maxFeedsPerDay = 1;
  if (maxFeedsPerDay > 24) maxFeedsPerDay = 24;
}

void saveConfig() {
  prefs.begin("feeder", false);
  prefs.putInt("steps", feedSteps);
  prefs.putInt("delayus", stepDelayUs);

  // Tageslimit (neu)
  prefs.putBool("lim_en", limitPerDayEnabled);
  prefs.putInt("maxday", maxFeedsPerDay);

  for (int i = 0; i < MAX_TIMES; i++) {
    String key = "t" + String(i);
    prefs.putString(key.c_str(), feedTimes[i]);
  }
  prefs.end();
}

// -------------------- Web Handler --------------------
void handleRoot() {
  ensureDailyCounterUpToDate();

  String page;
  page += "<!doctype html><html><head><meta charset='utf-8'>";
  page += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
  page += "<title>ESP32 Fish Feeder</title></head><body style='font-family: sans-serif; max-width: 720px; margin: 24px auto;'>";
  page += "<h2>ESP32 Fish Feeder</h2>";
  page += "<p><b>Jetzt:</b> " + htmlEscape(nowString()) + "</p>";
  page += "<p><b>Zeitplan:</b> " + htmlEscape(scheduleString()) + "</p>";
  page += "<p><b>Steps pro Fütterung:</b> " + String(feedSteps) + "</p>";
  page += "<p><b>Step Delay (µs):</b> " + String(stepDelayUs) + "</p>";

  // Status Tageslimit
  page += "<p><b>Tageslimit:</b> ";
  if (limitPerDayEnabled) {
    page += "aktiv (" + String(feedsToday) + " / " + String(maxFeedsPerDay) + " heute)";
  } else {
    page += "aus (unbegrenzt)";
  }
  page += "</p>";

  page += "<h3>Konfiguration</h3>";
  page += "<form method='POST' action='/set'>";

  for (int i = 0; i < MAX_TIMES; i++) {
    page += "Zeit " + String(i+1) + " (HH:MM): ";
    page += "<input name='t" + String(i) + "' value='" + htmlEscape(feedTimes[i]) + "' placeholder='08:00'>";
    page += "<br><br>";
  }

  page += "Steps pro Fütterung: <input name='steps' type='number' value='" + String(feedSteps) + "'><br><br>";
  page += "Step Delay (µs): <input name='delayus' type='number' value='" + String(stepDelayUs) + "'><br><br>";

  // Checkbox + maxFeedsPerDay
  page += "<label>";
  page += "<input type='checkbox' name='lim_en' ";
  page += (limitPerDayEnabled ? "checked" : "");
  page += "> Tageslimit aktivieren</label><br>";

  page += "Max. Fütterungen/Tag: ";
  page += "<input name='maxday' type='number' min='1' max='24' value='" + String(maxFeedsPerDay) + "'>";
  page += "<br><br>";

  page += "<button type='submit'>Speichern</button>";
  page += "</form>";

  page += "<h3>Manuell füttern</h3>";
  page += "<form method='POST' action='/feed'><button type='submit'>Jetzt füttern</button></form>";

  page += "<p style='margin-top:24px;color:#666'>Tipp: Erst Steps kalibrieren (z.B. 256/512/1024) bis die Futtermenge passt.</p>";
  page += "</body></html>";

  server.send(200, "text/html", page);
}

void handleSet() {
  // Zeiten
  for (int i = 0; i < MAX_TIMES; i++) {
    String key = "t" + String(i);
    if (server.hasArg(key)) {
      String v = server.arg(key);
      v.trim();
      if (v.length() == 0) {
        feedTimes[i] = "";
      } else if (validHHMM(v)) {
        feedTimes[i] = v;
      } else {
        // ungültig -> ignorieren
      }
    }
  }

  // Steps/Delay
  if (server.hasArg("steps")) {
    int s = server.arg("steps").toInt();
    if (s >= 1 && s <= 20000) feedSteps = s;
  }
  if (server.hasArg("delayus")) {
    int d = server.arg("delayus").toInt();
    if (d >= 500 && d <= 8000) stepDelayUs = d;
  }

  // Checkbox: ist nur vorhanden, wenn angehakt
  limitPerDayEnabled = server.hasArg("lim_en");
  if (server.hasArg("maxday")) {
    int m = server.arg("maxday").toInt();
    if (m >= 1 && m <= 24) maxFeedsPerDay = m;
  }

  saveConfig();
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleFeedNow() {
  ensureDailyCounterUpToDate();

  // Manuell zählt mit und respektiert das Limit
  if (limitPerDayEnabled && feedsToday >= maxFeedsPerDay) {
    server.send(429, "text/plain", "Tageslimit erreicht. Kein weiteres Fuettern heute.");
    return;
  }

  stepMotor(feedSteps);
  feedsToday++;

  server.sendHeader("Location", "/");
  server.send(303);
}

// -------------------- Zeit/NTP --------------------
void initTime() {
  // Europe/Berlin mit Sommerzeitregel (CET/CEST)
  setenv("TZ", "CET-1CEST,M3.5.0/2,M10.5.0/3", 1);
  tzset();

  configTime(0, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");

  // kurzer "best effort" sync (nicht ewig blocken)
  struct tm tm;
  for (int i = 0; i < 30; i++) {
    if (getLocalTime(&tm)) return;
    delay(200);
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(IN1, OUTPUT);
  pinMode(IN2, OUTPUT);
  pinMode(IN3, OUTPUT);
  pinMode(IN4, OUTPUT);
  motorOff();

  loadConfig();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WLAN verbinden");
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();
  Serial.print("IP: ");
  Serial.println(WiFi.localIP());

  initTime();
  ensureDailyCounterUpToDate();

  server.on("/", HTTP_GET, handleRoot);
  server.on("/set", HTTP_POST, handleSet);
  server.on("/feed", HTTP_POST, handleFeedNow);
  server.begin();

  Serial.println("Webserver läuft. Öffne die IP im Browser.");
}

void loop() {
  server.handleClient();

  // Zeit prüfen (1x pro Sekunde reicht)
  static unsigned long lastMs = 0;
  if (millis() - lastMs < 1000) return;
  lastMs = millis();

  struct tm tm;
  if (!getLocalTime(&tm)) return;

  // Tageswechsel -> Zähler reset
  if (tm.tm_yday != feedsYday) {
    feedsYday = tm.tm_yday;
    feedsToday = 0;
    lastTriggerMinute = -1;
  }

  int nowMinute = tm.tm_hour * 60 + tm.tm_min;

  // pro Minute nur einmal prüfen/triggern
  if (nowMinute == lastTriggerMinute) return;

  // Wenn Tageslimit aktiv und erreicht -> heute keine weitere Fütterung
  if (limitPerDayEnabled && feedsToday >= maxFeedsPerDay) return;

  // prüfen ob eine der Zeiten passt
  for (int i = 0; i < MAX_TIMES; i++) {
    if (!feedTimes[i].length()) continue;

    if (hhmmToMinute(feedTimes[i]) == nowMinute) {
      Serial.println("Füttere jetzt: " + feedTimes[i]);
      stepMotor(feedSteps);

      feedsToday++;
      lastTriggerMinute = nowMinute;
      break;
    }
  }
}
