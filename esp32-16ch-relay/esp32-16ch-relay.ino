#include <WiFi.h>
#include <PubSubClient.h>
#include "time.h"
#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include "secrets.h"

#define NUM_RELAYS 16
Preferences prefs;

// ================= BUILD TARGET =================
// 1 = TEST build (isolated client id + topics), 0 = PRODUCTION build
#define TEST_BUILD 1

#if TEST_BUILD
  #define MQTT_CLIENT_ID SECRET_MQTT_CLIENT_ID_TEST
  #define TOPIC_BASE     SECRET_TOPIC_BASE_TEST
#else
  #define MQTT_CLIENT_ID SECRET_MQTT_CLIENT_ID_PROD
  #define TOPIC_BASE     SECRET_TOPIC_BASE_PROD
#endif

// ================= MQTT =================
const char* mqtt_server = "broker.hivemq.com";
const uint16_t mqtt_port = 1883;
const char* mqtt_client_id = MQTT_CLIENT_ID;

WiFiClient espClient;
PubSubClient client(espClient);

String topic_cmd       = TOPIC_BASE "/cmd";
String topic_schedule  = TOPIC_BASE "/schedule";
String topic_status    = TOPIC_BASE "/status";
String topic_statusreq = TOPIC_BASE "/statusreq";
String topic_timer     = TOPIC_BASE "/timer";
String topic_cyclic    = TOPIC_BASE "/cyclic";

// ================= TWILIO SMS =================
// Set to 0 to mute SMS (useful during testing to avoid Twilio charges)
// Credentials (TWILIO_ACCOUNT_SID, TWILIO_AUTH_TOKEN, TWILIO_FROM, TWILIO_TO)
// are defined in secrets.h (gitignored).
#define SMS_ENABLED 1

// ================= RELAY PIN MAP =================
int relayPins[NUM_RELAYS] = {
  23, 32,
  22, 33,
  21, 25,
  19, 26,
  -1, -1,
  -1, -1,
  18, 27,
  13, 14
};

bool relayState[NUM_RELAYS];

// Per-relay mode
#define MODE_SCHEDULE 0
#define MODE_MANUAL   1
#define MODE_TIMER    2
uint8_t  relayMode[NUM_RELAYS];
uint32_t timerTotalSec[NUM_RELAYS];   // configured timer duration (persisted)
unsigned long timerEndMs[NUM_RELAYS]; // millis() deadline; 0 = no active timer

struct Schedule {
  int onHour;
  int onMinute;
  int offHour;
  int offMinute;
  bool days[7];
};

Schedule schedules[NUM_RELAYS];
String scheduleText[NUM_RELAYS];

// ================= CYCLIC GROUP =================
struct CyclicGroup {
  bool enabled;
  bool days[7];
  int startHour;
  int startMinute;
  int seqLen;
  int relayIdx[NUM_RELAYS];
  uint32_t durationSec[NUM_RELAYS];
};

CyclicGroup cyclic;
String cyclicDaysText;

bool cyclicRunning = false;
int  cyclicStepIdx = 0;
unsigned long cyclicStepEndMs = 0;
int  cyclicLastTriggerYDay = -1;
bool cyclicOwned[NUM_RELAYS];

// ================= TIME =================
const char* ntpServer = "pool.ntp.org";
const long gmtOffset_sec = 19800;
const int daylightOffset_sec = 0;

// ================= RETRY TIMERS =================
unsigned long lastWiFiAttempt = 0;
unsigned long lastMqttAttempt = 0;
const unsigned long WIFI_RETRY_MS = 10000;
const unsigned long MQTT_RETRY_MS = 5000;

// ================= BOOT CONTROL =================
unsigned long bootMillis = 0;
const unsigned long BOOT_SETTLE_MS = 3000;
bool restoredOutputs = false;
bool ntpConfigured = false;

void saveSchedule(int r) {
  prefs.begin("relaycfg", false);

  String base = "r" + String(r);

  prefs.putInt((base + "_onH").c_str(), schedules[r].onHour);
  prefs.putInt((base + "_onM").c_str(), schedules[r].onMinute);
  prefs.putInt((base + "_offH").c_str(), schedules[r].offHour);
  prefs.putInt((base + "_offM").c_str(), schedules[r].offMinute);

  for (int i = 0; i < 7; i++) {
    prefs.putBool((base + "_d" + String(i)).c_str(), schedules[r].days[i]);
  }

  prefs.putString((base + "_txt").c_str(), scheduleText[r]);
  prefs.putUChar((base + "_mode").c_str(), relayMode[r]);
  prefs.putUInt((base + "_tsec").c_str(), timerTotalSec[r]);
  prefs.putBool((base + "_state").c_str(), relayState[r]);

  prefs.end();
}

void loadSchedules() {
  for (int r = 0; r < NUM_RELAYS; r++) {
    cyclicOwned[r] = false;
    timerEndMs[r] = 0;

    if (relayPins[r] == -1) {
      relayState[r] = false;
      relayMode[r] = MODE_SCHEDULE;
      timerTotalSec[r] = 0;
      scheduleText[r] = "Unused";
      continue;
    }

    String base = "r" + String(r);

    schedules[r].onHour    = prefs.getInt((base + "_onH").c_str(), 0);
    schedules[r].onMinute  = prefs.getInt((base + "_onM").c_str(), 0);
    schedules[r].offHour   = prefs.getInt((base + "_offH").c_str(), 0);
    schedules[r].offMinute = prefs.getInt((base + "_offM").c_str(), 0);

    for (int i = 0; i < 7; i++) {
      schedules[r].days[i] = prefs.getBool((base + "_d" + String(i)).c_str(), false);
    }

    scheduleText[r]   = prefs.getString((base + "_txt").c_str(), "None");
    timerTotalSec[r]  = prefs.getUInt((base + "_tsec").c_str(), 0);
    relayState[r]     = prefs.getBool((base + "_state").c_str(), false);

    uint8_t savedMode = prefs.getUChar((base + "_mode").c_str(), 0xFF);
    if (savedMode == 0xFF) {
      bool legacyManual = prefs.getBool((base + "_manual").c_str(), false);
      relayMode[r] = legacyManual ? MODE_MANUAL : MODE_SCHEDULE;
    } else {
      relayMode[r] = savedMode;
    }

    // Safety: TIMER relays must not auto-resume after reboot.
    if (relayMode[r] == MODE_TIMER) {
      relayState[r] = false;
    }

    // Safe boot: keep everything OFF initially.
    digitalWrite(relayPins[r], HIGH);
  }
}

void saveCyclic() {
  prefs.begin("relaycfg", false);

  prefs.putBool("cyc_en", cyclic.enabled);
  prefs.putInt("cyc_sh", cyclic.startHour);
  prefs.putInt("cyc_sm", cyclic.startMinute);
  prefs.putInt("cyc_n",  cyclic.seqLen);

  uint8_t mask = 0;
  for (int i = 0; i < 7; i++) if (cyclic.days[i]) mask |= (1 << i);
  prefs.putUChar("cyc_days", mask);
  prefs.putString("cyc_dtxt", cyclicDaysText);

  for (int i = 0; i < NUM_RELAYS; i++) {
    String kr = "cyc_r" + String(i);
    String ks = "cyc_s" + String(i);
    prefs.putInt(kr.c_str(), cyclic.relayIdx[i]);
    prefs.putUInt(ks.c_str(), cyclic.durationSec[i]);
  }

  prefs.end();
}

void loadCyclic() {
  cyclic.enabled     = prefs.getBool("cyc_en", false);
  cyclic.startHour   = prefs.getInt("cyc_sh", 0);
  cyclic.startMinute = prefs.getInt("cyc_sm", 0);
  cyclic.seqLen      = prefs.getInt("cyc_n", 0);
  if (cyclic.seqLen < 0) cyclic.seqLen = 0;
  if (cyclic.seqLen > NUM_RELAYS) cyclic.seqLen = NUM_RELAYS;

  uint8_t mask = prefs.getUChar("cyc_days", 0);
  for (int i = 0; i < 7; i++) cyclic.days[i] = (mask & (1 << i)) != 0;
  cyclicDaysText = prefs.getString("cyc_dtxt", "");

  for (int i = 0; i < NUM_RELAYS; i++) {
    cyclic.relayIdx[i]    = prefs.getInt(("cyc_r" + String(i)).c_str(), -1);
    cyclic.durationSec[i] = prefs.getUInt(("cyc_s" + String(i)).c_str(), 0);
  }

  cyclicRunning = false;
  cyclicStepIdx = 0;
  cyclicStepEndMs = 0;
  cyclicLastTriggerYDay = -1;
}

// Parses "r:m:s,r:m:s,..." (1-based relay numbers) into outIdx/outDur (0-based).
// Returns count on success, -1 on parse/validation error.
int parseCyclicList(const String& s, int outIdx[], uint32_t outDur[], int maxN) {
  int count = 0;
  int start = 0;
  int len = (int)s.length();

  while (start < len && count < maxN) {
    int comma = s.indexOf(',', start);
    String tok = (comma == -1) ? s.substring(start) : s.substring(start, comma);
    tok.trim();

    if (tok.length() > 0) {
      int c1 = tok.indexOf(':');
      int c2 = (c1 >= 0) ? tok.indexOf(':', c1 + 1) : -1;
      if (c1 < 0 || c2 < 0) return -1;

      int r   = tok.substring(0, c1).toInt();
      int m   = tok.substring(c1 + 1, c2).toInt();
      int sec = tok.substring(c2 + 1).toInt();

      if (r < 1 || r > NUM_RELAYS) return -1;
      if (m < 0 || sec < 0 || sec > 59) return -1;

      uint32_t dur = (uint32_t)m * 60 + (uint32_t)sec;
      if (dur == 0) return -1;

      outIdx[count] = r - 1;
      outDur[count] = dur;
      count++;
    }

    if (comma == -1) break;
    start = comma + 1;
  }
  return count;
}

// Forward declaration (definition later, after setRelay).
void stopCyclicIfRunning(const char* reason);


void restoreRelayOutputs() {
  if (restoredOutputs) return;

  Serial.println("Restoring saved relay states...");

  for (int r = 0; r < NUM_RELAYS; r++) {
    if (relayPins[r] == -1) continue;

    digitalWrite(relayPins[r], relayState[r] ? LOW : HIGH);

    Serial.print("Relay ");
    Serial.print(r + 1);
    Serial.print(" restored to ");
    Serial.println(relayState[r] ? "ON" : "OFF");

    delay(150);
  }

  restoredOutputs = true;
}

const char* relayModeName(int r) {
  if (cyclicOwned[r]) return "CYCLIC";
  switch (relayMode[r]) {
    case MODE_MANUAL: return "MANUAL";
    case MODE_TIMER:  return "TIMER";
    default:          return "SCHED";
  }
}

void publishFullStatus() {
  String report = "\n---- Relay Status ----\n";

  for (int i = 0; i < NUM_RELAYS; i++) {
    report += "Relay ";
    report += String(i + 1);
    report += " (Pin ";
    report += String(relayPins[i]);
    report += ") ";

    if (relayPins[i] == -1) {
      report += "Unused\n";
      continue;
    }

    report += relayState[i] ? "ON  " : "OFF ";
    report += "[";
    report += relayModeName(i);
    report += "] ";

    if (relayMode[i] == MODE_TIMER) {
      uint32_t tot = timerTotalSec[i];
      report += "Timer: " + String(tot / 60) + "m" + String(tot % 60) + "s";
      if (timerEndMs[i] != 0) {
        long remMs = (long)(timerEndMs[i] - millis());
        if (remMs < 0) remMs = 0;
        uint32_t remS = (uint32_t)remMs / 1000;
        report += " (rem " + String(remS / 60) + "m" + String(remS % 60) + "s)";
      }
      report += "\n";
    } else {
      report += "Schedule: ";
      report += scheduleText[i];
      report += "\n";
    }
  }

  // Cyclic summary
  report += "---- Cyclic ----\n";
  report += cyclic.enabled ? "Enabled" : "Disabled";
  if (cyclic.seqLen > 0) {
    char tbuf[8];
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d", cyclic.startHour, cyclic.startMinute);
    report += "  Days: ";
    report += cyclicDaysText.length() > 0 ? cyclicDaysText : String("-");
    report += "  Start: ";
    report += tbuf;
    report += "\n  Seq: ";
    for (int i = 0; i < cyclic.seqLen; i++) {
      uint32_t d = cyclic.durationSec[i];
      report += "R" + String(cyclic.relayIdx[i] + 1) + "(" +
                String(d / 60) + "m" + String(d % 60) + "s)";
      if (i < cyclic.seqLen - 1) report += " -> ";
    }
    report += "\n";
    if (cyclicRunning) {
      int curR = cyclic.relayIdx[cyclicStepIdx];
      long remMs = (long)(cyclicStepEndMs - millis());
      if (remMs < 0) remMs = 0;
      uint32_t remS = (uint32_t)remMs / 1000;
      report += "  Running: step " + String(cyclicStepIdx + 1) + "/" +
                String(cyclic.seqLen) + " R" + String(curR + 1) +
                " rem " + String(remS / 60) + "m" + String(remS % 60) + "s\n";
    }
  } else {
    report += "  (not configured)\n";
  }

  if (client.connected()) {
    if (!client.publish(topic_status.c_str(), report.c_str())) {
      Serial.println("Failed to publish status");
    }
  }

  Serial.println(report);
}

void sendSMS(const String& body) {
#if SMS_ENABLED
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("SMS skipped: WiFi not connected");
    return;
  }

  WiFiClientSecure clientSecure;
  clientSecure.setInsecure();

  HTTPClient http;
  String url = "https://api.twilio.com/2010-04-01/Accounts/";
  url += TWILIO_ACCOUNT_SID;
  url += "/Messages.json";

  http.begin(clientSecure, url);
  http.setAuthorization(TWILIO_ACCOUNT_SID, TWILIO_AUTH_TOKEN);
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");

  String postData = "To=" + String(TWILIO_TO) +
                    "&From=" + String(TWILIO_FROM) +
                    "&Body=" + body;

  int httpCode = http.POST(postData);
  Serial.print("Twilio response: ");
  Serial.println(httpCode);
  http.end();
#endif
}

void setRelay(int r, bool on, String reason) {
  if (r < 0 || r >= NUM_RELAYS || relayPins[r] == -1) return;

  bool changed = (relayState[r] != on);
  relayState[r] = on;
  digitalWrite(relayPins[r], on ? LOW : HIGH);

  Serial.print("Relay ");
  Serial.print(r + 1);
  Serial.print(" -> ");
  Serial.print(on ? "ON" : "OFF");
  Serial.print(" by ");
  Serial.println(reason);

  saveSchedule(r);
  publishFullStatus();

  if (changed) {
    String sms = String(mqtt_client_id) + ": Relay " + String(r + 1) +
                 " -> " + (on ? "ON" : "OFF") + " by " + reason;
    sendSMS(sms);
  }
}

bool tryWiFi(const char* ssid, const char* pass, unsigned long timeoutMs) {
  Serial.print("Connecting to WiFi: ");
  Serial.println(ssid);

  WiFi.begin(ssid, pass);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("WiFi connected. IP: ");
    Serial.println(WiFi.localIP());

    if (!ntpConfigured) {
      configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
      ntpConfigured = true;
      Serial.println("NTP configured");
    }

    return true;
  }

  Serial.println("WiFi connect timeout");
  WiFi.disconnect(true, true);
  delay(200);
  return false;
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  unsigned long now = millis();
  if (now - lastWiFiAttempt < WIFI_RETRY_MS) return;
  lastWiFiAttempt = now;

  Serial.println("WiFi reconnect attempt...");
  if (tryWiFi(ssid1, pass1, 8000)) return;
  tryWiFi(ssid2, pass2, 8000);
}

void parseDayString(const String& d, bool out[7]) {
  for (int i = 0; i < 7; i++) out[i] = false;

  if (d.indexOf("Sun") >= 0) out[0] = true;
  if (d.indexOf("Mon") >= 0) out[1] = true;
  if (d.indexOf("Tue") >= 0) out[2] = true;
  if (d.indexOf("Wed") >= 0) out[3] = true;
  if (d.indexOf("Thu") >= 0) out[4] = true;
  if (d.indexOf("Fri") >= 0) out[5] = true;
  if (d.indexOf("Sat") >= 0) out[6] = true;
}

void parseDays(int r, String d) {
  parseDayString(d, schedules[r].days);
}

void callback(char* topic, byte* payload, unsigned int length) {
  String t = String(topic);
  String msg;

  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }
  msg.trim();

  if (t == topic_cmd) {
    int relayNum = -1;
    char state[10] = {0};

    if (sscanf(msg.c_str(), "%d %9s", &relayNum, state) != 2) {
      Serial.println("Invalid manual command. Use: <relay> <on|off>");
      return;
    }

    relayNum -= 1;
    if (relayNum < 0 || relayNum >= NUM_RELAYS || relayPins[relayNum] == -1) {
      Serial.println("Invalid relay number in manual command");
      return;
    }

    relayMode[relayNum] = MODE_MANUAL;
    timerEndMs[relayNum] = 0;

    if (String(state) == "on") {
      setRelay(relayNum, true, "MANUAL");
    } else if (String(state) == "off") {
      setRelay(relayNum, false, "MANUAL");
    } else {
      Serial.println("Invalid relay state. Use: on/off");
    }
  }

  else if (t == topic_schedule) {
    int relayNum = -1;
    char daysPart[50] = {0};
    char timePart[20] = {0};

    if (sscanf(msg.c_str(), "%d %49s %19s", &relayNum, daysPart, timePart) != 3) {
      Serial.println("Invalid schedule command. Use: <relay> <days> <HH:MM-HH:MM>");
      return;
    }

    relayNum -= 1;
    if (relayNum < 0 || relayNum >= NUM_RELAYS || relayPins[relayNum] == -1) {
      Serial.println("Invalid relay number in schedule command");
      return;
    }

    int onHour = -1, onMinute = -1, offHour = -1, offMinute = -1;
    if (sscanf(timePart, "%d:%d-%d:%d", &onHour, &onMinute, &offHour, &offMinute) != 4) {
      Serial.println("Invalid time range. Use: HH:MM-HH:MM");
      return;
    }

    if (onHour < 0 || onHour > 23 || offHour < 0 || offHour > 23 ||
        onMinute < 0 || onMinute > 59 || offMinute < 0 || offMinute > 59) {
      Serial.println("Time values out of range");
      return;
    }

    relayMode[relayNum] = MODE_SCHEDULE;
    timerEndMs[relayNum] = 0;
    parseDays(relayNum, String(daysPart));

    schedules[relayNum].onHour = onHour;
    schedules[relayNum].onMinute = onMinute;
    schedules[relayNum].offHour = offHour;
    schedules[relayNum].offMinute = offMinute;
    scheduleText[relayNum] = String(daysPart) + " " + String(timePart);

    saveSchedule(relayNum);
    publishFullStatus();

    String sms = String(mqtt_client_id) + ": Relay " + String(relayNum + 1) +
                 " schedule " + scheduleText[relayNum];
    sendSMS(sms);
  }

  else if (t == topic_timer) {
    // Format: "<relay> <min> <sec>"  or  "<relay> off"
    int sp1 = msg.indexOf(' ');
    if (sp1 < 0) {
      Serial.println("Invalid timer cmd. Use: <relay> <min> <sec>  or  <relay> off");
      return;
    }
    int relayNum = msg.substring(0, sp1).toInt();
    String rest = msg.substring(sp1 + 1);
    rest.trim();

    relayNum -= 1;
    if (relayNum < 0 || relayNum >= NUM_RELAYS || relayPins[relayNum] == -1) {
      Serial.println("Invalid relay number in timer command");
      return;
    }

    if (rest.equalsIgnoreCase("off")) {
      timerEndMs[relayNum] = 0;
      relayMode[relayNum] = MODE_MANUAL;
      setRelay(relayNum, false, "TIMER-CANCEL");
      return;
    }

    int sp2 = rest.indexOf(' ');
    if (sp2 < 0) {
      Serial.println("Invalid timer cmd. Use: <relay> <min> <sec>");
      return;
    }
    int minutes = rest.substring(0, sp2).toInt();
    int seconds = rest.substring(sp2 + 1).toInt();

    if (minutes < 0 || seconds < 0 || seconds > 59) {
      Serial.println("Timer values out of range (sec 0-59)");
      return;
    }
    uint32_t totalSec = (uint32_t)minutes * 60 + (uint32_t)seconds;
    if (totalSec == 0) {
      Serial.println("Timer must be > 0");
      return;
    }

    relayMode[relayNum]     = MODE_TIMER;
    timerTotalSec[relayNum] = totalSec;
    timerEndMs[relayNum]    = millis() + totalSec * 1000UL;
    setRelay(relayNum, true, "TIMER");

    String sms = String(mqtt_client_id) + ": Relay " + String(relayNum + 1) +
                 " TIMER " + String(minutes) + "m" + String(seconds) + "s";
    sendSMS(sms);
  }

  else if (t == topic_cyclic) {
    // Sub-commands:
    //   set <days> <HH:MM> <r:m:s,r:m:s,...>
    //   enable
    //   disable
    //   clear
    if (msg.equalsIgnoreCase("enable")) {
      cyclic.enabled = true;
      saveCyclic();
      publishFullStatus();
      return;
    }
    if (msg.equalsIgnoreCase("disable")) {
      cyclic.enabled = false;
      stopCyclicIfRunning("CYCLIC-DISABLED");
      saveCyclic();
      publishFullStatus();
      return;
    }
    if (msg.equalsIgnoreCase("clear")) {
      cyclic.enabled = false;
      cyclic.seqLen = 0;
      for (int i = 0; i < 7; i++) cyclic.days[i] = false;
      cyclic.startHour = 0;
      cyclic.startMinute = 0;
      cyclicDaysText = "";
      stopCyclicIfRunning("CYCLIC-CLEARED");
      saveCyclic();
      publishFullStatus();
      return;
    }

    if (msg.startsWith("set ") || msg.startsWith("SET ")) {
      String rest = msg.substring(4);
      rest.trim();

      int sp1 = rest.indexOf(' ');
      int sp2 = (sp1 >= 0) ? rest.indexOf(' ', sp1 + 1) : -1;
      if (sp1 < 0 || sp2 < 0) {
        Serial.println("Invalid cyclic set. Use: set <days> <HH:MM> <r:m:s,...>");
        return;
      }
      String daysStr = rest.substring(0, sp1);
      String timeStr = rest.substring(sp1 + 1, sp2);
      String listStr = rest.substring(sp2 + 1);
      listStr.trim();

      int sh = -1, sm = -1;
      if (sscanf(timeStr.c_str(), "%d:%d", &sh, &sm) != 2 ||
          sh < 0 || sh > 23 || sm < 0 || sm > 59) {
        Serial.println("Invalid cyclic time. Use: HH:MM");
        return;
      }

      int tmpIdx[NUM_RELAYS];
      uint32_t tmpDur[NUM_RELAYS];
      int n = parseCyclicList(listStr, tmpIdx, tmpDur, NUM_RELAYS);
      if (n <= 0) {
        Serial.println("Invalid cyclic list. Use: r:m:s,r:m:s,...");
        return;
      }
      for (int i = 0; i < n; i++) {
        if (relayPins[tmpIdx[i]] == -1) {
          Serial.println("Cyclic list contains unused relay");
          return;
        }
      }

      parseDayString(daysStr, cyclic.days);
      cyclicDaysText     = daysStr;
      cyclic.startHour   = sh;
      cyclic.startMinute = sm;
      cyclic.seqLen      = n;
      for (int i = 0; i < n; i++) {
        cyclic.relayIdx[i]    = tmpIdx[i];
        cyclic.durationSec[i] = tmpDur[i];
      }
      cyclic.enabled = true;

      stopCyclicIfRunning("CYCLIC-RECONFIG");
      cyclicLastTriggerYDay = -1;
      saveCyclic();
      publishFullStatus();

      String sms = String(mqtt_client_id) + ": Cyclic " + daysStr + " " +
                   timeStr + " seq=" + String(n);
      sendSMS(sms);
      return;
    }

    Serial.println("Unknown cyclic subcommand. Use: set/enable/disable/clear");
  }

  else if (t == topic_statusreq) {
    publishFullStatus();
  }
}

void reconnectMQTT() {
  if (WiFi.status() != WL_CONNECTED || client.connected()) return;

  unsigned long now = millis();
  if (now - lastMqttAttempt < MQTT_RETRY_MS) return;
  lastMqttAttempt = now;

  Serial.println("MQTT reconnect attempt...");

  if (client.connect(mqtt_client_id)) {
    Serial.println("MQTT connected");
    client.subscribe(topic_cmd.c_str());
    client.subscribe(topic_schedule.c_str());
    client.subscribe(topic_statusreq.c_str());
    client.subscribe(topic_timer.c_str());
    client.subscribe(topic_cyclic.c_str());
    publishFullStatus();
  } else {
    Serial.print("MQTT connect failed, state=");
    Serial.println(client.state());
  }
}

void evaluateSchedules() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return;

  int today = timeinfo.tm_wday;
  int now = timeinfo.tm_hour * 60 + timeinfo.tm_min;

  for (int r = 0; r < NUM_RELAYS; r++) {
    if (relayPins[r] == -1) continue;
    if (relayMode[r] != MODE_SCHEDULE) continue;
    if (cyclicOwned[r]) continue;
    if (!schedules[r].days[today]) continue;

    int onT = schedules[r].onHour * 60 + schedules[r].onMinute;
    int offT = schedules[r].offHour * 60 + schedules[r].offMinute;

    if (now >= onT && now < offT && !relayState[r]) {
      setRelay(r, true, "SCHEDULE");
      delay(150);
    }

    if ((now < onT || now >= offT) && relayState[r]) {
      setRelay(r, false, "SCHEDULE");
      delay(150);
    }
  }
}

void evaluateTimers() {
  unsigned long now = millis();
  for (int r = 0; r < NUM_RELAYS; r++) {
    if (relayPins[r] == -1) continue;
    if (relayMode[r] != MODE_TIMER) continue;
    if (timerEndMs[r] == 0) continue;
    if ((long)(now - timerEndMs[r]) >= 0) {
      timerEndMs[r] = 0;
      setRelay(r, false, "TIMER-END");
      delay(150);
    }
  }
}

void stopCyclicIfRunning(const char* reason) {
  if (!cyclicRunning) return;
  for (int i = 0; i < cyclic.seqLen; i++) {
    int r = cyclic.relayIdx[i];
    if (r < 0 || r >= NUM_RELAYS) continue;
    cyclicOwned[r] = false;
    if (relayState[r]) {
      setRelay(r, false, reason);
      delay(150);
    }
  }
  cyclicRunning = false;
  cyclicStepIdx = 0;
  cyclicStepEndMs = 0;
}

void evaluateCyclic() {
  if (!cyclic.enabled) {
    if (cyclicRunning) stopCyclicIfRunning("CYCLIC-DISABLED");
    return;
  }
  if (cyclic.seqLen <= 0) return;

  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) return;

  unsigned long now = millis();

  if (cyclicRunning) {
    if ((long)(now - cyclicStepEndMs) >= 0) {
      int curR = cyclic.relayIdx[cyclicStepIdx];
      if (curR >= 0 && curR < NUM_RELAYS) {
        cyclicOwned[curR] = false;
        setRelay(curR, false, "CYCLIC-STEP-END");
        delay(150);
      }
      cyclicStepIdx++;
      if (cyclicStepIdx >= cyclic.seqLen) {
        cyclicRunning = false;
        cyclicStepEndMs = 0;
        Serial.println("Cyclic sequence complete");
      } else {
        int nextR = cyclic.relayIdx[cyclicStepIdx];
        if (nextR >= 0 && nextR < NUM_RELAYS && relayPins[nextR] != -1) {
          cyclicOwned[nextR] = true;
          cyclicStepEndMs = millis() + (unsigned long)cyclic.durationSec[cyclicStepIdx] * 1000UL;
          setRelay(nextR, true, "CYCLIC-STEP");
        } else {
          cyclicRunning = false;
          cyclicStepEndMs = 0;
        }
      }
    }
    return;
  }

  int today = timeinfo.tm_wday;
  if (!cyclic.days[today]) return;

  int nowMin   = timeinfo.tm_hour * 60 + timeinfo.tm_min;
  int startMin = cyclic.startHour * 60 + cyclic.startMinute;
  if (nowMin < startMin) return;

  // Grace window after boot: don't re-trigger if we're more than 60 min past start.
  if (nowMin - startMin > 60) return;

  if (cyclicLastTriggerYDay == timeinfo.tm_yday) return;

  cyclicLastTriggerYDay = timeinfo.tm_yday;
  cyclicStepIdx = 0;
  int r0 = cyclic.relayIdx[0];
  if (r0 < 0 || r0 >= NUM_RELAYS || relayPins[r0] == -1) return;

  cyclicRunning = true;
  cyclicOwned[r0] = true;
  cyclicStepEndMs = now + (unsigned long)cyclic.durationSec[0] * 1000UL;
  setRelay(r0, true, "CYCLIC-START");
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nBOOT START");

  prefs.begin("relaycfg", false);

  for (int i = 0; i < NUM_RELAYS; i++) {
    if (relayPins[i] == -1) continue;
    pinMode(relayPins[i], OUTPUT);
    digitalWrite(relayPins[i], HIGH);
  }

  Serial.println("All relays forced OFF for safe startup");

  loadSchedules();
  loadCyclic();
  Serial.println("Schedules, cyclic config and saved states loaded");

  connectWiFi();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Boot continuing without WiFi (NTP will configure on first connect)");
  }

  client.setServer(mqtt_server, mqtt_port);
  client.setBufferSize(2048);
  client.setCallback(callback);

  bootMillis = millis();
  Serial.println("BOOT COMPLETE");
}

void loop() {
  connectWiFi();
  reconnectMQTT();

  if (client.connected()) {
    client.loop();
  }

  if (!restoredOutputs && millis() - bootMillis >= BOOT_SETTLE_MS) {
    restoreRelayOutputs();
    publishFullStatus();
  }

  if (restoredOutputs) {
    evaluateSchedules();
    evaluateTimers();
    evaluateCyclic();
  }

  delay(1000);
}
