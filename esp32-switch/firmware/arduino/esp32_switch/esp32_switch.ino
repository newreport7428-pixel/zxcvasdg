/*
 * ESP32-C3 Smart Switch Mini — Arduino firmware (ไม่ต้องใช้ Home Assistant)
 *
 * บอร์ด: "ESP32C3 Dev Module", USB CDC On Boot: Enabled
 * ไม่ต้องลง library เพิ่ม (ใช้แต่ของใน ESP32 Arduino core 3.x)
 *
 * ใช้งาน:
 *   - ครั้งแรก/ต่อ Wi-Fi ไม่ได้: บอร์ดเปิด AP ชื่อ "esp32-switch-setup"
 *     เข้า http://192.168.4.1 แล้วกรอก SSID/รหัส Wi-Fi บ้าน
 *   - หน้าเว็บควบคุม: http://esp32-switch.local/
 *   - HTTP API:  /on  /off  /toggle  /state  (ตอบ JSON)
 *   - กดปุ่ม BOOT ค้าง 10 วินาที = ล้างค่า Wi-Fi
 *   - OTA: ArduinoOTA (ชื่อ esp32-switch)
 */

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Preferences.h>

// ---------------- ตั้งค่า ----------------
static const char *HOSTNAME   = "esp32-switch";
static const char *OTA_PASS   = "changeme";   // เปลี่ยนก่อนใช้งาน

static const int PIN_SWITCH   = 4;   // S1 (S2 = GND)
static const int PIN_RELAY    = 5;   // NPN -> รีเลย์
static const int PIN_LED      = 8;   // LED บนบอร์ด (active low)
static const int PIN_BOOT     = 9;   // ปุ่ม BOOT

// true = สวิตช์กระดก (toggle ทุกครั้งที่เปลี่ยน), false = ปุ่มกดเด้ง
static const bool ROCKER_MODE = true;
static const uint32_t DEBOUNCE_MS = 50;
// ----------------------------------------

Preferences prefs;
WebServer server(80);

bool lightOn = false;
int  swStable = HIGH, swLast = HIGH;
uint32_t swChangedAt = 0;
uint32_t bootPressedAt = 0;
bool apMode = false;

void setLight(bool on) {
  lightOn = on;
  digitalWrite(PIN_RELAY, on ? HIGH : LOW);
  prefs.putBool("on", on);  // จำสถานะหลังไฟดับ
}

// ---------- Web ----------
const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html><head>
<meta name=viewport content="width=device-width,initial-scale=1"><meta charset=utf-8>
<title>ไฟ</title><style>
body{font-family:sans-serif;display:flex;flex-direction:column;align-items:center;justify-content:center;height:100vh;margin:0;background:#111;color:#eee}
button{width:180px;height:180px;border-radius:50%;border:0;font-size:32px;cursor:pointer}
.on{background:#ffd54a;color:#111;box-shadow:0 0 60px #ffd54a}.off{background:#333;color:#aaa}
</style></head><body><button id=b onclick=t()>...</button>
<script>
function r(s){b.className=s.on?'on':'off';b.textContent=s.on?'ON':'OFF'}
function t(){fetch('/toggle').then(x=>x.json()).then(r)}
function p(){fetch('/state').then(x=>x.json()).then(r)}
p();setInterval(p,2000);
</script></body></html>)HTML";

const char SETUP_PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html><head>
<meta name=viewport content="width=device-width,initial-scale=1"><meta charset=utf-8>
<title>ตั้งค่า Wi-Fi</title></head><body style="font-family:sans-serif;padding:20px">
<h2>ตั้งค่า Wi-Fi</h2><form action=/save method=post>
SSID<br><input name=s style="width:100%"><br><br>
รหัสผ่าน<br><input name=p type=password style="width:100%"><br><br>
<button>บันทึก</button></form></body></html>)HTML";

void sendState() {
  server.send(200, "application/json", lightOn ? "{\"on\":true}" : "{\"on\":false}");
}

void setupWeb() {
  if (apMode) {
    server.on("/", [] { server.send_P(200, "text/html", SETUP_PAGE); });
    server.on("/save", HTTP_POST, [] {
      prefs.putString("ssid", server.arg("s"));
      prefs.putString("pass", server.arg("p"));
      server.send(200, "text/html; charset=utf-8", "บันทึกแล้ว กำลังรีสตาร์ท...");
      delay(500);
      ESP.restart();
    });
    server.onNotFound([] {  // captive portal-ish
      server.sendHeader("Location", "/");
      server.send(302);
    });
  } else {
    server.on("/", [] { server.send_P(200, "text/html", PAGE); });
  }
  server.on("/on",     [] { setLight(true);      sendState(); });
  server.on("/off",    [] { setLight(false);     sendState(); });
  server.on("/toggle", [] { setLight(!lightOn);  sendState(); });
  server.on("/state",  [] { sendState(); });
  server.begin();
}

// ---------- Wi-Fi ----------
void setupWifi() {
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  WiFi.setHostname(HOSTNAME);

  if (ssid.length()) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), pass.c_str());
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
      pollSwitch();  // สวิตช์ยังใช้ได้ระหว่างรอ Wi-Fi
      delay(10);
    }
  }
  if (WiFi.status() != WL_CONNECTED) {
    apMode = true;
    WiFi.mode(WIFI_AP);
    WiFi.softAP((String(HOSTNAME) + "-setup").c_str());
  }
  WiFi.setAutoReconnect(true);
  MDNS.begin(HOSTNAME);

  ArduinoOTA.setHostname(HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASS);
  ArduinoOTA.begin();
}

// ---------- สวิตช์ ----------
void pollSwitch() {
  int r = digitalRead(PIN_SWITCH);
  if (r != swLast) { swLast = r; swChangedAt = millis(); }
  if (millis() - swChangedAt >= DEBOUNCE_MS && r != swStable) {
    swStable = r;
    if (ROCKER_MODE) setLight(!lightOn);           // โยกทางไหนก็สลับ
    else if (swStable == LOW) setLight(!lightOn);  // ปุ่มกด: สลับตอนกด
  }
}

void pollBootButton() {
  if (digitalRead(PIN_BOOT) == LOW) {
    if (!bootPressedAt) bootPressedAt = millis();
    if (millis() - bootPressedAt > 10000) {
      prefs.remove("ssid");
      prefs.remove("pass");
      ESP.restart();
    }
  } else {
    bootPressedAt = 0;
  }
}

void updateLed() {
  // AP mode = กะพริบเร็ว, ต่อ Wi-Fi ไม่ได้ = กะพริบช้า, ปกติ = ดับ
  bool led = false;
  if (apMode) led = (millis() / 150) % 2;
  else if (WiFi.status() != WL_CONNECTED) led = (millis() / 1000) % 2;
  digitalWrite(PIN_LED, led ? LOW : HIGH);
}

void setup() {
  pinMode(PIN_RELAY, OUTPUT);
  digitalWrite(PIN_RELAY, LOW);
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_SWITCH, INPUT_PULLUP);
  pinMode(PIN_BOOT, INPUT_PULLUP);

  prefs.begin("sw", false);
  setLight(prefs.getBool("on", false));

  // อ่านตำแหน่งสวิตช์ปัจจุบันเป็นค่าเริ่ม ไม่ให้สลับเองตอนบูต
  swStable = swLast = digitalRead(PIN_SWITCH);

  setupWifi();
  setupWeb();
}

void loop() {
  pollSwitch();
  pollBootButton();
  server.handleClient();
  ArduinoOTA.handle();
  updateLed();
  delay(2);
}
