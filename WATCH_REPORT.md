# ESP8266 스마트 시계 프로젝트 보고서

> [!NOTE]
> 본 보고서는 **NodeMCU v2 (ESP8266)** 기반 스마트 시계 펌웨어([main.cpp](file:///c:/Users/yism8/OneDrive/문서/PlatformIO/Projects/watch/src/main.cpp))와 서버리스 웹 대시보드([index.html](file:///c:/Users/yism8/OneDrive/문서/PlatformIO/Projects/watch/web/public/index.html))의 현재 구현 상태와 개발 과정에서 해결한 주요 이슈를 정리한 문서입니다.

---

## 1. 프로젝트 개요

16x2 I2C LCD를 통해 **현재 날짜·시각, 실내 온습도(커스텀 아이콘), 월계역 1호선 실시간 열차 도착 정보**를 표시하고, 별도 백엔드 서버 없이 **MQTT over WSS**를 통해 PC·스마트폰 웹 브라우저에서 원격 제어할 수 있는 IoT 스마트 시계입니다.

```mermaid
flowchart LR
    ESP["ESP8266 (NodeMCU v2)"] -- "I2C (D2/D1)" --> LCD["16x2 LCD (0x27)"]
    ESP -- "D5" --> DHT["DHT11 온습도 센서"]
    ESP -- "D6" --> BUZ["능동 부저"]
    ESP -- "HTTP GET (25초)" --> SEOUL["서울시 열린데이터 광장 API"]
    ESP -- "NTP / HTTP Date" --> TIME["표준 시각 (KST UTC+9)"]
    ESP <-- "MQTT (TCP 1883)" --> BROKER["broker.emqx.io"]
    WEB["웹 대시보드 (index.html)"] <-- "MQTT over WSS (8084)" --> BROKER
    PC["PlatformIO IDE / PC"] -. "USB (COM7) 또는 OTA" .-> ESP
```

---

## 2. 하드웨어 구성 및 핀 배치

| 부품 | 규격 / 주소 | 연결 핀 (NodeMCU v2) | 비고 |
|---|---|---|---|
| MCU 보드 | ESP8266 (`nodemcuv2`) | USB (`COM7`, 115200 bps) | 80MHz, 80KB RAM, 4MB Flash |
| 캐릭터 LCD | 16x2 I2C (`0x27`) | `SDA = D2`, `SCL = D1` | 커스텀 아이콘 2종(온도계·물방울) 내장 |
| 온습도 센서 | DHT11 | `DATA = D5` (GPIO14) | 3초 주기 측정 |
| 부저 | 능동 부저 (Active) | `D6` (GPIO12) | 부팅 자가 테스트, 정각·다중 알람, 열차 접근 알림 |

---

## 3. 개발 환경 및 사용 라이브러리

[platformio.ini](file:///c:/Users/yism8/OneDrive/문서/PlatformIO/Projects/watch/platformio.ini) 기준 플랫폼 및 의존성 구성입니다.

- **Platform / Framework**: `espressif8266` / `arduino` (`upload_port = COM7`)
- **라이브러리 (`lib_deps`)**:
  - `marcoschwartz/LiquidCrystal_I2C @ ^1.1.4` — I2C LCD 제어 및 커스텀 문자
  - `adafruit/DHT sensor library @ ^1.4.6` & `Adafruit Unified Sensor @ ^1.1.9` — DHT11 온습도 읽기
  - `arduino-libraries/NTPClient @ ^3.2.1` — 네트워크 시각 동기화 지원
  - `bblanchon/ArduinoJson @ ^6.21.5` — 서울시 지하철 API 및 MQTT JSON 직렬화/역직렬화
  - `knolleary/PubSubClient @ ^2.8` — MQTT 브로커 통신 (버퍼 크기 `1280` bytes 설정)
  - `tzapu/WiFiManager @ ^2.0.17` — Wi-Fi 미연결 시 AP 설정 포털(`ESP8266-Watch-Setup`) 제공
  - `ArduinoOTA` (코어 내장) — 무선 펌웨어 업데이트(`esp8266-watch.local`)

---

## 4. 주요 구현 기능

### 4.1 네트워크 연결 · 다중 Wi-Fi 저장 · 무선 업데이트(OTA)
- **다중 Wi-Fi 자동 연결**: EEPROM에 최대 3개의 Wi-Fi(SSID/비밀번호)를 저장할 수 있습니다. 부팅 시 마지막 연결 Wi-Fi → EEPROM 저장 목록 순으로 연결을 시도하며, 모두 실패하면 `ESP8266-Watch-Setup` AP 모드를 열어 LCD에 `WiFi Setup Mode` / `AP:Watch-Setup`을 안내합니다.
- **웹 원격 Wi-Fi 관리**: 웹 대시보드에서 새 Wi-Fi를 입력해 `연결 및 저장`하거나 `저장만` 할 수 있고, 저장된 목록에서 원클릭 전환·삭제 및 `연결 취소`(AP 모드 전환)가 가능합니다.
- **OTA 무선 업데이트**: `esp8266-watch.local` 호스트명으로 USB 없이 펌웨어 업데이트가 가능하며, 업데이트 중에는 LCD에 `OTA Updating...`과 진행률(`%`)을 표시하고 부저 핀(`D6`)을 `LOW`로 유지합니다.

### 4.2 시계 · 온습도 디스플레이
- **이중 시각 동기화**: `pool.ntp.org`, `time.google.com`, `time.cloudflare.com`으로 KST(`UTC+9`) NTP 동기화를 수행하며, 10초 내 실패 시 `neverssl.com` / `google.com` HTTP `Date` 헤더 폴백을 지원합니다.
- **LCD 출력 포맷**:
  - 1행: `YYYY-MM-DD HH:MM` (예: `2026-12-09 13:54`, 16자)
  - 2행: `lcd.createChar`로 정의한 **온도계 아이콘**과 **물방울 아이콘**을 적용해 온도(`°C`)와 습도(`%`)를 표시합니다.

### 4.3 월계역 1호선 실시간 도착 정보
- **데이터 조회**: `swopenAPI.seoul.go.kr`의 `realtimeStationArrival/0/10/월계` 엔드포인트를 25초 주기로 호출합니다. (API 키는 [subway_config.h](file:///c:/Users/yism8/OneDrive/문서/PlatformIO/Projects/watch/include/subway_config.h)에 분리)
- **정확도 보정**:
  - 각 열차 데이터의 생성 시각(`recptnDt`)을 현재 KST 시각과 비교해 **3분(180초) 이내의 최신 실시간 데이터만 우선 채택**해 오래된 유령 데이터를 걸러냅니다.
  - `[N]번째 전역`, `전역 도착/출발`, 현재 역 `도착/진입`을 정확히 구분해 `N stops away`, `1 stop (prev)`, `1 stop (dep)`, `Arriving` 등으로 표시합니다.
  - `Dongducheon`, `Cheongnyangni`처럼 16자를 넘는 행선지는 `lcdScrollLine()`을 통해 부드럽게 스크롤해 글자 잘림을 방지합니다.

### 4.4 출퇴근 자동 방면 전환 & 외출 열차 접근 알림
- **시간대별 자동 방면 전환**: 웹에서 설정한 요일(`평일(월~금)` / `매일`)과 시간대(`HH:MM ~ HH:MM`)에 진입하면 자동으로 지하철 모드 및 지정 방면(상행/하행)으로 전환하고, 종료 시 이전 모드로 복원합니다.
- **열차 접근 출발 알림**: 열차가 설정 기준(`1전역 이내` / `2전역 이내` / `3전역 이내`)에 도달하면 짧은 부저 3회(`120ms` × 3)로 알림을 울리며, 열차 번호(`btrainNo`)와 3분(`180초`) 쿨다운으로 동일 열차 중복 울림을 방지합니다.

### 4.5 스마트폰 스타일 다중 알람 & 부저 자가 테스트
- **다중 알람 (최대 5개)**: 웹 대시보드에서 알람 시각과 반복(`매일` / `한 번`)을 추가하고, 개별 토글 스위치로 활성화·비활성화하거나 삭제할 수 있습니다. (`한 번` 알람은 울린 뒤 자동 비활성화)
- **매시 정각 알림 & 부저 테스트**: 매시 `0분 0초` 정각 알림(1회)을 지원하며, 부팅 직후 `100ms` 자가 테스트 및 웹에서 3종 부저 테스트(`1회` / `알람음 3회` / `1초 연속음`)를 실행할 수 있습니다.

### 4.6 서버리스 웹 대시보드 ([index.html](file:///c:/Users/yism8/OneDrive/문서/PlatformIO/Projects/watch/web/public/index.html))
- 별도 Node.js나 백엔드 서버 없이 HTML 파일 하나로 `wss://broker.emqx.io:8084/mqtt`에 직접 연결합니다.
- 기기 ID(`lsm1234`)와 9자리 PIN(`123456789`) 인증 후 실시간 상태(시각, 온도, 습도, 연결된 Wi-Fi/IP) 확인 및 모든 설정을 원격 제어할 수 있으며, 다크/라이트 테마 전환을 지원합니다.

---

## 5. EEPROM 메모리 맵 (`EEPROM_SIZE = 512`)

| 시작 주소 | 매직 넘버 | 구조체 | 저장 내용 |
|---|---|---|---|
| `0` | `0x57415443` | `AppSettings` | 정각 알림 사용 여부, 레거시 단일 알람 설정 |
| `16` | `0x57445443` | `DisplaySettings` | LCD 표시 모드 (`0`: 시계, `1`: 지하철, `2`: 5초 순환), 선택 방면 |
| `32` | `0x57414C32` | `AlarmListSettings` | 다중 알람 목록 (최대 5개: 사용 여부, 활성, 시, 분, 반복) |
| `64` | `0x57434D31` | `CommuteSettings` | 자동 방면 전환 스케줄(시간·요일·방면), 열차 접근 알림 기준 |
| `96` | `0x57574631` | `WifiListSettings` | 저장된 Wi-Fi 목록 (최대 3개: SSID, 비밀번호) |

---

## 6. 주요 트러블슈팅 및 해결 내역

| 문제 | 원인 | 해결 방법 |
|---|---|---|
| 웹 대시보드 `Failed to fetch` | 백엔드 서버 없이 로컬 HTML로 실행 | Cloudflare Worker 의존성을 제거하고 MQTT.js(WSS) 직접 통신으로 전환 |
| 지하철 `[N]번째 전역`이 전부 `~1 stop`으로 표시됨 | `extractNumberBefore()`가 `번째` 앞의 `]` 문자를 숫자가 아닌 것으로 처리 | `]`와 공백을 건너뛰도록 파싱 로직 수정 및 `전역` 체크를 `도착`보다 우선 처리 |
| 월계역 도착 정보가 실제와 다르게 표시됨 | 서울시 API 응답 상단에 `recptnDt`가 10~15분 지난 유령 열차 포함 및 `0/5` 조회 제한 | 조회 개수를 `/0/10/`으로 늘리고 `recptnDt` 기준 180초 이내 최신 열차 우선 필터 적용 |
| `Dongducheon` 등 긴 역 이름 끝 글자 잘림 | 모드 2(`HH:MM ` + 역명)에서 16자를 초과함 | 16자 초과 시에만 좌우로 흐르는 `lcdScrollLine()` 구현 |
| 같은 날 새 알람 저장 후 안 울림 | 당일 울림 방지 변수(`g_lastAlarmYear/Day`)가 저장 시 초기화되지 않음 | 알람 추가·활성화 시 해당 슬롯의 당일 울림 기록 리셋 |
| `WiFiManager` 적용 후 부팅 시 오프라인 | 기존 `WiFi.persistent(false)` 설정으로 플래시에 저장된 Wi-Fi 없음 | `WiFi.persistent(true)` 전환 및 EEPROM 저장 Wi-Fi 목록(`이이이.` 기본 포함) 우선 연결 구현 |

---

## 7. 최종 빌드 및 리소스 현황

- **최종 업로드 상태**: `[SUCCESS]` (`COM7`, 38.48초, `Hash of data verified`)
- **메모리 사용량**:
  - **RAM**: `47.6%` (`38,984 / 81,920 bytes`)
  - **Flash**: `42.1%` (`440,236 / 1,044,464 bytes`)
