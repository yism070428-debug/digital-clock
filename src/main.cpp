/*
 * ESP8266 Watch — 기능 1번
 * ─────────────────────────────────────────────
 * [핀]
 *   LCD I2C (0x27, 16x2) : SDA=D2, SCL=D1
 *   DHT11                 : DATA=D5
 *   부저 (active)         : D6
 *
 * [동작]
 *   - Wi-Fi 연결 → SNTP(time.google.com 등, KST=UTC+9) 시각 동기화
 *   - LCD 1행: HH:MM:SS
 *   - LCD 2행: T:xx.xC  H: xx%
 *   - 매시 정각(0분 0초)에 부저 1회 (중복 방지)
 *   - 웹: 같은 Wi-Fi에서 보드 IP로 접속해 상태/알림/부저를 제어
 *   - 사용자 알람: 매일 또는 1회, EEPROM에 설정 저장
 *   - Blynk Cloud: 원격 상태 확인 및 알림/부저 제어
 *   - 2번 기능: 25초 주기로 지하철 도착 정보를 조회하고 화면 전환
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <ArduinoOTA.h>
#include <WiFiManager.h>
#include <EEPROM.h>
#include <ArduinoJson.h>
#include <time.h>
#include <sys/time.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <PubSubClient.h>
#include "subway_config.h"

// ── MQTT 클라우드 중계 설정 ─────────────────
const char* MQTT_BROKER    = "broker.emqx.io";
const uint16_t MQTT_PORT   = 1883;
const char* MQTT_DEVICE_ID = "lsm1234";
const char* MQTT_PIN       = "123456789";

const char* TOPIC_STATUS   = "esp8266-watch/lsm1234/status";
const char* TOPIC_LWT      = "esp8266-watch/lsm1234/lwt";
const char* TOPIC_CONTROL  = "esp8266-watch/lsm1234/control";
const char* TOPIC_ACK      = "esp8266-watch/lsm1234/ack";

// ── Wi-Fi ───────────────────────────────────
const char* WIFI_SSID     = "이이이.";
const char* WIFI_PASSWORD = "00000000";

// ── 핀 ──────────────────────────────────────
#define DHT_PIN    D5    // GPIO14
#define BUZZER_PIN D6    // GPIO12
#define DHT_TYPE   DHT11
#define SETTINGS_MAGIC 0x57415443UL
#define DISPLAY_SETTINGS_MAGIC 0x57445443UL
#define ALARM_LIST_MAGIC 0x57414C32UL
#define COMMUTE_SETTINGS_MAGIC 0x57434D31UL
#define WIFI_LIST_MAGIC 0x57574631UL
#define EEPROM_SIZE 512
#define DISPLAY_SETTINGS_ADDRESS 16
#define ALARM_LIST_ADDRESS 32
#define COMMUTE_SETTINGS_ADDRESS 64
#define WIFI_LIST_ADDRESS 96
#define MAX_ALARMS 5
#define MAX_SAVED_WIFI 3
#define TRAIN_ALERT_COOLDOWN_MS 180000UL
#define SUBWAY_POLL_INTERVAL_MS 25000UL
#define SCREEN_SWITCH_INTERVAL_MS 5000UL

enum AlarmMode : uint8_t {
  ALARM_DAILY = 0,
  ALARM_ONCE = 1
};

enum DisplayMode : uint8_t {
  DISPLAY_CLOCK = 0,
  DISPLAY_SUBWAY = 1,
  DISPLAY_AUTO = 2
};

struct AppSettings {
  uint32_t magic;
  uint8_t hourlyEnabled;
  uint8_t alarmEnabled;
  uint8_t alarmHour;
  uint8_t alarmMinute;
  uint8_t alarmMode;
};

struct DisplaySettings {
  uint32_t magic;
  uint8_t mode;
  uint8_t subwayDirection;
};

struct AlarmEntry {
  uint8_t used;
  uint8_t enabled;
  uint8_t hour;
  uint8_t minute;
  uint8_t mode;
};

struct AlarmListSettings {
  uint32_t magic;
  AlarmEntry items[MAX_ALARMS];
};

struct CommuteSettings {
  uint32_t magic;
  uint8_t autoSwitchEnabled;
  uint8_t startHour;
  uint8_t startMinute;
  uint8_t endHour;
  uint8_t endMinute;
  uint8_t weekdaysOnly;
  uint8_t targetDirection;
  uint8_t trainAlertEnabled;
  uint8_t alertThreshold;
};

struct WifiEntry {
  uint8_t used;
  char ssid[33];
  char password[65];
};

struct WifiListSettings {
  uint32_t magic;
  WifiEntry items[MAX_SAVED_WIFI];
};

// ── LCD: SDA=D2(GPIO4), SCL=D1(GPIO5) ───────
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ── DHT11 ────────────────────────────────────
DHT dht(DHT_PIN, DHT_TYPE);
ESP8266WebServer server(80);

// ── 상태 ─────────────────────────────────────
float         g_temp    = 0.0f;
float         g_humi    = 0.0f;
int           g_lastHour = -1;        // 정각 중복 방지
unsigned long g_lastDHT  = 0;
unsigned long g_lastWifiAttempt = 0;
unsigned long g_ntpStart = 0;
unsigned long g_lastNtpAttempt = 0;
bool          g_wifiConnected = false;
bool          g_ntpStarted = false;
bool          g_ntpFailureLogged = false;
bool          g_timeSynced = false;
bool          g_webStarted = false;
bool          g_otaStarted = false;
bool          g_eepromReady = false;
bool          g_mqttConfigured = false;
unsigned long g_lastMqttAttempt = 0;
unsigned long g_lastMqttPublish = 0;
WiFiClient    g_mqttWifiClient;
PubSubClient  g_mqttClient(g_mqttWifiClient);
unsigned long g_lastSubwayPoll = 0;
unsigned long g_lastScreenSwitch = 0;
bool          g_subwayPollStarted = false;
bool          g_showSubwayScreen = false;
uint8_t       g_displayMode = DISPLAY_AUTO;
uint8_t       g_subwayDirection = 0;
char          g_subwayLine1[17] = "Subway: Waiting";
char          g_subwayLine2[17] = "No live data";
char          g_subwayDestination[17] = "Waiting";
AppSettings   g_settings;
AlarmListSettings g_alarmList;
CommuteSettings g_commute;
WifiListSettings g_wifiList;
uint8_t       g_wifiRetryIndex = 0;
bool          g_autoSwitchActive = false;
uint8_t       g_preAutoDisplayMode = DISPLAY_AUTO;
uint8_t       g_preAutoDirection = 0;
char          g_lastAlertTrainNo[16] = "";
uint8_t       g_lastAlertDirection = 255;
unsigned long g_lastAlertAt = 0;
int           g_lastAlarmYear = -1;
int           g_lastAlarmDay = -1;
int           g_lastAlarmSlotYear[MAX_ALARMS] = {-1, -1, -1, -1, -1};
int           g_lastAlarmSlotDay[MAX_ALARMS] = {-1, -1, -1, -1, -1};

const char WEB_PAGE[] PROGMEM = R"HTML(
<!doctype html>
<html lang="ko">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP8266 Watch</title>
<style>
body{font-family:system-ui,sans-serif;background:#101827;color:#eef3ff;margin:0;padding:24px}
main{max-width:560px;margin:auto}h1{margin-top:0}.card{background:#1b2739;border-radius:16px;padding:20px;margin:14px 0}
.time{font-size:2.6rem;font-weight:700}.stats{display:flex;gap:24px}.stat{font-size:1.2rem}
label{display:block;margin:14px 0}input,select,button{font:inherit;padding:10px;border-radius:8px;border:1px solid #60708a}
button{background:#4b8cff;color:white;border:0;cursor:pointer;margin:8px 8px 0 0}
.hint,#message{color:#aab8cf}
</style>
</head>
<body><main>
<h1>ESP8266 Watch</h1>
<section class="card">
<div id="clock" class="time">--:--:--</div>
<div class="stats"><div class="stat">온도 <b id="temp">--</b> °C</div><div class="stat">습도 <b id="humidity">--</b> %</div></div>
</section>
<section class="card">
<h2>알림 설정</h2>
<label><input id="hourly" type="checkbox"> 매시 정각 알림</label>
<label><input id="alarmEnabled" type="checkbox"> 사용자 알람 사용</label>
<label>알람 시각 <input id="alarmTime" type="time" value="07:00"></label>
<label>반복
<select id="alarmMode"><option value="daily">매일</option><option value="once">한 번만</option></select>
</label>
<button id="save">설정 저장</button><button id="test">부저 시험</button>
<p id="message" class="hint">설정은 보드에 저장됩니다.</p>
</section>
</main>
<script>
let initialized=false;
const $=id=>document.getElementById(id);
function message(text){$("message").textContent=text;}
async function refresh(){
  try{
    const r=await fetch("/api/status"); if(!r.ok) throw new Error();
    const d=await r.json();
    $("clock").textContent=d.time;
    $("temp").textContent=d.temperature;
    $("humidity").textContent=d.humidity;
    if(!initialized){
      $("hourly").checked=d.hourlyEnabled;
      $("alarmEnabled").checked=d.alarmEnabled;
      $("alarmTime").value=d.alarmTime;
      $("alarmMode").value=d.alarmMode;
      initialized=true;
    }
  }catch(e){message("보드 연결을 확인해 주세요.");}
}
async function save(){
  const [hour,minute]=$("alarmTime").value.split(":");
  const body=new URLSearchParams({
    hourly:$("hourly").checked?"1":"0",
    alarmEnabled:$("alarmEnabled").checked?"1":"0",
    hour,minute,mode:$("alarmMode").value
  });
  try{
    const r=await fetch("/api/settings",{method:"POST",body});
    if(!r.ok) throw new Error();
    initialized=false; await refresh(); message("설정을 저장했습니다.");
  }catch(e){message("저장 실패: 보드 연결 또는 저장 공간을 확인해 주세요.");}
}
$("save").addEventListener("click",save);
$("test").addEventListener("click",async()=>{
  try{const r=await fetch("/api/test",{method:"POST"});if(!r.ok)throw new Error();message("부저를 울렸습니다.");}
  catch(e){message("부저 시험에 실패했습니다.");}
});
refresh();setInterval(refresh,2000);
</script>
</body></html>
)HTML";

// ─────────────────────────────────────────────
// 헬퍼
// ─────────────────────────────────────────────
void beep(int onMs = 200) {
  digitalWrite(BUZZER_PIN, HIGH);
  delay(onMs);
  digitalWrite(BUZZER_PIN, LOW);
}

// 16자 왼쪽 정렬로 LCD 한 행 출력
void lcdLine(uint8_t row, const char* text) {
  char buf[17];
  size_t output = 0;
  for (size_t input = 0; text[input] != '\0' && output < 16; ++input) {
    unsigned char ch = static_cast<unsigned char>(text[input]);
    if (ch >= 32 && ch <= 126) {
      buf[output++] = static_cast<char>(ch);
    }
  }
  while (output < 16) {
    buf[output++] = ' ';
  }
  buf[16] = '\0';
  lcd.setCursor(0, row);
  lcd.print(buf);
}

void lcdScrollLine(uint8_t row, const char* text) {
  size_t len = strlen(text);
  if (len <= 16) {
    lcdLine(row, text);
    return;
  }
  size_t maxOffset = len - 16;
  // 1초 대기 -> 400ms마다 1칸 이동 -> 끝에서 1초 대기 반복
  unsigned long stepMs = 400UL;
  unsigned long holdSteps = 3;
  unsigned long cycle = holdSteps + maxOffset + holdSteps;
  unsigned long tick = (millis() / stepMs) % cycle;
  size_t offset = 0;
  if (tick < holdSteps) {
    offset = 0;
  } else if (tick < holdSteps + maxOffset) {
    offset = tick - holdSteps;
  } else {
    offset = maxOffset;
  }
  lcdLine(row, text + offset);
}

uint8_t ICON_THERMO[8] = {
  0b00100,
  0b01010,
  0b01010,
  0b01110,
  0b01110,
  0b11111,
  0b11111,
  0b01110
};

uint8_t ICON_DROP[8] = {
  0b00100,
  0b00100,
  0b01010,
  0b01010,
  0b10001,
  0b10001,
  0b10001,
  0b01110
};

void lcdDhtLine(float temp, float humi) {
  char tempBuf[8];
  char humiBuf[7];
  snprintf(tempBuf, sizeof(tempBuf), "%4.1fC", temp);
  snprintf(humiBuf, sizeof(humiBuf), "%3.0f%%", humi);

  lcd.setCursor(0, 1);
  int col = 0;
  lcd.write(static_cast<uint8_t>(0));
  col += 1;
  col += lcd.print(":");
  col += lcd.print(tempBuf);
  col += lcd.print("  ");
  lcd.write(static_cast<uint8_t>(1));
  col += 1;
  col += lcd.print(":");
  col += lcd.print(humiBuf);
  while (col < 16) {
    lcd.print(" ");
    col += 1;
  }
}

void setSubwayUnavailable(const char* reason) {
  snprintf(g_subwayLine1, sizeof(g_subwayLine1), "No subway data");
  snprintf(g_subwayLine2, sizeof(g_subwayLine2), "%s", reason);
  snprintf(g_subwayDestination, sizeof(g_subwayDestination), "No data");
}

String encodeUrlComponent(const char* value) {
  static const char hex[] = "0123456789ABCDEF";
  String encoded;
  while (*value) {
    unsigned char ch = static_cast<unsigned char>(*value++);
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
        ch == '.' || ch == '~') {
      encoded += static_cast<char>(ch);
    } else {
      encoded += '%';
      encoded += hex[ch >> 4];
      encoded += hex[ch & 0x0F];
    }
  }
  return encoded;
}

const char* mapSubwayLine(const char* subwayId) {
  struct LineMapping {
    const char* id;
    const char* label;
  };
  static const LineMapping lines[] = {
      {"1001", "L1"}, {"1002", "L2"}, {"1003", "L3"},
      {"1004", "L4"}, {"1005", "L5"}, {"1006", "L6"},
      {"1007", "L7"}, {"1008", "L8"}, {"1009", "L9"},
      {"1063", "GJ"}, {"1065", "AP"}, {"1067", "GC"},
      {"1075", "SB"}, {"1092", "UI"}, {"1093", "SL"},
      {"1032", "GG"}};
  for (const LineMapping& line : lines) {
    if (strcmp(subwayId, line.id) == 0) {
      return line.label;
    }
  }
  return "L?";
}

const char* mapDirection(const char* direction) {
  if (strstr(direction, "상행") || strstr(direction, "내선")) {
    return "Up-Line";
  }
  if (strstr(direction, "하행") || strstr(direction, "외선")) {
    return "Down-Line";
  }
  return "Up-Line";
}

bool matchesSelectedDirection(const char* direction) {
  if (g_subwayDirection == 0) {
    return strstr(direction, "상행") != nullptr ||
           strstr(direction, "내선") != nullptr;
  }
  return strstr(direction, "하행") != nullptr ||
         strstr(direction, "외선") != nullptr;
}

const char* mapDestination(const char* destination) {
  struct StationMapping {
    const char* korean;
    const char* english;
  };
  static const StationMapping stations[] = {
      {"의정부", "Uijeongbu"}, {"소요산", "Soyosan"},
      {"연천", "Yeoncheon"}, {"동두천", "Dongducheon"},
      {"양주", "Yangju"}, {"광운대", "Kwangwoon"},
      {"청량리", "Cheongnyangni"}, {"서울역", "Seoul Stn"},
      {"인천", "Incheon"}, {"구로", "Guro"},
      {"신창", "Sinchang"}, {"천안", "Cheonan"},
      {"수원", "Suwon"}, {"병점", "Byeongjeom"},
      {"서동탄", "Seodongtan"}, {"부평", "Bupyeong"},
      {"부천", "Bucheon"}, {"온수", "Onsu"},
      {"시청", "City Hall"}, {"동묘앞", "Dongmyo"},
      {"종로3가", "Jongno 3-ga"}, {"오이도", "Oido"},
      {"왕십리", "Wangsimni"}, {"죽전", "Jukjeon"},
      {"고색", "Gosaek"}, {"용산", "Yongsan"},
      {"창동", "Changdong"}, {"영등포", "Yeongdeungpo"},
      {"광명", "Gwangmyeong"}};
  for (const StationMapping& station : stations) {
    if (strcmp(destination, station.korean) == 0) {
      return station.english;
    }
  }
  return nullptr;
}

void copyAscii(const char* source, char* destination, size_t capacity) {
  size_t output = 0;
  for (size_t input = 0; source[input] != '\0' && output + 1 < capacity; ++input) {
    unsigned char ch = static_cast<unsigned char>(source[input]);
    if (ch >= 32 && ch <= 126) {
      destination[output++] = static_cast<char>(ch);
    }
  }
  destination[output] = '\0';
}

int extractNumberBefore(const char* text, const char* suffix) {
  const char* pos = strstr(text, suffix);
  if (!pos || pos == text) {
    return -1;
  }
  const char* p = pos - 1;
  while (p > text && (*p == ' ' || *p == ']')) {
    --p;
  }
  if (*p < '0' || *p > '9') {
    return -1;
  }
  while (p > text && *(p - 1) >= '0' && *(p - 1) <= '9') {
    --p;
  }
  return atoi(p);
}

int getTrainStopsAway(long seconds, const char* message) {
  int stops = extractNumberBefore(message, "\xEB\xB2\x88\xEC\xA7\xB8");
  if (stops > 0) {
    return stops;
  }
  if (strstr(message, "\xEC\xA0\x84\xEC\x97\xAD")) {
    return 1;
  }
  if (strstr(message, "\xEB\x8F\x84\xEC\xB0\xA9") || strstr(message, "\xEC\xA7\x84\xEC\x9E\x85")) {
    return 0;
  }
  if (seconds > 0) {
    return static_cast<int>((seconds + 119L) / 120L);
  }
  return -1;
}

void maybeTriggerTrainAlert(const char* trainNo, long seconds, const char* message) {
  if (!g_commute.trainAlertEnabled) {
    return;
  }
  int stopsAway = getTrainStopsAway(seconds, message);
  bool withinStops = (stopsAway >= 0 && stopsAway <= g_commute.alertThreshold);
  bool withinSeconds = (seconds > 0 && seconds <= static_cast<long>(g_commute.alertThreshold) * 120L);
  if (!withinStops && !withinSeconds) {
    return;
  }

  unsigned long nowMs = millis();
  bool sameTrain = (trainNo && trainNo[0] != '\0' &&
                    g_lastAlertDirection == g_subwayDirection &&
                    strcmp(g_lastAlertTrainNo, trainNo) == 0);
  if (sameTrain) {
    return;
  }
  if (g_lastAlertAt != 0 && (nowMs - g_lastAlertAt) < TRAIN_ALERT_COOLDOWN_MS) {
    return;
  }

  g_lastAlertAt = nowMs;
  g_lastAlertDirection = g_subwayDirection;
  if (trainNo && trainNo[0] != '\0') {
    snprintf(g_lastAlertTrainNo, sizeof(g_lastAlertTrainNo), "%s", trainNo);
  } else {
    g_lastAlertTrainNo[0] = '\0';
  }
  Serial.printf("[SubwayAlert] 열차 접근 알림! train=%s stops=%d sec=%ld\n",
                g_lastAlertTrainNo, stopsAway, seconds);
  beep(120); delay(90); beep(120); delay(90); beep(120);
}

void formatSubwayEta(long seconds, const char* message, char* out, size_t outSize) {
  // 1순위: "[N]번째 전역" → N stops away
  int stops = extractNumberBefore(message, "\xEB\xB2\x88\xEC\xA7\xB8");
  if (stops > 0) {
    snprintf(out, outSize, stops == 1 ? "1 stop away" : "%d stops away", stops);
    return;
  }

  // 2순위: "전역 도착/진입/출발" ("도착"보다 먼저 확인해야 이전 역 도착을 현재 역 도착으로 오인하지 않음)
  if (strstr(message, "\xEC\xA0\x84\xEC\x97\xAD")) {
    if (strstr(message, "\xEC\xB6\x9C\xEB\xB0\x9C")) {
      snprintf(out, outSize, "1 stop (dep)");
    } else {
      snprintf(out, outSize, "1 stop (prev)");
    }
    return;
  }

  // 3순위: 현재 역 "도착" / "진입"
  if (strstr(message, "\xEB\x8F\x84\xEC\xB0\xA9") || strstr(message, "\xEC\xA7\x84\xEC\x9E\x85")) {
    snprintf(out, outSize, "Arriving");
    return;
  }

  // 4순위: "막차"
  if (strstr(message, "\xEB\xA7\x89\xEC\xB0\xA8")) {
    snprintf(out, outSize, "Last train");
    return;
  }

  // 5순위: "출발"
  if (strstr(message, "\xEC\xB6\x9C\xEB\xB0\x9C")) {
    snprintf(out, outSize, "Departed");
    return;
  }

  // 최후 fallback: 초 기반 (부정확할 수 있음)
  if (seconds >= 60) {
    snprintf(out, outSize, "%ldm%02lds", seconds / 60, seconds % 60);
    return;
  }
  if (seconds > 0) {
    snprintf(out, outSize, "%lds", seconds);
    return;
  }

  snprintf(out, outSize, "En route");
}

long getRecptnAgeSeconds(const char* recptnDt) {
  if (!g_timeSynced || !recptnDt || recptnDt[0] == '\0') {
    return -1;
  }
  int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
  if (sscanf(recptnDt, "%d-%d-%d %d:%d:%d", &y, &m, &d, &hh, &mm, &ss) != 6) {
    return -1;
  }
  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);
  long nowSecOfDay = lt.tm_hour * 3600L + lt.tm_min * 60L + lt.tm_sec;
  long recSecOfDay = hh * 3600L + mm * 60L + ss;
  if (y == lt.tm_year + 1900 && m == lt.tm_mon + 1 && d == lt.tm_mday) {
    long diff = nowSecOfDay - recSecOfDay;
    return diff >= 0 ? diff : 0;
  }
  // 자정 전후(어제 23:5x -> 오늘 00:0x) 보정
  long diff = 86400L + nowSecOfDay - recSecOfDay;
  if (diff >= 0 && diff <= 3600L) {
    return diff;
  }
  return 9999L;
}

void updateSubwayArrival() {
  if (strcmp(SEOUL_SUBWAY_API_KEY, "PASTE_SEOUL_OPEN_DATA_API_KEY") == 0 ||
      SEOUL_SUBWAY_API_KEY[0] == '\0') {
    snprintf(g_subwayLine1, sizeof(g_subwayLine1), "API key missing");
    snprintf(g_subwayLine2, sizeof(g_subwayLine2), "Set local config");
    snprintf(g_subwayDestination, sizeof(g_subwayDestination), "No data");
    Serial.println("[Subway] API key missing in include/subway_config.h");
    return;
  }

  String url = "http://swopenAPI.seoul.go.kr/api/subway/";
  url += encodeUrlComponent(SEOUL_SUBWAY_API_KEY);
  url += "/json/realtimeStationArrival/0/10/";
  url += encodeUrlComponent(SEOUL_SUBWAY_STATION_NAME);

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(2500);
  if (!http.begin(client, url)) {
    setSubwayUnavailable("Request failed");
    Serial.println("[Subway] HTTP begin failed");
    return;
  }

  int httpCode = http.GET();
  if (httpCode != HTTP_CODE_OK) {
    Serial.printf("[Subway] HTTP error: %d\n", httpCode);
    http.end();
    setSubwayUnavailable("Retry in 25s");
    return;
  }

  String response = http.getString();
  http.end();

  StaticJsonDocument<2048> filter;
  for (uint8_t i = 0; i < 10; ++i) {
    filter["realtimeArrivalList"][i]["subwayId"] = true;
    filter["realtimeArrivalList"][i]["updnLine"] = true;
    filter["realtimeArrivalList"][i]["bstatnNm"] = true;
    filter["realtimeArrivalList"][i]["arvlMsg2"] = true;
    filter["realtimeArrivalList"][i]["barvlDt"] = true;
    filter["realtimeArrivalList"][i]["recptnDt"] = true;
    filter["realtimeArrivalList"][i]["btrainNo"] = true;
  }

  DynamicJsonDocument document(4096);
  DeserializationError error =
      deserializeJson(document, response, DeserializationOption::Filter(filter));
  if (error) {
    Serial.printf("[Subway] JSON parse failed: %s\n", error.c_str());
    setSubwayUnavailable("Invalid response");
    return;
  }

  JsonArray arrivals = document["realtimeArrivalList"].as<JsonArray>();
  if (arrivals.isNull() || arrivals.size() == 0) {
    Serial.println("[Subway] No arrival records");
    setSubwayUnavailable("No train data");
    return;
  }

  JsonObject train;
  JsonObject freshestFallback;
  long bestFallbackAge = 100000L;
  for (JsonObject candidate : arrivals) {
    const char* candidateDirection = candidate["updnLine"] | "";
    if (!matchesSelectedDirection(candidateDirection)) {
      continue;
    }
    const char* recptnDt = candidate["recptnDt"] | "";
    long age = getRecptnAgeSeconds(recptnDt);
    // 3분(180초) 이내의 최신 실시간 데이터만 우선 채택 (오래된 유령 열차 제외)
    if (age < 0 || age <= 180L) {
      train = candidate;
      break;
    }
    if (age < bestFallbackAge) {
      bestFallbackAge = age;
      freshestFallback = candidate;
    }
  }
  if (train.isNull()) {
    train = freshestFallback;
  }
  if (train.isNull()) {
    Serial.println("[Subway] 선택한 방향의 열차 정보 없음");
    setSubwayUnavailable(g_subwayDirection == 0 ? "No up train" : "No down train");
    return;
  }

  const char* subwayId = train["subwayId"] | "";
  const char* direction = train["updnLine"] | "";
  const char* destination = train["bstatnNm"] | "";
  const char* arrivalMessage = train["arvlMsg2"] | "";
  const char* trainNo = train["btrainNo"] | "";
  const char* englishDestination = mapDestination(destination);
  char safeDestination[17];
  if (englishDestination) {
    copyAscii(englishDestination, safeDestination, sizeof(safeDestination));
  } else {
    copyAscii(destination, safeDestination, sizeof(safeDestination));
    if (safeDestination[0] == '\0') {
      copyAscii(mapDirection(direction), safeDestination, sizeof(safeDestination));
    }
  }

  snprintf(g_subwayLine1, sizeof(g_subwayLine1), "%s>%.13s",
           mapSubwayLine(subwayId), safeDestination);
  snprintf(g_subwayDestination, sizeof(g_subwayDestination), "%s",
           safeDestination);

  long seconds = 0;
  JsonVariant eta = train["barvlDt"];
  if (eta.is<const char*>()) {
    seconds = strtol(eta.as<const char*>(), nullptr, 10);
  } else if (eta.is<long>()) {
    seconds = eta.as<long>();
  }
  formatSubwayEta(seconds, arrivalMessage, g_subwayLine2, sizeof(g_subwayLine2));
  maybeTriggerTrainAlert(trainNo, seconds, arrivalMessage);

  Serial.printf("[Subway] Updated: %s | %s\n",
                g_subwayLine1, g_subwayLine2);
}

bool validSettings(const AppSettings& settings) {
  return settings.magic == SETTINGS_MAGIC &&
         settings.hourlyEnabled <= 1 &&
         settings.alarmEnabled <= 1 &&
         settings.alarmHour <= 23 &&
         settings.alarmMinute <= 59 &&
         settings.alarmMode <= ALARM_ONCE;
}

bool persistSettings(const AppSettings& settings) {
  if (!g_eepromReady) {
    return false;
  }
  AppSettings toSave = settings;
  toSave.magic = SETTINGS_MAGIC;
  EEPROM.put(0, toSave);
  if (!EEPROM.commit()) {
    return false;
  }
  g_settings = toSave;
  return true;
}

bool persistDisplaySettings(uint8_t mode, uint8_t subwayDirection) {
  if (!g_eepromReady || mode > DISPLAY_AUTO || subwayDirection > 1) {
    return false;
  }
  DisplaySettings updated = {DISPLAY_SETTINGS_MAGIC, mode, subwayDirection};
  EEPROM.put(DISPLAY_SETTINGS_ADDRESS, updated);
  if (!EEPROM.commit()) {
    return false;
  }
  g_displayMode = updated.mode;
  g_subwayDirection = updated.subwayDirection;
  return true;
}

void loadDisplaySettings() {
  DisplaySettings stored;
  EEPROM.get(DISPLAY_SETTINGS_ADDRESS, stored);
  if (stored.magic == DISPLAY_SETTINGS_MAGIC &&
      stored.mode <= DISPLAY_AUTO && stored.subwayDirection <= 1) {
    g_displayMode = stored.mode;
    g_subwayDirection = stored.subwayDirection;
    return;
  }
  if (!persistDisplaySettings(DISPLAY_AUTO, 0)) {
    Serial.println("[Display] 기본 설정 저장 실패");
  }
}

bool validAlarmList(const AlarmListSettings& list) {
  if (list.magic != ALARM_LIST_MAGIC) {
    return false;
  }
  for (uint8_t i = 0; i < MAX_ALARMS; ++i) {
    const AlarmEntry& item = list.items[i];
    if (item.used > 1 || item.enabled > 1 ||
        item.hour > 23 || item.minute > 59 ||
        item.mode > ALARM_ONCE) {
      return false;
    }
  }
  return true;
}

bool persistAlarmList(const AlarmListSettings& list) {
  if (!g_eepromReady) {
    return false;
  }
  AlarmListSettings toSave = list;
  toSave.magic = ALARM_LIST_MAGIC;
  EEPROM.put(ALARM_LIST_ADDRESS, toSave);
  if (!EEPROM.commit()) {
    return false;
  }
  g_alarmList = toSave;
  return true;
}

void loadAlarmList() {
  AlarmListSettings stored;
  EEPROM.get(ALARM_LIST_ADDRESS, stored);
  if (validAlarmList(stored)) {
    g_alarmList = stored;
    return;
  }
  AlarmListSettings initial = {};
  initial.magic = ALARM_LIST_MAGIC;
  if (g_settings.alarmEnabled) {
    initial.items[0] = {1, g_settings.alarmEnabled, g_settings.alarmHour,
                        g_settings.alarmMinute, g_settings.alarmMode};
  }
  if (!persistAlarmList(initial)) {
    Serial.println("[AlarmList] 기본 알람 목록 저장 실패");
  }
}

bool validCommuteSettings(const CommuteSettings& c) {
  return c.magic == COMMUTE_SETTINGS_MAGIC &&
         c.autoSwitchEnabled <= 1 &&
         c.startHour <= 23 && c.startMinute <= 59 &&
         c.endHour <= 23 && c.endMinute <= 59 &&
         c.weekdaysOnly <= 1 &&
         c.targetDirection <= 1 &&
         c.trainAlertEnabled <= 1 &&
         c.alertThreshold >= 1 && c.alertThreshold <= 3;
}

bool persistCommuteSettings(const CommuteSettings& c) {
  if (!g_eepromReady || !validCommuteSettings(c)) {
    return false;
  }
  CommuteSettings toSave = c;
  toSave.magic = COMMUTE_SETTINGS_MAGIC;
  EEPROM.put(COMMUTE_SETTINGS_ADDRESS, toSave);
  if (!EEPROM.commit()) {
    return false;
  }
  g_commute = toSave;
  return true;
}

void loadCommuteSettings() {
  CommuteSettings stored;
  EEPROM.get(COMMUTE_SETTINGS_ADDRESS, stored);
  if (validCommuteSettings(stored)) {
    g_commute = stored;
    return;
  }
  CommuteSettings defaults = {COMMUTE_SETTINGS_MAGIC, 0, 8, 0, 9, 0, 1, 1, 0, 1};
  g_commute = defaults;
  if (!persistCommuteSettings(defaults)) {
    Serial.println("[Commute] 기본 출퇴근 설정 저장 실패");
  }
}

bool validWifiList(const WifiListSettings& list) {
  if (list.magic != WIFI_LIST_MAGIC) {
    return false;
  }
  for (uint8_t i = 0; i < MAX_SAVED_WIFI; ++i) {
    if (list.items[i].used > 1) {
      return false;
    }
  }
  return true;
}

bool persistWifiList(const WifiListSettings& list) {
  if (!g_eepromReady) {
    return false;
  }
  WifiListSettings toSave = list;
  toSave.magic = WIFI_LIST_MAGIC;
  EEPROM.put(WIFI_LIST_ADDRESS, toSave);
  if (!EEPROM.commit()) {
    return false;
  }
  g_wifiList = toSave;
  return true;
}

void loadWifiList() {
  WifiListSettings stored;
  EEPROM.get(WIFI_LIST_ADDRESS, stored);
  if (validWifiList(stored)) {
    g_wifiList = stored;
    return;
  }
  WifiListSettings initial = {};
  initial.magic = WIFI_LIST_MAGIC;
  if (WIFI_SSID[0] != '\0') {
    initial.items[0].used = 1;
    snprintf(initial.items[0].ssid, sizeof(initial.items[0].ssid), "%s", WIFI_SSID);
    snprintf(initial.items[0].password, sizeof(initial.items[0].password), "%s", WIFI_PASSWORD);
  }
  if (!persistWifiList(initial)) {
    Serial.println("[WiFiList] 기본 Wi-Fi 목록 저장 실패");
  }
}

bool saveWifiCredential(const char* ssid, const char* password) {
  if (!ssid || ssid[0] == '\0') {
    return false;
  }
  WifiListSettings updated = g_wifiList;
  for (uint8_t i = 0; i < MAX_SAVED_WIFI; ++i) {
    if (updated.items[i].used && strcmp(updated.items[i].ssid, ssid) == 0) {
      snprintf(updated.items[i].password, sizeof(updated.items[i].password), "%s", password ? password : "");
      return persistWifiList(updated);
    }
  }
  for (uint8_t i = 0; i < MAX_SAVED_WIFI; ++i) {
    if (!updated.items[i].used) {
      updated.items[i].used = 1;
      snprintf(updated.items[i].ssid, sizeof(updated.items[i].ssid), "%s", ssid);
      snprintf(updated.items[i].password, sizeof(updated.items[i].password), "%s", password ? password : "");
      return persistWifiList(updated);
    }
  }
  // 가득 찼으면 가장 오래된 항목(마지막) 밀어내고 0번에 저장
  for (int i = MAX_SAVED_WIFI - 1; i > 0; --i) {
    updated.items[i] = updated.items[i - 1];
  }
  updated.items[0].used = 1;
  snprintf(updated.items[0].ssid, sizeof(updated.items[0].ssid), "%s", ssid);
  snprintf(updated.items[0].password, sizeof(updated.items[0].password), "%s", password ? password : "");
  return persistWifiList(updated);
}

bool deleteWifiCredential(int index) {
  if (index < 0 || index >= MAX_SAVED_WIFI || !g_wifiList.items[index].used) {
    return false;
  }
  WifiListSettings updated = g_wifiList;
  for (int i = index; i < MAX_SAVED_WIFI - 1; ++i) {
    updated.items[i] = updated.items[i + 1];
  }
  memset(&updated.items[MAX_SAVED_WIFI - 1], 0, sizeof(WifiEntry));
  return persistWifiList(updated);
}

void loadSettings() {
  EEPROM.begin(EEPROM_SIZE);
  g_eepromReady = true;
  EEPROM.get(0, g_settings);
  if (!validSettings(g_settings)) {
    AppSettings defaults = {SETTINGS_MAGIC, 1, 0, 7, 0, ALARM_DAILY};
    g_settings = defaults;
    if (!persistSettings(defaults)) {
      Serial.println("[Settings] 기본값 저장 실패");
    }
  }
  loadDisplaySettings();
  loadAlarmList();
  loadCommuteSettings();
  loadWifiList();
}

bool parseNumberArg(const String& value, int minValue, int maxValue, int& result) {
  char* end = nullptr;
  long parsed = strtol(value.c_str(), &end, 10);
  if (end == value.c_str() || *end != '\0' ||
      parsed < minValue || parsed > maxValue) {
    return false;
  }
  result = static_cast<int>(parsed);
  return true;
}

void sendStatus() {
  time_t now = time(nullptr);
  char timeText[20] = "NTP syncing...";
  if (now >= 1700000000) {
    struct tm localTime;
    localtime_r(&now, &localTime);
    snprintf(timeText, sizeof(timeText), "%02d:%02d:%02d",
             localTime.tm_hour, localTime.tm_min, localTime.tm_sec);
  } else if (g_ntpFailureLogged) {
    snprintf(timeText, sizeof(timeText), "Unavailable");
  }

  char response[320];
  snprintf(response, sizeof(response),
           "{\"time\":\"%s\",\"temperature\":%.1f,\"humidity\":%.0f,"
           "\"hourlyEnabled\":%s,\"alarmEnabled\":%s,"
           "\"alarmHour\":%u,\"alarmMinute\":%u,\"alarmTime\":\"%02u:%02u\","
           "\"alarmMode\":\"%s\",\"displayMode\":%u,"
           "\"subwayDirection\":%u}",
           timeText, g_temp, g_humi,
           g_settings.hourlyEnabled ? "true" : "false",
           g_settings.alarmEnabled ? "true" : "false",
           g_settings.alarmHour, g_settings.alarmMinute,
           g_settings.alarmHour, g_settings.alarmMinute,
           g_settings.alarmMode == ALARM_ONCE ? "once" : "daily",
           g_displayMode, g_subwayDirection);
  server.send(200, "application/json; charset=utf-8", response);
}

void startWebServer() {
  if (g_webStarted) {
    return;
  }

  server.on("/", HTTP_GET, []() {
    server.send_P(200, PSTR("text/html; charset=utf-8"), WEB_PAGE);
  });
  server.on("/api/status", HTTP_GET, sendStatus);
  server.on("/api/settings", HTTP_POST, []() {
    int hour, minute;
    String hourly = server.arg("hourly");
    String alarmEnabled = server.arg("alarmEnabled");
    String mode = server.arg("mode");
    if ((hourly != "0" && hourly != "1") ||
        (alarmEnabled != "0" && alarmEnabled != "1") ||
        !parseNumberArg(server.arg("hour"), 0, 23, hour) ||
        !parseNumberArg(server.arg("minute"), 0, 59, minute) ||
        (mode != "daily" && mode != "once")) {
      server.send(400, "application/json", "{\"error\":\"invalid settings\"}");
      return;
    }

    AppSettings updated = g_settings;
    updated.hourlyEnabled = hourly == "1";
    updated.alarmEnabled = alarmEnabled == "1";
    updated.alarmHour = static_cast<uint8_t>(hour);
    updated.alarmMinute = static_cast<uint8_t>(minute);
    updated.alarmMode = mode == "once" ? ALARM_ONCE : ALARM_DAILY;
    if (!persistSettings(updated)) {
      Serial.println("[Settings] EEPROM 저장 실패");
      server.send(500, "application/json", "{\"error\":\"save failed\"}");
      return;
    }
    g_lastAlarmYear = -1;
    g_lastAlarmDay = -1;
    server.send(200, "application/json", "{\"ok\":true}");
  });
  server.on("/api/test", HTTP_POST, []() {
    beep(200);
    server.send(200, "application/json", "{\"ok\":true}");
  });
  server.onNotFound([]() {
    server.send(404, "text/plain; charset=utf-8", "Not found");
  });
  server.begin();
  g_webStarted = true;
  Serial.printf("[Web] http://%s/\n", WiFi.localIP().toString().c_str());
}

void publishMqttStatus() {
  if (!g_mqttClient.connected()) {
    return;
  }

  time_t now = time(nullptr);
  char timeText[20] = "NTP syncing...";
  if (now >= 1700000000) {
    struct tm localTime;
    localtime_r(&now, &localTime);
    snprintf(timeText, sizeof(timeText), "%02d:%02d:%02d",
             localTime.tm_hour, localTime.tm_min, localTime.tm_sec);
  } else if (g_ntpFailureLogged) {
    snprintf(timeText, sizeof(timeText), "Unavailable");
  }

  StaticJsonDocument<1280> doc;
  doc["online"] = true;
  doc["time"] = timeText;
  doc["temperature"] = serialized(String(g_temp, 1));
  doc["humidity"] = serialized(String(g_humi, 0));
  doc["hourlyEnabled"] = (g_settings.hourlyEnabled != 0);
  doc["alarmEnabled"] = (g_settings.alarmEnabled != 0);
  doc["alarmHour"] = g_settings.alarmHour;
  doc["alarmMinute"] = g_settings.alarmMinute;
  doc["alarmMode"] = (g_settings.alarmMode == ALARM_ONCE) ? "once" : "daily";
  doc["displayMode"] = g_displayMode;
  doc["subwayDirection"] = g_subwayDirection;
  doc["subwayLine1"] = g_subwayLine1;
  doc["subwayLine2"] = g_subwayLine2;
  doc["autoSwitchEnabled"] = (g_commute.autoSwitchEnabled != 0);
  char autoStartBuf[6], autoEndBuf[6];
  snprintf(autoStartBuf, sizeof(autoStartBuf), "%02u:%02u", g_commute.startHour, g_commute.startMinute);
  snprintf(autoEndBuf, sizeof(autoEndBuf), "%02u:%02u", g_commute.endHour, g_commute.endMinute);
  doc["autoStart"] = autoStartBuf;
  doc["autoEnd"] = autoEndBuf;
  doc["weekdaysOnly"] = (g_commute.weekdaysOnly != 0);
  doc["autoDirection"] = g_commute.targetDirection;
  doc["autoActive"] = g_autoSwitchActive;
  doc["trainAlertEnabled"] = (g_commute.trainAlertEnabled != 0);
  doc["alertThreshold"] = g_commute.alertThreshold;
  doc["wifiConnected"] = (WiFi.status() == WL_CONNECTED);
  doc["wifiSsid"] = WiFi.SSID();
  doc["ip"] = WiFi.localIP().toString();
  doc["otaHost"] = "esp8266-watch.local";

  JsonArray alarms = doc.createNestedArray("alarms");
  for (uint8_t i = 0; i < MAX_ALARMS; ++i) {
    if (!g_alarmList.items[i].used) {
      continue;
    }
    JsonObject item = alarms.createNestedObject();
    item["id"] = i;
    item["enabled"] = (g_alarmList.items[i].enabled != 0);
    item["hour"] = g_alarmList.items[i].hour;
    item["minute"] = g_alarmList.items[i].minute;
    item["mode"] = (g_alarmList.items[i].mode == ALARM_ONCE) ? "once" : "daily";
  }

  JsonArray savedWifi = doc.createNestedArray("savedWifi");
  for (uint8_t i = 0; i < MAX_SAVED_WIFI; ++i) {
    if (g_wifiList.items[i].used && g_wifiList.items[i].ssid[0] != '\0') {
      savedWifi.add(g_wifiList.items[i].ssid);
    }
  }

  char payload[1280];
  size_t len = serializeJson(doc, payload, sizeof(payload));
  if (len > 0) {
    g_mqttClient.publish(TOPIC_STATUS, payload, true);
  }
}

void publishMqttAck(bool ok, const char* action, const char* errorMsg = nullptr) {
  if (!g_mqttClient.connected()) {
    return;
  }
  StaticJsonDocument<192> doc;
  doc["ok"] = ok;
  if (action != nullptr) {
    doc["action"] = action;
  }
  if (errorMsg != nullptr) {
    doc["error"] = errorMsg;
  }
  char payload[192];
  serializeJson(doc, payload, sizeof(payload));
  g_mqttClient.publish(TOPIC_ACK, payload, false);
}

void setupOta();
void configureMqtt();

void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  if (strcmp(topic, TOPIC_CONTROL) != 0) {
    return;
  }

  StaticJsonDocument<256> doc;
  DeserializationError err = deserializeJson(doc, payload, length);
  if (err) {
    Serial.printf("[MQTT] JSON 파싱 오류: %s\n", err.c_str());
    publishMqttAck(false, nullptr, "잘못된 요청 형식입니다.");
    return;
  }

  const char* pin = doc["pin"] | "";
  const char* action = doc["action"] | "";
  Serial.printf("[MQTT] 명령 수신: %s\n", action);
  if (strcmp(pin, MQTT_PIN) != 0) {
    Serial.println("[MQTT] PIN 인증 실패");
    publishMqttAck(false, action, "PIN 또는 기기 ID가 올바르지 않습니다.");
    return;
  }

  if (strcmp(action, "auth") == 0) {
    publishMqttAck(true, "auth");
    publishMqttStatus();
    return;
  }

  if (strcmp(action, "buzzer") == 0) {
    const char* mode = doc["mode"] | "short";
    if (strcmp(mode, "alarm") == 0) {
      beep(250); delay(150); beep(250); delay(150); beep(400);
    } else if (strcmp(mode, "long") == 0) {
      beep(1000);
    } else {
      beep(200);
    }
    publishMqttAck(true, "buzzer");
    return;
  }

  if (strcmp(action, "hourly") == 0) {
    if (!doc["enabled"].is<bool>()) {
      publishMqttAck(false, "hourly", "잘못된 정각 알림 값입니다.");
      return;
    }
    AppSettings updated = g_settings;
    updated.hourlyEnabled = doc["enabled"].as<bool>() ? 1 : 0;
    if (persistSettings(updated)) {
      publishMqttStatus();
      publishMqttAck(true, "hourly");
    } else {
      publishMqttAck(false, "hourly", "설정 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "alarm") == 0) {
    if (!doc["enabled"].is<bool>() || !doc["time"].is<const char*>() || !doc["repeat"].is<const char*>()) {
      publishMqttAck(false, "alarm", "알람 설정 값이 올바르지 않습니다.");
      return;
    }
    const char* timeStr = doc["time"];
    const char* repeatStr = doc["repeat"];
    int hour = -1, minute = -1;
    if (sscanf(timeStr, "%d:%d", &hour, &minute) != 2 || hour < 0 || hour > 23 || minute < 0 || minute > 59) {
      publishMqttAck(false, "alarm", "알람 시각 범위가 올바르지 않습니다.");
      return;
    }
    AppSettings updated = g_settings;
    updated.alarmEnabled = doc["enabled"].as<bool>() ? 1 : 0;
    updated.alarmHour = static_cast<uint8_t>(hour);
    updated.alarmMinute = static_cast<uint8_t>(minute);
    updated.alarmMode = (strcmp(repeatStr, "once") == 0) ? ALARM_ONCE : ALARM_DAILY;
    if (persistSettings(updated)) {
      g_lastAlarmYear = -1;
      g_lastAlarmDay = -1;
      publishMqttStatus();
      publishMqttAck(true, "alarm");
    } else {
      publishMqttAck(false, "alarm", "알람 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "alarm-add") == 0) {
    if (!doc["time"].is<const char*>() || !doc["repeat"].is<const char*>()) {
      publishMqttAck(false, "alarm-add", "알람 시간 값이 올바르지 않습니다.");
      return;
    }
    int hour = -1, minute = -1;
    if (sscanf(doc["time"], "%d:%d", &hour, &minute) != 2 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59) {
      publishMqttAck(false, "alarm-add", "알람 시각 범위가 올바르지 않습니다.");
      return;
    }
    int freeSlot = -1;
    for (uint8_t i = 0; i < MAX_ALARMS; ++i) {
      if (!g_alarmList.items[i].used) {
        freeSlot = i;
        break;
      }
    }
    if (freeSlot < 0) {
      publishMqttAck(false, "alarm-add", "알람은 최대 5개까지 추가할 수 있습니다.");
      return;
    }
    AlarmListSettings updated = g_alarmList;
    updated.items[freeSlot].used = 1;
    updated.items[freeSlot].enabled = 1;
    updated.items[freeSlot].hour = static_cast<uint8_t>(hour);
    updated.items[freeSlot].minute = static_cast<uint8_t>(minute);
    updated.items[freeSlot].mode =
        (strcmp(doc["repeat"], "once") == 0) ? ALARM_ONCE : ALARM_DAILY;
    if (persistAlarmList(updated)) {
      g_lastAlarmSlotYear[freeSlot] = -1;
      g_lastAlarmSlotDay[freeSlot] = -1;
      publishMqttStatus();
      publishMqttAck(true, "alarm-add");
    } else {
      publishMqttAck(false, "alarm-add", "알람 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "alarm-toggle") == 0) {
    int idx = doc["index"] | -1;
    if (idx < 0 || idx >= MAX_ALARMS || !g_alarmList.items[idx].used ||
        !doc["enabled"].is<bool>()) {
      publishMqttAck(false, "alarm-toggle", "잘못된 알람 항목입니다.");
      return;
    }
    AlarmListSettings updated = g_alarmList;
    updated.items[idx].enabled = doc["enabled"].as<bool>() ? 1 : 0;
    if (persistAlarmList(updated)) {
      if (updated.items[idx].enabled) {
        g_lastAlarmSlotYear[idx] = -1;
        g_lastAlarmSlotDay[idx] = -1;
      }
      publishMqttStatus();
      publishMqttAck(true, "alarm-toggle");
    } else {
      publishMqttAck(false, "alarm-toggle", "알람 상태 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "alarm-delete") == 0) {
    int idx = doc["index"] | -1;
    if (idx < 0 || idx >= MAX_ALARMS || !g_alarmList.items[idx].used) {
      publishMqttAck(false, "alarm-delete", "잘못된 알람 항목입니다.");
      return;
    }
    AlarmListSettings updated = g_alarmList;
    for (int i = idx; i < MAX_ALARMS - 1; ++i) {
      updated.items[i] = updated.items[i + 1];
      g_lastAlarmSlotYear[i] = g_lastAlarmSlotYear[i + 1];
      g_lastAlarmSlotDay[i] = g_lastAlarmSlotDay[i + 1];
    }
    updated.items[MAX_ALARMS - 1] = {0, 0, 0, 0, 0};
    g_lastAlarmSlotYear[MAX_ALARMS - 1] = -1;
    g_lastAlarmSlotDay[MAX_ALARMS - 1] = -1;
    if (persistAlarmList(updated)) {
      publishMqttStatus();
      publishMqttAck(true, "alarm-delete");
    } else {
      publishMqttAck(false, "alarm-delete", "알람 삭제 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "display-mode") == 0) {
    int value = doc["value"] | -1;
    if (value < DISPLAY_CLOCK || value > DISPLAY_AUTO) {
      publishMqttAck(false, "display-mode", "잘못된 LCD 표시 모드입니다.");
      return;
    }
    if (persistDisplaySettings(static_cast<uint8_t>(value), g_subwayDirection)) {
      publishMqttStatus();
      publishMqttAck(true, "display-mode");
    } else {
      publishMqttAck(false, "display-mode", "LCD 모드 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "subway-direction") == 0) {
    int value = doc["value"] | -1;
    if (value < 0 || value > 1) {
      publishMqttAck(false, "subway-direction", "잘못된 지하철 방면 값입니다.");
      return;
    }
    if (persistDisplaySettings(g_displayMode, static_cast<uint8_t>(value))) {
      g_subwayPollStarted = false;
      publishMqttStatus();
      publishMqttAck(true, "subway-direction");
    } else {
      publishMqttAck(false, "subway-direction", "지하철 방면 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "commute-auto") == 0) {
    if (!doc["enabled"].is<bool>() || !doc["start"].is<const char*>() ||
        !doc["end"].is<const char*>() || !doc["weekdaysOnly"].is<bool>()) {
      publishMqttAck(false, "commute-auto", "자동 전환 설정 값이 올바르지 않습니다.");
      return;
    }
    int sh = -1, sm = -1, eh = -1, em = -1;
    int dir = doc["direction"] | -1;
    if (sscanf(doc["start"], "%d:%d", &sh, &sm) != 2 ||
        sscanf(doc["end"], "%d:%d", &eh, &em) != 2 ||
        sh < 0 || sh > 23 || sm < 0 || sm > 59 ||
        eh < 0 || eh > 23 || em < 0 || em > 59 ||
        dir < 0 || dir > 1) {
      publishMqttAck(false, "commute-auto", "시간 또는 방면 값이 올바르지 않습니다.");
      return;
    }
    CommuteSettings updated = g_commute;
    updated.autoSwitchEnabled = doc["enabled"].as<bool>() ? 1 : 0;
    updated.startHour = static_cast<uint8_t>(sh);
    updated.startMinute = static_cast<uint8_t>(sm);
    updated.endHour = static_cast<uint8_t>(eh);
    updated.endMinute = static_cast<uint8_t>(em);
    updated.weekdaysOnly = doc["weekdaysOnly"].as<bool>() ? 1 : 0;
    updated.targetDirection = static_cast<uint8_t>(dir);
    if (persistCommuteSettings(updated)) {
      if (!updated.autoSwitchEnabled && g_autoSwitchActive) {
        g_autoSwitchActive = false;
        g_displayMode = g_preAutoDisplayMode;
        if (g_subwayDirection != g_preAutoDirection) {
          g_subwayDirection = g_preAutoDirection;
          g_subwayPollStarted = false;
        }
      }
      publishMqttStatus();
      publishMqttAck(true, "commute-auto");
    } else {
      publishMqttAck(false, "commute-auto", "자동 전환 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "train-alert") == 0) {
    if (!doc["enabled"].is<bool>()) {
      publishMqttAck(false, "train-alert", "열차 알림 설정 값이 올바르지 않습니다.");
      return;
    }
    int threshold = doc["threshold"] | static_cast<int>(g_commute.alertThreshold);
    if (threshold < 1 || threshold > 3) {
      publishMqttAck(false, "train-alert", "알림 기준 값이 올바르지 않습니다.");
      return;
    }
    CommuteSettings updated = g_commute;
    updated.trainAlertEnabled = doc["enabled"].as<bool>() ? 1 : 0;
    updated.alertThreshold = static_cast<uint8_t>(threshold);
    if (persistCommuteSettings(updated)) {
      g_lastAlertAt = 0;
      g_lastAlertTrainNo[0] = '\0';
      publishMqttStatus();
      publishMqttAck(true, "train-alert");
    } else {
      publishMqttAck(false, "train-alert", "열차 알림 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "wifi-connect") == 0) {
    const char* ssid = doc["ssid"] | "";
    const char* password = doc["password"] | "";
    if (ssid[0] == '\0') {
      publishMqttAck(false, "wifi-connect", "와이파이 이름(SSID)을 입력하세요.");
      return;
    }
    saveWifiCredential(ssid, password);
    publishMqttStatus();
    publishMqttAck(true, "wifi-connect");
    delay(150);
    lcdLine(0, "WiFi Connecting");
    lcdLine(1, ssid);
    WiFi.persistent(true);
    WiFi.disconnect(false);
    delay(100);
    WiFi.begin(ssid, password);
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 12000UL) {
      delay(250);
    }
    if (WiFi.status() == WL_CONNECTED) {
      g_wifiConnected = true;
      startWebServer();
      setupOta();
      configureMqtt();
      publishMqttStatus();
      lcdLine(0, "WiFi OK!");
      lcdLine(1, WiFi.localIP().toString().c_str());
      delay(1000);
    } else {
      lcdLine(0, "WiFi Failed");
      lcdLine(1, "Check SSID/PW");
      g_lastWifiAttempt = millis();
    }
    return;
  }

  if (strcmp(action, "wifi-save") == 0) {
    const char* ssid = doc["ssid"] | "";
    const char* password = doc["password"] | "";
    if (ssid[0] == '\0') {
      publishMqttAck(false, "wifi-save", "와이파이 이름(SSID)을 입력하세요.");
      return;
    }
    if (saveWifiCredential(ssid, password)) {
      publishMqttStatus();
      publishMqttAck(true, "wifi-save");
    } else {
      publishMqttAck(false, "wifi-save", "Wi-Fi 저장에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "wifi-use") == 0) {
    int idx = doc["index"] | -1;
    if (idx < 0 || idx >= MAX_SAVED_WIFI || !g_wifiList.items[idx].used) {
      publishMqttAck(false, "wifi-use", "저장된 Wi-Fi 항목이 올바르지 않습니다.");
      return;
    }
    const char* ssid = g_wifiList.items[idx].ssid;
    const char* password = g_wifiList.items[idx].password;
    publishMqttAck(true, "wifi-use");
    delay(150);
    lcdLine(0, "WiFi Switching");
    lcdLine(1, ssid);
    WiFi.persistent(true);
    WiFi.disconnect(false);
    delay(100);
    WiFi.begin(ssid, password);
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 12000UL) {
      delay(250);
    }
    if (WiFi.status() == WL_CONNECTED) {
      g_wifiConnected = true;
      startWebServer();
      setupOta();
      configureMqtt();
      publishMqttStatus();
      lcdLine(0, "WiFi OK!");
      lcdLine(1, WiFi.localIP().toString().c_str());
      delay(1000);
    } else {
      lcdLine(0, "WiFi Failed");
      lcdLine(1, ssid);
      g_lastWifiAttempt = millis();
    }
    return;
  }

  if (strcmp(action, "wifi-delete") == 0) {
    int idx = doc["index"] | -1;
    if (deleteWifiCredential(idx)) {
      publishMqttStatus();
      publishMqttAck(true, "wifi-delete");
    } else {
      publishMqttAck(false, "wifi-delete", "Wi-Fi 삭제에 실패했습니다.");
    }
    return;
  }

  if (strcmp(action, "wifi-disconnect") == 0 || strcmp(action, "wifi-reset") == 0) {
    publishMqttAck(true, action);
    delay(200);
    lcdLine(0, "WiFi Cancelled");
    lcdLine(1, "AP:Watch-Setup");
    WiFi.disconnect(true);
    delay(300);
    WiFiManager wm;
    wm.setConfigPortalTimeout(180);
    wm.startConfigPortal("ESP8266-Watch-Setup");
    if (WiFi.status() == WL_CONNECTED) {
      saveWifiCredential(WiFi.SSID().c_str(), WiFi.psk().c_str());
      g_wifiConnected = true;
      startWebServer();
      setupOta();
      configureMqtt();
      publishMqttStatus();
    }
    return;
  }

  publishMqttAck(false, action, "지원하지 않는 명령입니다.");
}

void configureMqtt() {
  if (g_mqttConfigured) {
    return;
  }
  g_mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  g_mqttClient.setBufferSize(1280);
  g_mqttClient.setCallback(onMqttMessage);
  g_mqttConfigured = true;
  g_lastMqttAttempt = millis() - 10000UL;
}

void runMqtt() {
  if (!g_mqttConfigured || WiFi.status() != WL_CONNECTED) {
    return;
  }

  if (!g_mqttClient.connected()) {
    if (millis() - g_lastMqttAttempt >= 10000UL) {
      g_lastMqttAttempt = millis();
      String clientId = String("esp8266-watch-") + MQTT_DEVICE_ID + "-" + String(ESP.getChipId(), HEX);
      Serial.printf("[MQTT] %s:%u 연결 시도...\n", MQTT_BROKER, MQTT_PORT);
      if (g_mqttClient.connect(clientId.c_str(), TOPIC_LWT, 1, true, "offline")) {
        Serial.println("[MQTT] 연결 완료");
        g_mqttClient.publish(TOPIC_LWT, "online", true);
        g_mqttClient.subscribe(TOPIC_CONTROL);
        publishMqttStatus();
        g_lastMqttPublish = millis();
      } else {
        Serial.printf("[MQTT] 연결 실패 (rc=%d), 10초 후 재시도\n", g_mqttClient.state());
      }
    }
    return;
  }

  g_mqttClient.loop();
  if (millis() - g_lastMqttPublish >= 2000UL) {
    g_lastMqttPublish = millis();
    publishMqttStatus();
  }
}

bool isInAutoSwitchWindow(const struct tm& lt) {
  if (!g_commute.autoSwitchEnabled) {
    return false;
  }
  if (g_commute.weekdaysOnly && (lt.tm_wday == 0 || lt.tm_wday == 6)) {
    return false;
  }
  int nowMin = lt.tm_hour * 60 + lt.tm_min;
  int startMin = g_commute.startHour * 60 + g_commute.startMinute;
  int endMin = g_commute.endHour * 60 + g_commute.endMinute;
  if (startMin == endMin) {
    return false;
  }
  if (startMin < endMin) {
    return nowMin >= startMin && nowMin < endMin;
  }
  return nowMin >= startMin || nowMin < endMin;
}

void updateAutoSwitch(const struct tm& lt) {
  bool shouldBeActive = isInAutoSwitchWindow(lt);
  if (shouldBeActive && !g_autoSwitchActive) {
    g_autoSwitchActive = true;
    g_preAutoDisplayMode = g_displayMode;
    g_preAutoDirection = g_subwayDirection;
    g_displayMode = DISPLAY_SUBWAY;
    if (g_subwayDirection != g_commute.targetDirection) {
      g_subwayDirection = g_commute.targetDirection;
      g_subwayPollStarted = false;
    }
    Serial.printf("[AutoSwitch] 출퇴근 자동 전환 시작 -> 방면=%u\n", g_subwayDirection);
    publishMqttStatus();
  } else if (!shouldBeActive && g_autoSwitchActive) {
    g_autoSwitchActive = false;
    g_displayMode = g_preAutoDisplayMode;
    if (g_subwayDirection != g_preAutoDirection) {
      g_subwayDirection = g_preAutoDirection;
      g_subwayPollStarted = false;
    }
    Serial.println("[AutoSwitch] 출퇴근 자동 전환 종료 -> 이전 설정 복원");
    publishMqttStatus();
  } else if (shouldBeActive && g_subwayDirection != g_commute.targetDirection) {
    g_subwayDirection = g_commute.targetDirection;
    g_subwayPollStarted = false;
  }
}

void checkAlarms(const struct tm& localTime) {
  bool hourlyRing = false;
  bool alarmRing = false;
  if (g_settings.hourlyEnabled &&
      localTime.tm_min == 0 && localTime.tm_sec == 0 &&
      localTime.tm_hour != g_lastHour) {
    g_lastHour = localTime.tm_hour;
    Serial.printf("[부저] %02d시 정각 알림\n", localTime.tm_hour);
    hourlyRing = true;
  }

  bool listChanged = false;
  AlarmListSettings updatedList = g_alarmList;
  for (uint8_t i = 0; i < MAX_ALARMS; ++i) {
    AlarmEntry& item = updatedList.items[i];
    if (!item.used || !item.enabled) {
      continue;
    }
    if (localTime.tm_hour == item.hour &&
        localTime.tm_min == item.minute &&
        (localTime.tm_year != g_lastAlarmSlotYear[i] ||
         localTime.tm_yday != g_lastAlarmSlotDay[i])) {
      g_lastAlarmSlotYear[i] = localTime.tm_year;
      g_lastAlarmSlotDay[i] = localTime.tm_yday;
      Serial.printf("[알람 #%u] %02d:%02d (%s)\n", i + 1,
                    item.hour, item.minute,
                    item.mode == ALARM_ONCE ? "1회" : "매일");
      alarmRing = true;
      if (item.mode == ALARM_ONCE) {
        item.enabled = 0;
        listChanged = true;
      }
    }
  }
  if (listChanged) {
    if (persistAlarmList(updatedList)) {
      publishMqttStatus();
    } else {
      Serial.println("[알람] 1회 알람 자동 해제 저장 실패");
    }
  }

  if (alarmRing) {
    beep(250); delay(150); beep(250); delay(150); beep(400);
  } else if (hourlyRing) {
    beep(300);
  }
}

void startNtpSync() {
  configTime(9 * 3600, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");
  g_ntpStart = millis();
  g_lastNtpAttempt = g_ntpStart;
  g_ntpStarted = true;
  g_ntpFailureLogged = false;
  Serial.println("[NTP] 동기화 시작 (pool.ntp.org / time.google.com / time.cloudflare.com)");
}

int64_t daysFromCivil(int year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yearOfEra = static_cast<unsigned>(year - era * 400);
  const unsigned shiftedMonth = month > 2 ? month - 3 : month + 9;
  const unsigned dayOfYear = (153 * shiftedMonth + 2) / 5 + day - 1;
  const unsigned dayOfEra =
      yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
  return static_cast<int64_t>(era) * 146097 + dayOfEra - 719468;
}

bool parseHttpDate(const String& dateHeader, time_t& utcTime) {
  char weekday[4];
  char monthName[4];
  int day, year, hour, minute, second;
  if (sscanf(dateHeader.c_str(), "%3s, %d %3s %d %d:%d:%d GMT",
             weekday, &day, monthName, &year, &hour, &minute, &second) != 7) {
    return false;
  }

  const char* months[] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  int month = 0;
  for (int i = 0; i < 12; ++i) {
    if (strncmp(monthName, months[i], 3) == 0) {
      month = i + 1;
      break;
    }
  }
  if (month == 0 || day < 1 || day > 31 || year < 2020 ||
      hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
      second < 0 || second > 60) {
    return false;
  }

  int64_t epoch = daysFromCivil(year, month, day) * 86400 +
                  hour * 3600 + minute * 60 + second;
  if (epoch < 1700000000LL) {
    return false;
  }
  utcTime = static_cast<time_t>(epoch);
  return true;
}

bool syncTimeFromHttpDate(const char* host) {
  WiFiClient client;
  client.setTimeout(1000);
  if (!client.connect(host, 80)) {
    Serial.printf("[HTTP Date] %s 연결 실패\n", host);
    return false;
  }

  client.printf("HEAD / HTTP/1.1\r\nHost: %s\r\nConnection: close\r\nUser-Agent: ESP8266Watch\r\n\r\n",
                host);

  unsigned long requestStart = millis();
  while (millis() - requestStart < 5000 &&
         (client.connected() || client.available())) {
    if (!client.available()) {
      delay(1);
      continue;
    }

    String line = client.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) {
      break;
    }
    if (line.length() >= 5 && line.substring(0, 5).equalsIgnoreCase("Date:")) {
      time_t utcTime;
      if (parseHttpDate(line.substring(5), utcTime)) {
        struct timeval tv;
        tv.tv_sec = utcTime;
        tv.tv_usec = 0;
        client.stop();
        if (settimeofday(&tv, nullptr) == 0) {
          Serial.printf("[HTTP Date] %s에서 UTC 시각 설정 완료\n", host);
          g_timeSynced = true;
          return true;
        }
        Serial.println("[HTTP Date] 시스템 시각 설정 실패");
        return false;
      }
      Serial.println("[HTTP Date] Date 헤더 파싱 실패");
      client.stop();
      return false;
    }
  }

  client.stop();
  Serial.printf("[HTTP Date] %s 응답에 Date 헤더 없음/시간 초과\n", host);
  return false;
}

bool syncTimeFromHttpDate() {
  return syncTimeFromHttpDate("neverssl.com") ||
         syncTimeFromHttpDate("google.com");
}

void syncNetworkTime() {
  startNtpSync();
  lcdLine(0, "NTP Syncing...");
  lcdLine(1, "");

  unsigned long waitStart = millis();
  while (time(nullptr) < 1700000000 && millis() - waitStart < 10000) {
    delay(100);
  }

  if (time(nullptr) >= 1700000000) {
    g_timeSynced = true;
    time_t now = time(nullptr);
    struct tm localTime;
    localtime_r(&now, &localTime);
    Serial.printf("[NTP] 동기화 성공: %04d-%02d-%02d %02d:%02d:%02d\n",
                  localTime.tm_year + 1900, localTime.tm_mon + 1,
                  localTime.tm_mday, localTime.tm_hour,
                  localTime.tm_min, localTime.tm_sec);
    return;
  }

  Serial.println("[NTP] 10초 내 동기화되지 않아 HTTP Date로 전환");
  if (!syncTimeFromHttpDate()) {
    Serial.println("[TIME] NTP 및 HTTP Date 동기화 실패");
    g_ntpFailureLogged = true;
  }
}

void wifiStatusMessage(uint8_t status) {
  switch (status) {
    case WL_NO_SSID_AVAIL:
      lcdLine(0, "SSID not found");
      lcdLine(1, "Check 2.4GHz");
      break;
    case WL_CONNECT_FAILED:
      lcdLine(0, "WiFi PW error");
      lcdLine(1, "Check password");
      break;
    case WL_CONNECTION_LOST:
      lcdLine(0, "WiFi lost");
      lcdLine(1, "Retry...");
      break;
    default:
      lcdLine(0, "WiFi retry...");
      lcdLine(1, "Check settings");
      break;
  }
}

void setupOta() {
  if (g_otaStarted) {
    return;
  }
  ArduinoOTA.setHostname("esp8266-watch");
  ArduinoOTA.onStart([]() {
    digitalWrite(BUZZER_PIN, LOW);
    Serial.println("[OTA] 업데이트 시작");
    lcdLine(0, "OTA Updating...");
    lcdLine(1, "0%");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    static unsigned int lastPct = 255;
    digitalWrite(BUZZER_PIN, LOW);
    if (total == 0) {
      return;
    }
    unsigned int pct = (progress * 100U) / total;
    if (pct != lastPct && (pct % 5 == 0 || pct == 100)) {
      lastPct = pct;
      char pctBuf[17];
      snprintf(pctBuf, sizeof(pctBuf), "%u%%", pct);
      lcdLine(1, pctBuf);
    }
  });
  ArduinoOTA.onEnd([]() {
    digitalWrite(BUZZER_PIN, LOW);
    Serial.println("\n[OTA] 업데이트 완료");
    lcdLine(0, "OTA Complete!");
    lcdLine(1, "Rebooting...");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    digitalWrite(BUZZER_PIN, LOW);
    Serial.printf("[OTA] 오류[%u]\n", error);
    lcdLine(0, "OTA Error");
    lcdLine(1, "Retry upload");
  });
  ArduinoOTA.begin();
  g_otaStarted = true;
  Serial.println("[OTA] 준비 완료 (esp8266-watch.local)");
}

// ─────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  Serial.println("\n[Watch] 시작");
  loadSettings();

  // 핀
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  beep(100);  // 부팅 시 부저 정상 작동 자가 테스트 1회

  // DHT
  dht.begin();

  // LCD
  Wire.begin(D2, D1);
  lcd.init();
  lcd.createChar(0, ICON_THERMO);
  lcd.createChar(1, ICON_DROP);
  lcd.backlight();
  lcdLine(0, "ESP8266 Watch");
  lcdLine(1, "Connecting WiFi");

  // ── Wi-Fi 연결 (저장 목록 우선 + WiFiManager) ──
  WiFi.mode(WIFI_STA);
  WiFi.persistent(true);
  WiFi.setAutoReconnect(true);

  bool connected = false;
  if (WiFi.SSID().length() > 0) {
    Serial.printf("[WiFi] 마지막 Wi-Fi 연결 시도: %s\n", WiFi.SSID().c_str());
    WiFi.begin();
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 12000UL) {
      delay(250);
    }
    connected = (WiFi.status() == WL_CONNECTED);
  }

  if (!connected) {
    for (uint8_t i = 0; i < MAX_SAVED_WIFI; ++i) {
      if (!g_wifiList.items[i].used || g_wifiList.items[i].ssid[0] == '\0') {
        continue;
      }
      Serial.printf("[WiFi] 저장된 Wi-Fi #%u 연결 시도: %s\n",
                    i + 1, g_wifiList.items[i].ssid);
      lcdLine(1, g_wifiList.items[i].ssid);
      WiFi.begin(g_wifiList.items[i].ssid, g_wifiList.items[i].password);
      unsigned long start = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - start < 10000UL) {
        delay(250);
      }
      if (WiFi.status() == WL_CONNECTED) {
        connected = true;
        break;
      }
    }
  }

  if (!connected) {
    WiFiManager wm;
    wm.setConnectTimeout(15);
    wm.setConfigPortalTimeout(180);
    wm.setAPCallback([](WiFiManager* myWiFiManager) {
      (void)myWiFiManager;
      Serial.println("[WiFiManager] AP 설정 모드: ESP8266-Watch-Setup");
      lcdLine(0, "WiFi Setup Mode");
      lcdLine(1, "AP:Watch-Setup");
    });

    if (!wm.autoConnect("ESP8266-Watch-Setup")) {
      Serial.println("\n[WiFiManager] 연결 실패 -> 루프에서 재시도");
      wifiStatusMessage(WiFi.status());
      g_lastWifiAttempt = millis();
      return;
    }
    saveWifiCredential(WiFi.SSID().c_str(), WiFi.psk().c_str());
  }

  Serial.printf("\n[WiFi] IP: %s\n", WiFi.localIP().toString().c_str());
  g_wifiConnected = true;
  startWebServer();
  setupOta();
  configureMqtt();
  lcdLine(0, "WiFi OK!");
  lcdLine(1, WiFi.localIP().toString().c_str());
  delay(1200);

  syncNetworkTime();

  beep(150); delay(100); beep(150);  // 연결 완료 신호음 2회
  lcd.clear();
  g_lastScreenSwitch = millis();
}

// ─────────────────────────────────────────────
void loop() {
  if (g_otaStarted && WiFi.status() == WL_CONNECTED) {
    ArduinoOTA.handle();
  }
  if (g_webStarted) {
    server.handleClient();
  }

  if (WiFi.status() != WL_CONNECTED) {
    g_wifiConnected = false;
    if (millis() - g_lastWifiAttempt >= 30000) {
      g_lastWifiAttempt = millis();
      Serial.println("[WiFi] 재접속 시도");
      wifiStatusMessage(WiFi.status());
      bool retried = false;
      for (uint8_t step = 0; step < MAX_SAVED_WIFI; ++step) {
        uint8_t idx = (g_wifiRetryIndex + step) % MAX_SAVED_WIFI;
        if (g_wifiList.items[idx].used && g_wifiList.items[idx].ssid[0] != '\0') {
          g_wifiRetryIndex = (idx + 1) % MAX_SAVED_WIFI;
          Serial.printf("[WiFi] 저장 목록 재시도: %s\n", g_wifiList.items[idx].ssid);
          WiFi.begin(g_wifiList.items[idx].ssid, g_wifiList.items[idx].password);
          retried = true;
          break;
        }
      }
      if (!retried) {
        WiFi.begin();
      }
    }
  } else if (!g_wifiConnected) {
    g_wifiConnected = true;
    Serial.printf("[WiFi] IP: %s\n", WiFi.localIP().toString().c_str());
    startWebServer();
    setupOta();
    configureMqtt();
    syncNetworkTime();
  }
  runMqtt();

  if (WiFi.status() == WL_CONNECTED &&
      (!g_subwayPollStarted ||
       millis() - g_lastSubwayPoll >= SUBWAY_POLL_INTERVAL_MS)) {
    g_subwayPollStarted = true;
    g_lastSubwayPoll = millis();
    updateSubwayArrival();
  }

  time_t now = time(nullptr);
  if (now >= 1700000000) {
    if (!g_timeSynced) {
      struct tm localTime;
      localtime_r(&now, &localTime);
      Serial.printf("[NTP] 동기화 성공: %04d-%02d-%02d %02d:%02d:%02d\n",
                    localTime.tm_year + 1900, localTime.tm_mon + 1,
                    localTime.tm_mday, localTime.tm_hour,
                    localTime.tm_min, localTime.tm_sec);
      g_timeSynced = true;
    }
  } else if (g_ntpStarted) {
    if (!g_ntpFailureLogged && millis() - g_ntpStart >= 120000) {
      Serial.println("[NTP] 동기화 실패: 120초 타임아웃");
      g_ntpFailureLogged = true;
    }
    if (millis() - g_lastNtpAttempt >= 300000) {
      Serial.println("[NTP] 재시도");
      startNtpSync();
    }
  }

  char clockLine[17];
  if (now >= 1700000000) {
    struct tm localTime;
    localtime_r(&now, &localTime);
    int h = localTime.tm_hour;
    int m = localTime.tm_min;
    int s = localTime.tm_sec;

    // ── LCD 1행: 년도-월-일 시:분 (16자) ────────
    snprintf(clockLine, sizeof(clockLine), "%04d-%02d-%02d %02d:%02d",
             localTime.tm_year + 1900, localTime.tm_mon + 1,
             localTime.tm_mday, h, m);
    updateAutoSwitch(localTime);
    checkAlarms(localTime);
  } else {
    snprintf(clockLine, sizeof(clockLine),
             g_ntpFailureLogged ? "NTP unavailable" : "NTP syncing...");
  }

  // ── DHT 읽기 (3초마다) ──────────────────────
  if (millis() - g_lastDHT >= 3000) {
    g_lastDHT = millis();
    float t = dht.readTemperature();
    float hu = dht.readHumidity();
    if (!isnan(t))  g_temp = t;
    if (!isnan(hu)) g_humi = hu;
  }

  if (g_displayMode == DISPLAY_AUTO) {
    if (millis() - g_lastScreenSwitch >= SCREEN_SWITCH_INTERVAL_MS) {
      g_lastScreenSwitch = millis();
      g_showSubwayScreen = !g_showSubwayScreen;
    }
  } else {
    g_showSubwayScreen = g_displayMode == DISPLAY_SUBWAY;
    g_lastScreenSwitch = millis();
  }
  if (g_displayMode == DISPLAY_SUBWAY) {
    char timeAndDestination[40];
    if (now >= 1700000000) {
      struct tm localTime;
      localtime_r(&now, &localTime);
      snprintf(timeAndDestination, sizeof(timeAndDestination), "%02d:%02d %s",
               localTime.tm_hour, localTime.tm_min, g_subwayDestination);
    } else {
      snprintf(timeAndDestination, sizeof(timeAndDestination), "%s %s",
               clockLine, g_subwayDestination);
    }
    lcdScrollLine(0, timeAndDestination);
    lcdLine(1, g_subwayLine2);
  } else if (g_showSubwayScreen) {
    lcdScrollLine(0, g_subwayLine1);
    lcdLine(1, g_subwayLine2);
  } else {
    lcdLine(0, clockLine);
    lcdDhtLine(g_temp, g_humi);
  }

  delay(200);
}
