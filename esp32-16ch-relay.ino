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
bool manualMode[NUM_RELAYS];

struct Schedule {
  int onHour;
  int onMinute;
  int offHour;
  int offMinute;
  bool days[7];
};

Schedule schedules[NUM_RELAYS];
String scheduleText[NUM_RELAYS];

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
  prefs.putBool((base + "_manual").c_str(), manualMode[r]);
  prefs.putBool((base + "_state").c_str(), relayState[r]);

  prefs.end();
}

void loadSchedules() {
  for (int r = 0; r < NUM_RELAYS; r++) {
    if (relayPins[r] == -1) {
      relayState[r] = false;
      manualMode[r] = false;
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

    scheduleText[r] = prefs.getString((base + "_txt").c_str(), "None");
    manualMode[r]   = prefs.getBool((base + "_manual").c_str(), false);
    relayState[r]   = prefs.getBool((base + "_state").c_str(), false);

    // Safe boot: keep everything OFF initially.
    digitalWrite(relayPins[r], HIGH);
  }
}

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
    report += "Schedule: ";
    report += scheduleText[i];
    report += "\n";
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

void parseDays(int r, String d) {
  for (int i = 0; i < 7; i++) schedules[r].days[i] = false;

  if (d.indexOf("Sun") >= 0) schedules[r].days[0] = true;
  if (d.indexOf("Mon") >= 0) schedules[r].days[1] = true;
  if (d.indexOf("Tue") >= 0) schedules[r].days[2] = true;
  if (d.indexOf("Wed") >= 0) schedules[r].days[3] = true;
  if (d.indexOf("Thu") >= 0) schedules[r].days[4] = true;
  if (d.indexOf("Fri") >= 0) schedules[r].days[5] = true;
  if (d.indexOf("Sat") >= 0) schedules[r].days[6] = true;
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

    manualMode[relayNum] = true;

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

    manualMode[relayNum] = false;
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
    if (manualMode[r]) continue;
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
  Serial.println("Schedules and saved states loaded");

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
  }

  delay(1000);
}
