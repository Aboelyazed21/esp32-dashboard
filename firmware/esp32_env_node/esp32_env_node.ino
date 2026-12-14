/*
 * ================================================================
 *  ESP32 Environment Node - temperature, humidity, soil moisture
 * ================================================================
 *  What it does
 *    Wakes from deep sleep every 5 minutes, reads a DHT11 and a
 *    capacitive soil probe, then publishes one reading to every
 *    channel that has credentials in secrets.h:
 *
 *      - InfluxDB Cloud : time series, line protocol
 *      - ntfy.sh        : JSON push + message history, which the
 *                         web dashboard reads back in the browser
 *      - e-mail (SMTP)  : alert / hourly summary, via ReadyMail
 *      - Telegram       : same moments, via the CallMeBot API
 *
 *    A channel whose credentials are empty is skipped, so a missing
 *    key never breaks the cycle. The board then returns to deep
 *    sleep; the wake counter survives in RTC memory.
 *
 *  Wiring
 *    DHT11 data  -> GPIO 4    (VCC 3V3, GND)
 *    Soil probe  -> GPIO 34   (analog output)
 *    Soil VCC    -> GPIO 27   (switched, so the probe is only powered
 *                              for the ~1 s it is being read)
 *
 *  Libraries (Arduino IDE > Tools > Manage Libraries)
 *    - DHT sensor library   by Adafruit
 *    - ReadyMail            by mobizt
 *
 *  Board: ESP32 Dev Module - Serial monitor 115200 baud
 * ================================================================
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <DHT.h>
#include <time.h>

#define ENABLE_SMTP
#include <ReadyMail.h>

#include "secrets.h"

// ------------------------------------------------------------------
// Hardware
// ------------------------------------------------------------------
static const uint8_t PIN_DHT        = 4;
static const uint8_t PIN_SOIL_ADC   = 34;
static const uint8_t PIN_SOIL_POWER = 27;

// Calibration: the raw ADC value in dry air, and in a glass of water.
// Change these two numbers for your own probe.
static const int SOIL_RAW_DRY = 3300;
static const int SOIL_RAW_WET = 1250;

// ------------------------------------------------------------------
// Timing
// ------------------------------------------------------------------
static const uint32_t SLEEP_SECONDS   = 5UL * 60UL;  // one cycle every 5 minutes
static const uint8_t  DHT_SAMPLES     = 3;           // DHT11 needs ~2 s between reads
static const uint32_t DHT_SAMPLE_GAP  = 2100;
static const uint8_t  SOIL_SAMPLES    = 8;
static const uint32_t SOIL_SAMPLE_GAP = 120;
static const uint32_t WIFI_TIMEOUT_MS = 15000;
static const uint32_t NTP_TIMEOUT_MS  = 8000;
static const uint16_t HTTP_TIMEOUT_MS = 8000;

// ------------------------------------------------------------------
// Notification rules
// ------------------------------------------------------------------
static const float    SOIL_ALERT_PCT  = 30.0f;  // soil below this -> alert
static const float    TEMP_ALERT_C    = 38.0f;  // air above this  -> alert
static const uint32_t HEARTBEAT_WAKES = 12;     // summary mail every 12 wakes (~1 h)

// ------------------------------------------------------------------
// Mail server: only the address and the app password live in
// secrets.h, the host is derived from the sender's domain below.
// ------------------------------------------------------------------
static const uint16_t SMTP_PORT = 465;

// Survives deep sleep, so the board knows how many cycles it has run.
RTC_DATA_ATTR uint32_t wakeCount = 0;

DHT dht(PIN_DHT, DHT11);
WiFiClientSecure tls;

// ------------------------------------------------------------------
// Small helpers
// ------------------------------------------------------------------
struct Reading {
  float    tempC   = NAN;
  float    humPct  = NAN;
  float    soilPct = NAN;
  int      soilRaw = 0;
  bool     dhtOk   = false;
  bool     soilOk  = false;
};

static bool isSet(const char *value) {
  return value != nullptr && value[0] != '\0';
}

static String smtpHostFor(const char *address) {
  String addr(address);
  int at = addr.indexOf('@');
  String domain = (at >= 0) ? addr.substring(at + 1) : addr;
  domain.toLowerCase();
  if (domain == "gmail.com" || domain == "googlemail.com") return "smtp.gmail.com";
  if (domain == "outlook.com" || domain == "hotmail.com" || domain == "live.com") return "smtp-mail.outlook.com";
  if (domain == "yahoo.com") return "smtp.mail.yahoo.com";
  if (domain == "icloud.com" || domain == "me.com") return "smtp.mail.me.com";
  return "smtp." + domain;
}

static String urlEncode(const String &text) {
  static const char *hex = "0123456789ABCDEF";
  String out;
  out.reserve(text.length() * 3);
  for (size_t i = 0; i < text.length(); i++) {
    char c = text[i];
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else if (c == ' ') {
      out += '+';
    } else {
      out += '%';
      out += hex[(c >> 4) & 0x0F];
      out += hex[c & 0x0F];
    }
  }
  return out;
}

// One line of text, reused by the mail, the Telegram message and the log.
static String summaryText(const Reading &r) {
  String s;
  if (r.dhtOk)  s += String(r.tempC, 1) + " C, " + String(r.humPct, 0) + "% RH";
  if (r.soilOk) { if (s.length()) s += ", "; s += "soil " + String(r.soilPct, 0) + "%"; }
  if (!s.length()) s = "no sensor data";
  return s;
}

// ------------------------------------------------------------------
// Sensors: every value is an average of several samples
// ------------------------------------------------------------------
static Reading readSensors() {
  Reading r;

  // Soil probe: power it only while measuring. Powered all the time,
  // a resistive probe eats itself away in a few weeks.
  digitalWrite(PIN_SOIL_POWER, HIGH);
  delay(150);
  long sum = 0;
  uint8_t used = 0;
  for (uint8_t i = 0; i < SOIL_SAMPLES; i++) {
    int raw = analogRead(PIN_SOIL_ADC);
    if (raw > 0) {
      sum += raw;
      used++;
    }
    delay(SOIL_SAMPLE_GAP);
  }
  digitalWrite(PIN_SOIL_POWER, LOW);

  if (used > 0) {
    r.soilRaw = (int)(sum / used);
    float pct = (float)(SOIL_RAW_DRY - r.soilRaw) * 100.0f / (float)(SOIL_RAW_DRY - SOIL_RAW_WET);
    r.soilPct = constrain(pct, 0.0f, 100.0f);
    r.soilOk  = true;
  }

  // DHT11: drop the NaN reads, average what is left.
  float tempSum = 0.0f;
  float humSum  = 0.0f;
  uint8_t good  = 0;
  for (uint8_t i = 0; i < DHT_SAMPLES; i++) {
    float t = dht.readTemperature();
    float h = dht.readHumidity();
    if (!isnan(t) && !isnan(h)) {
      tempSum += t;
      humSum  += h;
      good++;
    }
    if (i + 1 < DHT_SAMPLES) delay(DHT_SAMPLE_GAP);
  }
  if (good > 0) {
    r.tempC  = tempSum / good;
    r.humPct = humSum / good;
    r.dhtOk  = true;
  }
  return r;
}

// ------------------------------------------------------------------
// Network
// ------------------------------------------------------------------
static bool connectWiFi() {
  if (!isSet(WIFI_SSID)) {
    Serial.println("[wifi]   no credentials, skipped");
    return false;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) {
    delay(200);
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[wifi]   timed out");
    return false;
  }
  Serial.printf("[wifi]   connected, %s, %d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
  return true;
}

static void syncClock() {
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  uint32_t start = millis();
  while (time(nullptr) < 1700000000 && millis() - start < NTP_TIMEOUT_MS) {
    delay(100);
  }
}

// ------------------------------------------------------------------
// Channel 1: InfluxDB Cloud
// ------------------------------------------------------------------
static bool publishToInflux(const Reading &r) {
  if (!isSet(INFLUXDB_URL) || !isSet(INFLUXDB_ORG) ||
      !isSet(INFLUXDB_BUCKET) || !isSet(INFLUXDB_TOKEN)) {
    Serial.println("[influx] not configured, skipped");
    return false;
  }
  if (!r.dhtOk && !r.soilOk) {
    Serial.println("[influx] nothing to write");
    return false;
  }

  String fields;
  if (r.dhtOk)  fields += "temperature=" + String(r.tempC, 2) + ",humidity=" + String(r.humPct, 2) + ",";
  if (r.soilOk) fields += "soil=" + String(r.soilPct, 1) + ",soil_raw=" + String(r.soilRaw) + "i,";
  fields += "wake=" + String(wakeCount) + "i";

  String line = "environment,device=esp32,site=room " + fields;

  String url = String(INFLUXDB_URL);
  if (url.endsWith("/")) url.remove(url.length() - 1);
  url += "/api/v2/write?org=" + String(INFLUXDB_ORG) +
         "&bucket=" + String(INFLUXDB_BUCKET) + "&precision=s";

  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(tls, url)) {
    Serial.println("[influx] bad URL");
    return false;
  }
  http.addHeader("Authorization", String("Token ") + INFLUXDB_TOKEN);
  http.addHeader("Content-Type", "text/plain; charset=utf-8");
  int code = http.POST(line);
  http.end();

  Serial.printf("[influx] HTTP %d\n", code);
  return code >= 200 && code < 300;
}

// ------------------------------------------------------------------
// Channel 2: ntfy - the JSON body below is also the dashboard's data
// ------------------------------------------------------------------
static bool publishToNtfy(const Reading &r) {
  if (!isSet(NTFY_TOPIC)) {
    Serial.println("[ntfy]   no topic, skipped");
    return false;
  }

  String payload = "{\"t\":";
  payload += r.dhtOk ? String(r.tempC, 1) : String("null");
  payload += ",\"h\":";
  payload += r.dhtOk ? String(r.humPct, 1) : String("null");
  payload += ",\"s\":";
  payload += r.soilOk ? String(r.soilPct, 0) : String("null");
  payload += ",\"raw\":" + String(r.soilRaw);
  payload += ",\"wake\":" + String(wakeCount);
  payload += "}";

  String url = String("https://ntfy.sh/") + NTFY_TOPIC;

  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(tls, url)) {
    Serial.println("[ntfy]   bad URL");
    return false;
  }
  http.addHeader("Content-Type", "text/plain; charset=utf-8");
  http.addHeader("Title", summaryText(r));   // readable push notification
  http.addHeader("Tags", "thermometer");
  int code = http.POST(payload);
  http.end();

  Serial.printf("[ntfy]   HTTP %d\n", code);
  return code >= 200 && code < 300;
}

// ------------------------------------------------------------------
// Channel 3: e-mail through SMTP (ReadyMail)
// ------------------------------------------------------------------
static bool sendEmail(const Reading &r, bool alert) {
  if (!isSet(SMTP_SENDER) || !isSet(SMTP_APP_PASSWORD) || !isSet(MAIL_TO)) {
    Serial.println("[mail]   not configured, skipped");
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();   // pin the root CA here for production use
  SMTPClient smtp(client);

  String host = smtpHostFor(SMTP_SENDER);
  if (!smtp.connect(host.c_str(), SMTP_PORT, [](SMTPStatus status) {
        Serial.printf("[smtp]   %s\n", status.text);
      })) {
    Serial.println("[mail]   connect failed");
    return false;
  }
  if (!smtp.authenticate(SMTP_SENDER, SMTP_APP_PASSWORD, readymail_auth_password)) {
    Serial.println("[mail]   login rejected");
    smtp.stop();
    return false;
  }

  String subject = alert ? "ESP32 alert: " : "ESP32 report: ";
  subject += summaryText(r);

  String body;
  body += "Reading #" + String(wakeCount) + "\r\n\r\n";
  body += "Temperature : " + (r.dhtOk ? String(r.tempC, 1) + " C" : String("no data")) + "\r\n";
  body += "Humidity    : " + (r.dhtOk ? String(r.humPct, 0) + " %" : String("no data")) + "\r\n";
  body += "Soil        : " + (r.soilOk ? String(r.soilPct, 0) + " % (raw " + String(r.soilRaw) + ")" : String("no data")) + "\r\n\r\n";
  body += alert ? "Attention: a value is outside its normal range.\r\n" : "Hourly summary.\r\n";
  body += "Next reading in " + String(SLEEP_SECONDS / 60) + " minutes.\r\n";

  SMTPMessage msg;
  msg.headers.add(rfc822_from, String("ESP32 node <") + SMTP_SENDER + ">");
  msg.headers.add(rfc822_to, String(MAIL_TO));
  msg.headers.add(rfc822_subject, subject);
  msg.text.body(body);
  msg.timestamp = time(nullptr);

  bool sent = smtp.send(msg);
  smtp.stop();
  Serial.printf("[mail]   %s\n", sent ? "sent" : "failed");
  return sent;
}

// ------------------------------------------------------------------
// Channel 4: Telegram through the CallMeBot text API
// ------------------------------------------------------------------
static bool sendTelegram(const Reading &r, bool alert) {
  if (!isSet(TELEGRAM_USER)) {
    Serial.println("[tg]     no username, skipped");
    return false;
  }
  String user = String(TELEGRAM_USER);
  if (!user.startsWith("@")) user = "@" + user;

  String text = alert ? "ESP32 alert - " : "ESP32 - ";
  text += summaryText(r);
  text += " (wake " + String(wakeCount) + ")";

  String url = "https://api.callmebot.com/text.php?user=" + urlEncode(user) +
               "&text=" + urlEncode(text);

  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(tls, url)) {
    Serial.println("[tg]     bad URL");
    return false;
  }
  int code = http.GET();
  http.end();

  Serial.printf("[tg]     HTTP %d\n", code);
  return code >= 200 && code < 300;
}

// ------------------------------------------------------------------
// Sleep
// ------------------------------------------------------------------
static void goToSleep() {
  Serial.printf("[sleep]  %lu s, free heap %u bytes\n",
                (unsigned long)SLEEP_SECONDS, (unsigned)ESP.getFreeHeap());
  Serial.flush();

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);

  esp_sleep_enable_timer_wakeup((uint64_t)SLEEP_SECONDS * 1000000ULL);
  esp_deep_sleep_start();
}

// ------------------------------------------------------------------
// One cycle, then back to sleep
// ------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(200);
  wakeCount++;

  Serial.println();
  Serial.printf("=== wake #%lu (%s) ===\n", (unsigned long)wakeCount,
                wakeCount == 1 ? "cold boot" : "timer");

  pinMode(PIN_SOIL_POWER, OUTPUT);
  digitalWrite(PIN_SOIL_POWER, LOW);
  analogReadResolution(12);

  // The DHT11 needs about two seconds after power-up before its first
  // answer is trustworthy, so give it that before reading anything.
  dht.begin();
  delay(2000);

  Reading r = readSensors();
  Serial.println("[sensors] " + summaryText(r));

  bool alert  = (r.soilOk && r.soilPct < SOIL_ALERT_PCT) ||
                (r.dhtOk && r.tempC > TEMP_ALERT_C);
  bool notify = alert || wakeCount == 1 || (wakeCount % HEARTBEAT_WAKES) == 0;

  if (connectWiFi()) {
    syncClock();

    publishToInflux(r);   // every cycle
    publishToNtfy(r);     // every cycle: the dashboard lives on this stream

    if (notify) {
      sendEmail(r, alert);
      sendTelegram(r, alert);
    } else {
      Serial.println("[notify] quiet cycle, alert + hourly summary only");
    }
  }

  goToSleep();
}

void loop() {
  // Never reached: setup() always ends in deep sleep.
}
