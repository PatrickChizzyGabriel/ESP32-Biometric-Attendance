/*
  ============================================================================
  DESIGN AND IMPLEMENTATION OF A BIOMETRIC ATTENDANCE SYSTEM
  WITH AN AUTHENTICATION BACKUP
  ----------------------------------------------------------------------------
  Platform : ESP32 (Arduino core, "ESP32 Dev Module")
  Storage  : microSD (offline-first, primary persistent database)
  Auth     : AS608 fingerprint (primary) + Matric No. + 6-digit PIN (backup)
  ============================================================================

  REQUIRED LIBRARIES (Arduino IDE Library Manager):
    - LiquidCrystal_I2C      (Frank de Brabander / Marco Schwartz)
    - RTClib                 (Adafruit)
    - Keypad                 (Mark Stanley & Alexander Brevig)
    - Adafruit Fingerprint Sensor Library   (Adafruit)
    - ArduinoJson (v6 or v7)  (Benoit Blanchon) - used to build/parse Supabase JSON payloads
    Bundled with the ESP32 core (no install needed):
    - Wire.h, SPI.h, WiFi.h, WiFiClientSecure.h, HTTPClient.h, WebServer.h, SD.h

  Board setting: "ESP32 Dev Module"

  ----------------------------------------------------------------------------
  SUPABASE SYNC NOTE:
  This build syncs Students/Courses/Timetable/Sessions/Attendance to a Supabase
  project over Wi-Fi (as a Station, concurrent with the local admin hotspot),
  purely so a separate read-only web dashboard can show live attendance. The
  device is fully offline-first: nothing about local attendance, admin mode,
  or the local web panel depends on Wi-Fi Station / Supabase being reachable.
  Sync runs on its own FreeRTOS task and simply retries later if there's no
  internet - see "SECTION 21: SUPABASE SYNC" below.
  ----------------------------------------------------------------------------
  HARDWARE NOTE - READ BEFORE WIRING:
  GPIO12 is used here as Keypad Column 2. GPIO12 is also an ESP32 boot
  strapping pin (MTDI) that selects flash voltage at power-on/reset. The
  Keypad library only enables its internal pull-up on this pin AFTER
  setup() has run, so normal runtime operation is unaffected. However:
    - Do NOT add any external pull-up/pull-down resistor on this keypad
      column trace.
    - Avoid holding a key in that column down during power-up.
  This pin was kept exactly as specified in the finalized wiring table;
  this note is for the project report / defense and for anyone debugging
  a boot failure.
  ============================================================================

  MATRIC NUMBER FORMAT NOTE:
  The brief contains one example with a 6-digit suffix and another section
  that explicitly defines the fixed format "U____/_______" (4 digits,
  slash, 7 digits) with example U1234/1234567. The explicit, formally
  stated rule (Sections 14 & 21) is authoritative here: format is
  U + 4 digits + '/' + 7 digits = 13 characters total.
  ============================================================================
*/

#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <vector>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <LiquidCrystal_I2C.h>
#include <RTClib.h>
#include <Keypad.h>
#include <Adafruit_Fingerprint.h>

// ============================================================================
// SECTION 1: PIN MAP (FINALIZED - DO NOT CHANGE)
// ============================================================================
// AS608 Fingerprint  -> UART2
#define FP_RX_PIN   16   // ESP32 RX  <- AS608 TX
#define FP_TX_PIN   17   // ESP32 TX  -> AS608 RX
#define FP_BAUD     57600

// DS3231 RTC + 20x4 LCD share the I2C bus
#define I2C_SDA     21
#define I2C_SCL     22
#define LCD_ADDR    0x27   // change here if a different PCF8574 address is found
#define LCD_COLS    20
#define LCD_ROWS    4

// SD card - VSPI
#define SD_MOSI     23
#define SD_MISO     19
#define SD_SCK      18
#define SD_CS       5

// 4x4 keypad
#define KP_R1       26
#define KP_R2       25
#define KP_R3       33
#define KP_R4       32
#define KP_C1       13
#define KP_C2       12   // see boot-strap note above
#define KP_C3       14
#define KP_C4       27

// Indicators
#define LED_GREEN_PIN 2
#define LED_RED_PIN   4
#define BUZZER_PIN    15

// ============================================================================
// SECTION 2: SYSTEM CONSTANTS / CAPACITY
// ============================================================================
#define MAX_STUDENTS        50
#define MAX_COURSES         100
#define MAX_TIMETABLE       50
#define MAX_SESSIONS        200
#define FP_CAPACITY         127     // AS608 typical on-sensor template capacity

#define MATRIC_LEN          13      // "U1234/1234567"
#define PIN_LEN             6

#define WIFI_AP_SSID        "ATTENDANCE-SYSTEM"
#define WIFI_AP_PASS        "12345678"

#define STUDENTS_FILE       "/STUDENTS.csv"
#define COURSES_FILE        "/COURSES.csv"
#define TIMETABLE_FILE      "/TIMETABLE.csv"
#define SESSIONS_FILE       "/SESSIONS.csv"
#define ATTENDANCE_FILE     "/ATTENDANCE.csv"
#define ADMIN_FILE          "/ADMIN.csv"
#define WIFI_CONFIG_FILE    "/WIFICFG.csv"
#define SUPABASE_CONFIG_FILE "/SUPABASE.csv"

#define MSG_DISPLAY_MS      2200    // how long transient result messages stay on the LCD
#define CLOCK_REFRESH_MS    1000
#define SESSION_SCAN_MS     3000

// ============================================================================
// SECTION 3: DATA STRUCTURES
// ============================================================================
struct Student {
  char matric[MATRIC_LEN + 1];
  char name[32];
  uint16_t level;          // was uint8_t - overflowed above 255 (300->44, 400->144). FIXED.
  int16_t fingerprintID;   // -1 = not yet enrolled
  char pin[PIN_LEN + 1];
  char courses[96];        // ';' separated course codes
  char carryover[96];      // ';' separated carryover course codes
  bool active;
  bool synced;             // false = not yet pushed to Supabase (persisted on SD)
};

struct Course {
  char code[12];
  uint16_t level;          // was uint8_t - same overflow bug. FIXED.
  bool active;
  bool synced;
};

struct TimetableSlot {
  uint8_t day;              // 0=Sunday ... 6=Saturday
  char startTime[6];        // HH:MM
  char endTime[6];          // HH:MM
  char course[12];
  bool active;
  bool synced;
};

enum SessionType   { SESS_SCHEDULED = 0, SESS_IMPROMPTU, SESS_MAKEUP, SESS_TUTORIAL, SESS_PRACTICAL, SESS_SEMINAR };
enum SessionStatus { SESS_UPCOMING = 0, SESS_ACTIVE, SESS_ENDED };

struct Session {
  uint16_t id;
  char course[12];
  char date[11];      // DD/MM/YYYY
  char day[10];        // Monday..Sunday
  char startTime[6];
  char endTime[6];
  SessionType type;
  SessionStatus status;
  bool used;
  bool synced;
};

// ============================================================================
// SECTION 4: GLOBAL OBJECTS
// ============================================================================
LiquidCrystal_I2C lcd(LCD_ADDR, LCD_COLS, LCD_ROWS);
RTC_DS3231 rtc;
HardwareSerial FingerSerial(2);
Adafruit_Fingerprint finger(&FingerSerial);
WebServer server(80);
SPIClass spiSD(VSPI);   // MUST stay global - see note in setup(). Local scope caused the reboot-on-write bug.

char keys[4][4] = {
  {'1','2','3','A'},
  {'4','5','6','B'},
  {'7','8','9','C'},
  {'*','0','#','D'}
};
byte rowPins[4] = { KP_R1, KP_R2, KP_R3, KP_R4 };
byte colPins[4] = { KP_C1, KP_C2, KP_C3, KP_C4 };
Keypad keypad = Keypad(makeKeymap(keys), rowPins, colPins, 4, 4);

// ============================================================================
// SECTION 5: IN-RAM DATABASE (mirrors SD content)
// ============================================================================
Student students[MAX_STUDENTS];
uint8_t studentCount = 0;

Course courses[MAX_COURSES];
uint8_t courseCount = 0;

TimetableSlot timetable[MAX_TIMETABLE];
uint8_t timetableCount = 0;

Session sessions[MAX_SESSIONS];
uint16_t sessionCount = 0;
uint16_t sessionIdCounter = 1;

char adminPin[PIN_LEN + 1] = "123456";     // default - change on SD (ADMIN.csv) for real deployment
int16_t adminFingerprintID = -1;

// ---- Wi-Fi Station (internet) + Supabase config (loaded from SD, set via Admin Settings) ----
char staSSID[33] = "";
char staPassword[65] = "";
char supabaseUrl[128] = "";      // e.g. "https://xxxxxxxx.supabase.co"  (no trailing slash)
char supabaseServiceKey[512] = ""; // service_role key - WRITE access, device-only, never in the dashboard
bool staConfigured = false;
bool supabaseConfigured = false;

// runtime network status (written by the sync task, read by loop()/LCD/status page)
volatile bool staConnected = false;
volatile bool supabaseLastSyncOK = false;
volatile unsigned long lastSyncAttemptMs = 0;
volatile int pendingSyncCount = 0;

// SD card is not thread-safe - this mutex is held around every SD.* operation from
// EITHER the main loop or the Supabase sync task, since that task now also touches the SD card.
SemaphoreHandle_t sdMutex = NULL;
TaskHandle_t supabaseSyncTaskHandle = NULL;

// hardware health flags (reflect ACTUAL state, never assumed)
bool hw_rtcOK = false;
bool hw_fpOK = false;
bool hw_sdOK = false;
bool hw_lcdOK = false;

// ============================================================================
// SECTION 6: SYSTEM STATE MACHINE
// ============================================================================
enum SystemState {
  STATE_HOME,
  STATE_ATTEND_RESULT,        // transient message after an attendance attempt
  STATE_ADMIN_AUTH,
  STATE_ADMIN_PIN_ENTRY,
  STATE_ADMIN_MODE,
  STATE_FP_ENROLL_PLACE1,
  STATE_FP_ENROLL_REMOVE,
  STATE_FP_ENROLL_PLACE2,
  STATE_FP_ENROLL_RESULT,
  STATE_IMPROMPTU_CONFIRM,
  STATE_IMPROMPTU_COURSE_SELECT,
  STATE_IMPROMPTU_DURATION,
  STATE_IMPROMPTU_RESULT,
  STATE_BACKUP_MATRIC,
  STATE_BACKUP_PIN
};

SystemState state = STATE_HOME;
unsigned long stateEnteredAt = 0;
unsigned long msgUntil = 0;          // for STATE_ATTEND_RESULT / result screens

// fingerprint attendance failure counter (resets on success)
uint8_t fpFailCount = 0;

// AP / admin session tracking (independent of LCD state!)
bool apActive = false;
bool adminOffRequested = false;
unsigned long adminOffAt = 0;

// keypad input buffers
String inputBuffer = "";
int courseSelectIndex = 0;

// impromptu session working vars
String impromptuCourse = "";
String impromptuDurationDigits = "";

// backup auth working vars
String backupMatric = "";
String backupPin = "";

// pending fingerprint enrollment (set after a web enrollment submission)
String pendingEnrollMatric = "";
String pendingEnrollName = "";
int16_t enrollAssignedID = -1;
bool pendingAdminFPEnroll = false;   // set by /setadminfingerprint - reuses the enrollment flow

// fingerprint "wait for finger lift" debounce gate - prevents a finger left
// resting on the sensor from re-triggering multiple scans in a row
bool awaitFingerLift = false;

// last attendance/auth result (for LCD result screens)
String resultLine1 = "", resultLine2 = "", resultLine3 = "", resultLine4 = "";

// non-blocking indicator timers
unsigned long greenOffAt = 0;
unsigned long buzzerOffAt = 0;      // used for the single success beep
int redFlashesLeft = 0;
unsigned long redNextToggle = 0;
bool redState = false;

unsigned long lastClockRefresh = 0;
unsigned long lastSessionScan = 0;
unsigned long lastLcdLine1Hash = 0;

const char* DAY_NAMES[7] = {"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};

// ============================================================================
// FORWARD DECLARATIONS
// ============================================================================
void setupWebServer();
void handleKeypad(char k);
void handleKeypadAdminAuth(char k);
void handleKeypadAdminPin(char k);
void handleKeypadAdminMode(char k);
void handleKeypadImpromptuConfirm(char k);
void handleKeypadImpromptuCourse(char k);
void handleKeypadImpromptuDuration(char k);
void handleKeypadBackupMatric(char k);
void handleKeypadBackupPin(char k);
void handleAdminFingerprintPoll();
void handleEnrollFingerprintPoll();
void handleEnrollRemovePoll();
void activateAdminMode();
void showAdminModeScreen();
void showCourseSelectScreen();
void createImpromptuSession(const String &courseCode, int minutes);
void enterBackupAuth();
void redrawBackupMatric();
void registerFingerprintFailure();
void attemptAttendanceForStudent(int studentIdx, const String &method);
void beginFingerprintEnrollment();
int  captureAndSearchFingerprint();
int  findCourseIndex(const String &code);
String nowShortDateHeader();
String classifyPunctuality(Session &sess);
bool timeInRange(const String &cur, const String &start, const String &end);
bool rewriteFile(const char *path, const String &content);
int  splitCSV(const String &line, String *out, int maxOut);
void loadAllData();
bool saveStudents();
bool saveCourses();
bool saveTimetable();
bool saveSessions();
bool saveAdmin();
void updateSessions();
int  getActiveSessionIndex();
bool studentHasCourse(Student &s, const String &courseCode);
bool listContainsCode(const String &semicolonList, const String &code);
bool isDuplicateAttendance(uint16_t sessionId, const String &matric);
bool appendAttendance(uint16_t sessionId, const String &date, const String &day,
                       const String &course, const String &matric, const String &name,
                       const String &method, const String &timestamp, const String &status);
void indicateSuccess();
void indicateFailure();
void updateIndicators();
void goHome();
void showHomeScreen(bool force);
void handleKeypadHome(char k);
void handleFingerprintPoll();
void processAuthResult(bool success, int fpID, String method);
String nowTimeStr();
String nowDateStr();
String nowDayName();
bool isValidMatric(const String &m);
bool isValidPin(const String &p);
int findStudentByMatric(const String &m);
int findStudentByFingerprint(int id);
int findNextFingerprintID();
void startAP();
void stopAP();
void maintainStaConnection();
const char* sessionTypeName(SessionType t);
const char* sessionStatusName(SessionStatus s);
void supabaseSyncTask(void *param);
void queueSupabaseDelete(const char* table, const String& filterQuery);
String urlEncodeSimple(const String &s);
bool saveWifiConfig();
bool saveSupabaseConfig();
void lcdClearLine(int row);
void lcdPrint(int row, int col, const String &s);
String esc(String s);
void renderPager(const String &basePath, const String &extraQuery, int page, int totalPages);

// ============================================================================
// SECTION 7: SETUP
// ============================================================================
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("================================");
  Serial.println("BIOMETRIC ATTENDANCE SYSTEM BOOT");
  Serial.println("================================");

  sdMutex = xSemaphoreCreateRecursiveMutex();

  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_RED_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(LED_GREEN_PIN, LOW);
  digitalWrite(LED_RED_PIN, LOW);
  digitalWrite(BUZZER_PIN, LOW);

  // ---- I2C (LCD + RTC share this bus) ----
  Wire.begin(I2C_SDA, I2C_SCL);

  // ---- LCD ----
  lcd.init();
  lcd.backlight();
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("ATTENDANCE SYSTEM");
  lcd.setCursor(0, 1);
  lcd.print("Initializing...");
  hw_lcdOK = true; // LiquidCrystal_I2C has no ack-based probe; assume OK if init() didn't hang

  // ---- RTC ----
  if (rtc.begin()) {
    hw_rtcOK = true;
    if (rtc.lostPower()) {
      Serial.println("[RTC] Lost power - setting to compile time as a FALLBACK ONLY.");
      Serial.println("[RTC] Please set the correct time via the admin panel / RTC afterwards.");
      rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
    }
    Serial.println("[RTC] Connected.");
  } else {
    hw_rtcOK = false;
    Serial.println("[RTC] NOT FOUND. Attendance timestamps will be unreliable!");
  }

  // ---- Fingerprint sensor ----
  FingerSerial.begin(FP_BAUD, SERIAL_8N1, FP_RX_PIN, FP_TX_PIN);
  delay(100);
  if (finger.verifyPassword()) {
    hw_fpOK = true;
    finger.getParameters();
    Serial.println("[FINGERPRINT] AS608 connected.");
  } else {
    hw_fpOK = false;
    Serial.println("[FINGERPRINT] AS608 NOT FOUND. Primary auth unavailable - backup only.");
  }

  // ---- SD card (VSPI) ----
  // CRITICAL: spiSD must be a GLOBAL object (declared near the top of this file), NOT a
  // local variable here. SD.begin() keeps a reference to it for every future SD transaction;
  // a local instance gets destroyed the moment setup() returns, leaving SD.* calls pointing
  // at dead memory. That dangling reference was the root cause of the ESP32 rebooting on
  // "Add Course" (and would eventually have hit every SD write path) - confirmed and fixed.
  spiSD.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (SD.begin(SD_CS, spiSD)) {
    hw_sdOK = true;
    Serial.println("[SD] Card ready.");
  } else {
    hw_sdOK = false;
    Serial.println("[SD] Card NOT FOUND. Running with EMPTY in-RAM database only!");
  }

  if (hw_sdOK) {
    loadAllData();
  }

  // ---- Supabase sync task (background, core 0) ----
  // Started regardless of whether Wi-Fi/Supabase are configured yet - it just idles
  // (maintainStaConnection() no-ops when staConfigured is false) until the admin sets
  // them up via the web panel. Runs independently of the local AP admin hotspot.
  xTaskCreatePinnedToCore(supabaseSyncTask, "SupabaseSync", 12288, NULL, 1, &supabaseSyncTaskHandle, 0);

  Serial.println("================================");
  Serial.println("SYSTEM READY");
  Serial.printf("Students     : %d\n", studentCount);
  Serial.printf("Courses      : %d\n", courseCount);
  Serial.printf("Timetable    : %d\n", timetableCount);
  Serial.printf("Sessions     : %d\n", sessionCount);
  Serial.printf("SD Card      : %s\n", hw_sdOK ? "READY" : "NOT AVAILABLE");
  Serial.printf("Fingerprint  : %s\n", hw_fpOK ? "READY" : "NOT AVAILABLE");
  Serial.printf("RTC          : %s\n", hw_rtcOK ? "READY" : "NOT AVAILABLE");
  Serial.printf("Wi-Fi Station: %s\n", staConfigured ? "CONFIGURED" : "NOT CONFIGURED");
  Serial.printf("Supabase     : %s\n", supabaseConfigured ? "CONFIGURED" : "NOT CONFIGURED");
  Serial.println("================================");

  // ---- Self-diagnostics screen on the LCD ----
  // Also doubles as a hardware self-test: a green flash + beep, then a red flash,
  // so you get instant visual/audible confirmation the indicators fire at boot.
  lcd.clear();
  lcd.setCursor(0,0); lcd.print("SELF DIAGNOSTICS");
  lcd.setCursor(0,1);
  lcd.print(String("SD:") + (hw_sdOK ? "OK  " : "FAIL") + "  RTC:" + (hw_rtcOK ? "OK" : "FAIL"));
  lcd.setCursor(0,2);
  lcd.print(String("FP:") + (hw_fpOK ? "OK  " : "FAIL") + "  LCD:OK");
  lcd.setCursor(0,3);
  lcd.print("Students:" + String(studentCount) + " Crs:" + String(courseCount));

  Serial.println("[INDICATOR] Boot self-test starting...");
  Serial.printf("[INDICATOR]   GPIO%d (GREEN) mode check -> writing HIGH\n", LED_GREEN_PIN);
  digitalWrite(LED_GREEN_PIN, HIGH);
  digitalWrite(BUZZER_PIN, HIGH);
  Serial.printf("[INDICATOR]   readback: GREEN=%d BUZZER=%d\n", digitalRead(LED_GREEN_PIN), digitalRead(BUZZER_PIN));
  delay(150);
  digitalWrite(LED_GREEN_PIN, LOW);
  digitalWrite(BUZZER_PIN, LOW);
  delay(150);
  Serial.printf("[INDICATOR]   GPIO%d (RED) -> writing HIGH\n", LED_RED_PIN);
  digitalWrite(LED_RED_PIN, HIGH);
  Serial.printf("[INDICATOR]   readback: RED=%d\n", digitalRead(LED_RED_PIN));
  delay(150);
  digitalWrite(LED_RED_PIN, LOW);
  Serial.println("[INDICATOR] Boot self-test complete. If you saw/heard NOTHING just now, "
                  "it did not fail silently in software - digitalWrite() executed exactly as "
                  "traced above. That points at wiring/polarity/current path, not firmware.");

  delay(2500); // let the admin actually read the diagnostics screen

  state = STATE_HOME;
  stateEnteredAt = millis();
  showHomeScreen(true);
}

// ============================================================================
// SECTION 8: MAIN LOOP (non-blocking)
// ============================================================================
void loop() {
  unsigned long now = millis();

  // 1. Session lifecycle (auto scheduled sessions, expiry) - throttled
  if (now - lastSessionScan >= SESSION_SCAN_MS) {
    lastSessionScan = now;
    if (hw_rtcOK) updateSessions();
  }

  // 2. Keypad
  char k = keypad.getKey();
  if (k) handleKeypad(k);

  // 3. Fingerprint polling (only meaningful during HOME / ADMIN_AUTH / FP_ENROLL states)
  // 3a. Auto-start a pending fingerprint enrollment (queued by a web /enrollprocess submission)
  //     as soon as the device is idle - no keypad press required.
  if ((pendingEnrollMatric.length() > 0 || pendingAdminFPEnroll) && (state == STATE_HOME || state == STATE_ADMIN_MODE)) {
    beginFingerprintEnrollment();
  }
  if (hw_fpOK) {
    if (awaitFingerLift) {
      // A previous scan (success, failure, or rejection) just happened. Do NOT accept
      // another scan attempt until the finger is physically lifted off the sensor.
      // This fixes the "scans twice/thrice before I can remove my finger" issue -
      // without this gate, the state machine returns to HOME (or stays there) fast
      // enough that a still-resting finger gets re-captured on the very next loop tick.
      int liftCheck = finger.getImage();
      if (liftCheck == FINGERPRINT_NOFINGER) {
        awaitFingerLift = false;
      }
    } else if (state == STATE_HOME) {
      handleFingerprintPoll();
    } else if (state == STATE_ADMIN_AUTH) {
      handleAdminFingerprintPoll();
    } else if (state == STATE_FP_ENROLL_PLACE1 || state == STATE_FP_ENROLL_PLACE2) {
      handleEnrollFingerprintPoll();
    } else if (state == STATE_FP_ENROLL_REMOVE) {
      handleEnrollRemovePoll();
    }
  }

  // 4. Transient result screens time out back to Home
  if ((state == STATE_ATTEND_RESULT || state == STATE_IMPROMPTU_RESULT ||
       state == STATE_FP_ENROLL_RESULT) && now >= msgUntil) {
    goHome();
  }

  // 5. Home screen clock refresh
  if (state == STATE_HOME && now - lastClockRefresh >= CLOCK_REFRESH_MS) {
    lastClockRefresh = now;
    showHomeScreen(false);
  }
  if (state == STATE_ADMIN_MODE && now - lastClockRefresh >= CLOCK_REFRESH_MS) {
    lastClockRefresh = now;
    showAdminModeScreen();
  }

  // 6. Indicators (LED/buzzer, non-blocking)
  updateIndicators();

  // 7. Web server (only if AP active) - never blocked by attendance logic
  if (apActive) {
    server.handleClient();
  }

  // 8. Deferred admin-off (so the HTTP response can be sent first)
  if (adminOffRequested && now >= adminOffAt) {
    adminOffRequested = false;
    stopAP();
  }
}

// ============================================================================
// SECTION 9: KEYPAD ROUTER
// ============================================================================
void handleKeypad(char k) {
  switch (state) {
    case STATE_HOME:                 handleKeypadHome(k); break;
    case STATE_ADMIN_AUTH:           handleKeypadAdminAuth(k); break;
    case STATE_ADMIN_PIN_ENTRY:      handleKeypadAdminPin(k); break;
    case STATE_ADMIN_MODE:           handleKeypadAdminMode(k); break;
    case STATE_IMPROMPTU_CONFIRM:    handleKeypadImpromptuConfirm(k); break;
    case STATE_IMPROMPTU_COURSE_SELECT: handleKeypadImpromptuCourse(k); break;
    case STATE_IMPROMPTU_DURATION:   handleKeypadImpromptuDuration(k); break;
    case STATE_BACKUP_MATRIC:        handleKeypadBackupMatric(k); break;
    case STATE_BACKUP_PIN:           handleKeypadBackupPin(k); break;
    case STATE_FP_ENROLL_PLACE1:
    case STATE_FP_ENROLL_REMOVE:
    case STATE_FP_ENROLL_PLACE2:
      if (k == 'A') {
        // Abandon enrollment. IMPORTANT: clear the pending flags too, otherwise the
        // auto-start check in loop() would immediately re-trigger enrollment again
        // the instant we return to HOME/ADMIN_MODE. The admin can resume later from
        // the Students page ("Enroll Fingerprint" link) for any PENDING student.
        pendingEnrollMatric = "";
        pendingEnrollName = "";
        pendingAdminFPEnroll = false;
        awaitFingerLift = true;
        lcd.clear();
        lcd.setCursor(0,0); lcd.print("ENROLLMENT CANCELLED");
        delay(800);
        goHome();
      }
      break;
    default:
      if (k == 'A') goHome();
      break;
  }
}

// ---------------------------------------------------------------------------
// HOME state keys
// ---------------------------------------------------------------------------
void handleKeypadHome(char k) {
  if (k == 'A') { goHome(); return; }
  if (k == 'B') {
    state = STATE_ADMIN_AUTH;
    stateEnteredAt = millis();
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("ADMIN AUTH");
    lcd.setCursor(0,1); lcd.print(hw_fpOK ? "Scan Admin Finger" : "Fingerprint N/A");
    lcd.setCursor(0,2); lcd.print("D = Use Admin PIN");
    lcd.setCursor(0,3); lcd.print("A = Cancel");
    return;
  }
  if (k == 'C') {
    state = STATE_IMPROMPTU_CONFIRM;
    stateEnteredAt = millis();
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("IMPROMPTU SESSION?");
    lcd.setCursor(0,2); lcd.print("A = YES   B = NO");
    return;
  }
  // digits / D / * / # have no meaning on the idle home screen
}

// ---------------------------------------------------------------------------
// ADMIN AUTH
// ---------------------------------------------------------------------------
void handleKeypadAdminAuth(char k) {
  if (k == 'A') { goHome(); return; }
  if (k == 'D') {
    state = STATE_ADMIN_PIN_ENTRY;
    stateEnteredAt = millis();
    inputBuffer = "";
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("ADMIN PIN:");
    lcd.setCursor(0,1); lcd.print("------");
    lcd.setCursor(0,3); lcd.print("D=Enter A=Cancel");
    return;
  }
}

void handleKeypadAdminPin(char k) {
  if (k == 'A') { goHome(); return; }
  if (isDigit(k) && inputBuffer.length() < PIN_LEN) {
    inputBuffer += k;
    String mask = "";
    for (uint8_t i = 0; i < inputBuffer.length(); i++) mask += '*';
    lcdClearLine(1);
    lcdPrint(1, 0, mask);
    return;
  }
  if (k == 'D') {
    if (inputBuffer.length() == PIN_LEN && inputBuffer == String(adminPin)) {
      activateAdminMode();
    } else {
      lcd.clear();
      lcd.setCursor(0,0); lcd.print("ACCESS DENIED");
      lcd.setCursor(0,1); lcd.print("Wrong Admin PIN");
      delay(1200); // brief, deliberate, human-facing message only
      goHome();
    }
  }
}

void handleAdminFingerprintPoll() {
  int id = captureAndSearchFingerprint();
  if (id == -2) return;          // no finger present, keep polling
  awaitFingerLift = true;        // any conclusive scan here must be followed by a lift before re-arming
  if (id >= 0 && id == adminFingerprintID) {
    activateAdminMode();
  } else if (id >= 0) {
    // valid fingerprint but not the admin's
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("ACCESS DENIED");
    lcd.setCursor(0,1); lcd.print("Not Admin Fingerprint");
    delay(1000);
    goHome();
  } else {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("FINGER NOT");
    lcd.setCursor(0,1); lcd.print("RECOGNIZED");
    delay(1000);
    goHome();
  }
}

void activateAdminMode() {
  startAP();
  state = STATE_ADMIN_MODE;
  stateEnteredAt = millis();
  showAdminModeScreen();
}

void showAdminModeScreen() {
  lcd.setCursor(0,0); lcd.print("ADMIN MODE          ");
  lcd.setCursor(0,1); lcd.print("WiFi: " WIFI_AP_SSID "   ");
  String ip = "IP: " + WiFi.softAPIP().toString();
  while (ip.length() < 20) ip += ' ';
  lcd.setCursor(0,2); lcd.print(ip);
  lcd.setCursor(0,3); lcd.print("A=HOME              ");
  // Note: fingerprint enrollment now starts AUTOMATICALLY the moment a student is
  // saved from the web panel - no keypad press is required. The 'D' key still works
  // as a manual fallback (see handleKeypadAdminMode) in case auto-start is ever skipped.
}

void handleKeypadAdminMode(char k) {
  if (k == 'A') {
    // IMPORTANT: returning home does NOT stop the AP/web server.
    goHome();
    return;
  }
  if (k == 'D' && pendingEnrollMatric.length() > 0) {
    beginFingerprintEnrollment(); // manual fallback; normally already auto-started
    return;
  }
}

// ---------------------------------------------------------------------------
// IMPROMPTU SESSION FLOW
// ---------------------------------------------------------------------------
void handleKeypadImpromptuConfirm(char k) {
  if (k == 'A') {
    if (courseCount == 0) {
      lcd.clear();
      lcd.setCursor(0,0); lcd.print("NO COURSES DEFINED");
      lcd.setCursor(0,1); lcd.print("Add a course first");
      delay(1200);
      goHome();
      return;
    }
    courseSelectIndex = 0;
    state = STATE_IMPROMPTU_COURSE_SELECT;
    stateEnteredAt = millis();
    showCourseSelectScreen();
  } else if (k == 'B') {
    goHome();
  }
}

void showCourseSelectScreen() {
  lcd.clear();
  lcd.setCursor(0,0); lcd.print("SELECT COURSE");
  lcd.setCursor(0,1); lcd.print(courses[courseSelectIndex].code);
  lcd.setCursor(0,3); lcd.print("*Up #Dn D=Enter A=Bk");
}

void handleKeypadImpromptuCourse(char k) {
  if (k == 'A') { goHome(); return; }
  if (k == '*') {
    courseSelectIndex = (courseSelectIndex == 0) ? courseCount - 1 : courseSelectIndex - 1;
    showCourseSelectScreen();
  } else if (k == '#') {
    courseSelectIndex = (courseSelectIndex + 1) % courseCount;
    showCourseSelectScreen();
  } else if (k == 'D') {
    impromptuCourse = String(courses[courseSelectIndex].code);
    impromptuDurationDigits = "";
    state = STATE_IMPROMPTU_DURATION;
    stateEnteredAt = millis();
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("DURATION (MINUTES):");
    lcd.setCursor(0,1); lcd.print("___");
    lcd.setCursor(0,3); lcd.print("D=Enter A=Cancel");
  }
}

void handleKeypadImpromptuDuration(char k) {
  if (k == 'A') { goHome(); return; }
  if (isDigit(k) && impromptuDurationDigits.length() < 3) {
    impromptuDurationDigits += k;
    lcdClearLine(1);
    lcdPrint(1, 0, impromptuDurationDigits);
    return;
  }
  if (k == 'D') {
    int minutes = impromptuDurationDigits.toInt();
    if (minutes <= 0) minutes = 60; // sensible default
    createImpromptuSession(impromptuCourse, minutes);
  }
}

void createImpromptuSession(const String &courseCode, int minutes) {
  if (!hw_rtcOK) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("RTC UNAVAILABLE");
    lcd.setCursor(0,1); lcd.print("Cannot timestamp");
    delay(1200);
    goHome();
    return;
  }
  if (sessionCount >= MAX_SESSIONS) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("SESSION STORE FULL");
    delay(1200);
    goHome();
    return;
  }
  DateTime n = rtc.now();
  DateTime endT = n + TimeSpan(0, 0, minutes, 0);

  // A "session" represents a single attendance-taking window. Before opening a new
  // impromptu one, close out anything else still marked ACTIVE - otherwise the dashboard
  // (and the Sessions list) shows two sessions simultaneously flagged ACTIVE, which is
  // confusing and doesn't correspond to anything the device actually does (fingerprint
  // scans only ever get matched against ONE active session at a time anyway).
  bool endedAnother = false;
  for (uint16_t i = 0; i < sessionCount; i++) {
    if (sessions[i].used && sessions[i].status == SESS_ACTIVE) {
      sessions[i].status = SESS_ENDED;
      sessions[i].synced = false;
      endedAnother = true;
    }
  }
  if (endedAnother) saveSessions();

  Session s;
  s.id = sessionIdCounter++;
  strncpy(s.course, courseCode.c_str(), sizeof(s.course) - 1);
  s.course[sizeof(s.course)-1] = 0;
  String d = nowDateStr();
  strncpy(s.date, d.c_str(), sizeof(s.date)-1); s.date[sizeof(s.date)-1]=0;
  String dayN = nowDayName();
  strncpy(s.day, dayN.c_str(), sizeof(s.day)-1); s.day[sizeof(s.day)-1]=0;
  String st = nowTimeStr();
  strncpy(s.startTime, st.c_str(), sizeof(s.startTime)-1); s.startTime[sizeof(s.startTime)-1]=0;
  char endBuf[6];
  snprintf(endBuf, sizeof(endBuf), "%02d:%02d", endT.hour(), endT.minute());
  strncpy(s.endTime, endBuf, sizeof(s.endTime)-1); s.endTime[sizeof(s.endTime)-1]=0;
  s.type = SESS_IMPROMPTU;
  s.status = SESS_ACTIVE;
  s.used = true;
  s.synced = false;

  sessions[sessionCount++] = s;
  saveSessions();

  resultLine1 = "SESSION CREATED";
  resultLine2 = courseCode;
  resultLine3 = String(minutes) + " MINUTES";
  resultLine4 = "";
  state = STATE_IMPROMPTU_RESULT;
  msgUntil = millis() + MSG_DISPLAY_MS;
  lcd.clear();
  lcd.setCursor(0,0); lcd.print(resultLine1);
  lcd.setCursor(0,1); lcd.print(resultLine2);
  lcd.setCursor(0,2); lcd.print(resultLine3);
}

// ---------------------------------------------------------------------------
// BACKUP AUTHENTICATION (Matric + PIN)  -- only reachable after 3 fp fails
// ---------------------------------------------------------------------------
void enterBackupAuth() {
  backupMatric = "";
  backupPin = "";
  state = STATE_BACKUP_MATRIC;
  stateEnteredAt = millis();
  lcd.clear();
  lcd.setCursor(0,0); lcd.print("BACKUP AUTHENTICATION");
  lcd.setCursor(0,1); lcd.print("Enter Mat No:");
  lcd.setCursor(0,2); lcd.print("U____/_______");
  lcd.setCursor(0,3); lcd.print("A=Cancel");
}

void redrawBackupMatric() {
  // build display: U + digits typed so far, with '/' inserted after 4 digits
  String disp = "U";
  for (int i = 0; i < 4; i++) disp += (i < (int)backupMatric.length()) ? backupMatric.charAt(i) : '_';
  disp += "/";
  for (int i = 4; i < 11; i++) disp += (i < (int)backupMatric.length()) ? backupMatric.charAt(i) : '_';
  lcdClearLine(2);
  lcdPrint(2, 0, disp);
}

void handleKeypadBackupMatric(char k) {
  if (k == 'A') { fpFailCount = 0; goHome(); return; }
  if (isDigit(k) && backupMatric.length() < 11) {
    backupMatric += k;
    redrawBackupMatric();
    if (backupMatric.length() == 11) {
      // full matric digits captured -> move to PIN entry
      state = STATE_BACKUP_PIN;
      stateEnteredAt = millis();
      lcd.clear();
      lcd.setCursor(0,0); lcd.print("BACKUP AUTHENTICATION");
      lcd.setCursor(0,1); lcd.print("ENTER PIN:");
      lcd.setCursor(0,2); lcd.print("------");
      lcd.setCursor(0,3); lcd.print("A=Cancel");
    }
  }
}

void handleKeypadBackupPin(char k) {
  if (k == 'A') { fpFailCount = 0; goHome(); return; }
  if (isDigit(k) && backupPin.length() < PIN_LEN) {
    backupPin += k;
    String mask = "";
    for (uint8_t i = 0; i < backupPin.length(); i++) mask += '*';
    lcdClearLine(2);
    lcdPrint(2, 0, mask);
    if (backupPin.length() == PIN_LEN) {
      String fullMatric = "U" + backupMatric.substring(0,4) + "/" + backupMatric.substring(4,11);
      fpFailCount = 0; // backup pathway consumed regardless of outcome
      int idx = findStudentByMatric(fullMatric);
      if (idx >= 0 && String(students[idx].pin) == backupPin) {
        processAuthResult(true, -1, "BACKUP_PIN");
      } else {
        lcd.clear();
        lcd.setCursor(0,0); lcd.print("ACCESS DENIED");
        lcd.setCursor(0,1); lcd.print("Matric/PIN mismatch");
        indicateFailure();
        delay(900);
        goHome();
      }
    }
  }
}

// ============================================================================
// SECTION 10: FINGERPRINT ATTENDANCE (primary path)
// ============================================================================
// returns fingerprint template ID (>=0) on match, -1 on "no match / capture error",
// -2 means "no finger present" (caller should keep polling, not count as failure)
int captureAndSearchFingerprint() {
  int p = finger.getImage();
  if (p == FINGERPRINT_NOFINGER) return -2;
  if (p != FINGERPRINT_OK) return -1;             // capture error

  p = finger.image2Tz(1);
  if (p != FINGERPRINT_OK) return -1;              // conversion error

  p = finger.fingerFastSearch();
  if (p != FINGERPRINT_OK) return -1;              // no match found

  return finger.fingerID;
}

void handleFingerprintPoll() {
  int id = captureAndSearchFingerprint();
  if (id == -2) return; // nothing to do

  if (id >= 0) {
    int sIdx = findStudentByFingerprint(id);
    if (sIdx < 0) {
      // template exists on sensor but no matching student record (orphaned) - treat as failure
      registerFingerprintFailure();
      return;
    }
    fpFailCount = 0;
    attemptAttendanceForStudent(sIdx, "FINGERPRINT");
  } else {
    registerFingerprintFailure();
  }
}

void registerFingerprintFailure() {
  fpFailCount++;
  awaitFingerLift = true; // require the finger to be lifted before another scan is accepted
  indicateFailure();
  lcd.clear();
  lcd.setCursor(0,0); lcd.print("ACCESS DENIED");
  lcd.setCursor(0,1); lcd.print("TRY AGAIN");
  lcd.setCursor(0,3); lcd.printf("Attempt %d/3", fpFailCount);
  delay(700); // short, deliberate feedback pause
  if (fpFailCount >= 3) {
    enterBackupAuth();
  } else {
    showHomeScreen(true);
  }
}

// Core attendance decision logic shared by fingerprint & backup paths
void attemptAttendanceForStudent(int studentIdx, const String &method) {
  Student &s = students[studentIdx];
  awaitFingerLift = true; // harmless no-op for the backup-PIN path (no finger present anyway);
                           // essential for the fingerprint path so a lingering finger can't
                           // immediately re-trigger another attempt for the next student

  if (!hw_rtcOK) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("RTC UNAVAILABLE");
    lcd.setCursor(0,1); lcd.print("Cannot record time");
    indicateFailure();
    delay(1000);
    goHome();
    return;
  }

  int sessIdx = getActiveSessionIndex();
  if (sessIdx < 0) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("NO ACTIVE SESSION");
    lcd.setCursor(0,1); lcd.print("Attendance not open");
    indicateFailure();
    delay(1100);
    goHome();
    return;
  }

  Session &sess = sessions[sessIdx];

  if (!studentHasCourse(s, String(sess.course))) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("NOT REGISTERED");
    lcd.setCursor(0,1); lcd.print("FOR THIS COURSE");
    lcd.setCursor(0,2); lcd.print(String(s.name));
    indicateFailure();
    delay(1200);
    goHome();
    return;
  }

  if (isDuplicateAttendance(sess.id, String(s.matric))) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("ALREADY MARKED");
    lcd.setCursor(0,1); lcd.print(String(s.name));
    delay(1200);
    goHome();
    return;
  }

  String ts = nowTimeStr();
  String punctuality = classifyPunctuality(sess);
  bool ok = appendAttendance(sess.id, String(sess.date), String(sess.day), String(sess.course),
                              String(s.matric), String(s.name), method, ts, punctuality);
  if (!ok) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("SD WRITE ERROR");
    lcd.setCursor(0,1); lcd.print("Attendance NOT saved");
    indicateFailure();
    delay(1200);
    goHome();
    return;
  }

  resultLine1 = "ATTENDANCE RECORDED";
  resultLine2 = String(s.name);
  resultLine3 = String(sess.course);
  resultLine4 = ts + " " + punctuality;
  state = STATE_ATTEND_RESULT;
  msgUntil = millis() + MSG_DISPLAY_MS;
  indicateSuccess();
  lcd.clear();
  lcd.setCursor(0,0); lcd.print(resultLine1);
  lcd.setCursor(0,1); lcd.print(resultLine2);
  lcd.setCursor(0,2); lcd.print(resultLine3);
  lcd.setCursor(0,3); lcd.print(resultLine4);
}

void processAuthResult(bool success, int fpID, String method) {
  // Used by the backup path once matric+pin matched
  if (!success) return;
  String matric = "U" + backupMatric.substring(0,4) + "/" + backupMatric.substring(4,11);
  int idx = findStudentByMatric(matric);
  if (idx >= 0) attemptAttendanceForStudent(idx, method);
}

// ============================================================================
// SECTION 11: FINGERPRINT ENROLLMENT (student registration, step 2 of 2)
// Also reused for admin fingerprint setup (see pendingAdminFPEnroll).
// ============================================================================
void beginFingerprintEnrollment() {
  if (!hw_fpOK) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("SENSOR UNAVAILABLE");
    delay(1200);
    pendingEnrollMatric = "";
    pendingEnrollName = "";
    pendingAdminFPEnroll = false;
    state = STATE_ADMIN_MODE;
    showAdminModeScreen();
    return;
  }

  if (pendingAdminFPEnroll) {
    // Replacing the admin fingerprint - free the old template slot first, if any.
    if (adminFingerprintID >= 0) finger.deleteModel(adminFingerprintID);
  } else {
    // Re-enrolling an existing student - free their old template slot first, if any.
    int sIdx = findStudentByMatric(pendingEnrollMatric);
    if (sIdx >= 0 && students[sIdx].fingerprintID >= 0) {
      finger.deleteModel(students[sIdx].fingerprintID);
      students[sIdx].fingerprintID = -1;
    }
  }

  enrollAssignedID = findNextFingerprintID();
  if (enrollAssignedID < 0) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("FINGERPRINT STORE");
    lcd.setCursor(0,1); lcd.print("FULL - CANNOT ENROLL");
    delay(1500);
    pendingAdminFPEnroll = false;
    pendingEnrollMatric = "";
    pendingEnrollName = "";
    state = STATE_ADMIN_MODE;
    showAdminModeScreen();
    return;
  }
  state = STATE_FP_ENROLL_PLACE1;
  stateEnteredAt = millis();
  lcd.clear();
  lcd.setCursor(0,0); lcd.print("ENROLL FINGER");
  lcd.setCursor(0,1); lcd.print(pendingAdminFPEnroll ? "(ADMIN)" : pendingEnrollName);
  lcd.setCursor(0,2); lcd.print("Place Finger");
  lcd.setCursor(0,3); lcd.print("A=Cancel");
}

void handleEnrollFingerprintPoll() {
  if (state == STATE_FP_ENROLL_PLACE1) {
    int p = finger.getImage();
    if (p == FINGERPRINT_NOFINGER) return;
    if (p != FINGERPRINT_OK) return; // keep trying silently on transient read glitches
    p = finger.image2Tz(1);
    if (p != FINGERPRINT_OK) {
      lcd.setCursor(0,2); lcd.print("Read error, retry  ");
      return;
    }
    state = STATE_FP_ENROLL_REMOVE;
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("ENROLL FINGER");
    lcd.setCursor(0,2); lcd.print("Remove Finger");
    stateEnteredAt = millis();
  } else if (state == STATE_FP_ENROLL_PLACE2) {
    int p = finger.getImage();
    if (p == FINGERPRINT_NOFINGER) return;
    if (p != FINGERPRINT_OK) return;
    p = finger.image2Tz(2);
    if (p != FINGERPRINT_OK) {
      lcd.setCursor(0,2); lcd.print("Read error, retry  ");
      return;
    }
    p = finger.createModel();
    if (p != FINGERPRINT_OK) {
      lcd.clear();
      lcd.setCursor(0,0); lcd.print("FINGERS DID NOT");
      lcd.setCursor(0,1); lcd.print("MATCH - RESTART");
      delay(1400);
      pendingAdminFPEnroll = false;
      pendingEnrollMatric = "";
      pendingEnrollName = "";
      state = STATE_ADMIN_MODE;
      showAdminModeScreen();
      return;
    }
    p = finger.storeModel(enrollAssignedID);
    if (p != FINGERPRINT_OK) {
      lcd.clear();
      lcd.setCursor(0,0); lcd.print("FP STORE FAILED");
      delay(1200);
      pendingAdminFPEnroll = false;
      pendingEnrollMatric = "";
      pendingEnrollName = "";
      state = STATE_ADMIN_MODE;
      showAdminModeScreen();
      return;
    }

    awaitFingerLift = true; // don't let the still-resting finger get picked up as an attendance scan

    if (pendingAdminFPEnroll) {
      adminFingerprintID = enrollAssignedID;
      saveAdmin();
      resultLine1 = "ADMIN FINGERPRINT";
      resultLine2 = "SET SUCCESSFULLY";
      resultLine3 = "ID: " + String(enrollAssignedID);
      resultLine4 = "";
      pendingAdminFPEnroll = false;
    } else {
      // associate with student
      int sIdx = findStudentByMatric(pendingEnrollMatric);
      if (sIdx >= 0) {
        students[sIdx].fingerprintID = enrollAssignedID;
        students[sIdx].synced = false;
        saveStudents();
      }
      resultLine1 = "ENROLLED SUCCESSFULLY";
      resultLine2 = pendingEnrollName;
      resultLine3 = pendingEnrollMatric;
      resultLine4 = "ID: " + String(enrollAssignedID);
      pendingEnrollMatric = "";
      pendingEnrollName = "";
    }

    state = STATE_FP_ENROLL_RESULT;
    msgUntil = millis() + MSG_DISPLAY_MS + 800; // a little longer so it's easy to read/confirm

    lcd.clear();
    lcd.setCursor(0,0); lcd.print(resultLine1);
    lcd.setCursor(0,1); lcd.print(resultLine2);
    lcd.setCursor(0,2); lcd.print(resultLine3);
    lcd.setCursor(0,3); lcd.print(resultLine4);
  }
}

void handleEnrollRemovePoll() {
  int p = finger.getImage();
  if (p == FINGERPRINT_NOFINGER) {
    state = STATE_FP_ENROLL_PLACE2;
    stateEnteredAt = millis();
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("ENROLL FINGER");
    lcd.setCursor(0,2); lcd.print("Place Again");
    lcd.setCursor(0,3); lcd.print("A=Cancel");
  }
  // still on finger: keep waiting
}

// ============================================================================
// SECTION 12: DATABASE HELPERS (search / validation)
// ============================================================================
int findStudentByMatric(const String &m) {
  for (uint8_t i = 0; i < studentCount; i++) {
    if (students[i].active && String(students[i].matric) == m) return i;
  }
  return -1;
}

int findStudentByFingerprint(int id) {
  for (uint8_t i = 0; i < studentCount; i++) {
    if (students[i].active && students[i].fingerprintID == id) return i;
  }
  return -1;
}

int findCourseIndex(const String &code) {
  for (uint8_t i = 0; i < courseCount; i++) {
    if (courses[i].active && String(courses[i].code) == code) return i;
  }
  return -1;
}

int findNextFingerprintID() {
  for (int id = 1; id <= FP_CAPACITY; id++) {
    bool used = false;
    for (uint8_t i = 0; i < studentCount; i++) {
      if (students[i].active && students[i].fingerprintID == id) { used = true; break; }
    }
    if (id == adminFingerprintID) used = true;
    if (!used) return id;
  }
  return -1;
}

bool studentHasCourse(Student &s, const String &courseCode) {
  String c1 = String(s.courses);
  String c2 = String(s.carryover);
  String needle = courseCode;
  // check semicolon-delimited membership in both fields
  String combined = c1 + ";" + c2 + ";";
  String token = ";" + needle + ";";
  String hay = ";" + combined;
  return hay.indexOf(token) >= 0;
}

// Exact, token-bounded membership check for a single ';'-joined list (e.g. "EEE101;EEE203").
// Using a plain indexOf() on the raw list would false-positive when one code is a substring
// of another (e.g. "MTH101" inside "MTH1010") - this pads both sides with ';' delimiters
// so only a full token match counts.
bool listContainsCode(const String &semicolonList, const String &code) {
  String hay = ";" + semicolonList + ";";
  String token = ";" + code + ";";
  return hay.indexOf(token) >= 0;
}

bool isValidMatric(const String &m) {
  if (m.length() != MATRIC_LEN) return false;
  if (m.charAt(0) != 'U') return false;
  for (int i = 1; i <= 4; i++) if (!isDigit(m.charAt(i))) return false;
  if (m.charAt(5) != '/') return false;
  for (int i = 6; i < 13; i++) if (!isDigit(m.charAt(i))) return false;
  return true;
}

bool isValidPin(const String &p) {
  if (p.length() != PIN_LEN) return false;
  for (uint8_t i = 0; i < p.length(); i++) if (!isDigit(p.charAt(i))) return false;
  return true;
}

// ============================================================================
// SECTION 13: RTC FORMATTING HELPERS
// ============================================================================
String nowTimeStr() {
  if (!hw_rtcOK) return "--:--:--";
  DateTime n = rtc.now();
  char buf[9];
  snprintf(buf, sizeof(buf), "%02d:%02d:%02d", n.hour(), n.minute(), n.second());
  return String(buf);
}

String nowDateStr() {
  if (!hw_rtcOK) return "--/--/----";
  DateTime n = rtc.now();
  char buf[11];
  snprintf(buf, sizeof(buf), "%02d/%02d/%04d", n.day(), n.month(), n.year());
  return String(buf);
}

String nowDayName() {
  if (!hw_rtcOK) return "Unknown";
  DateTime n = rtc.now();
  return String(DAY_NAMES[n.dayOfTheWeek()]);
}

String nowShortDateHeader() {
  if (!hw_rtcOK) return "--- -- --- --:--:--";
  DateTime n = rtc.now();
  const char* shortDay = DAY_NAMES[n.dayOfTheWeek()];
  const char* months[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
  char buf[24];
  char d3[4]; strncpy(d3, shortDay, 3); d3[3] = 0;
  snprintf(buf, sizeof(buf), "%s %02d %s %02d:%02d:%02d", d3, n.day(), months[n.month()-1], n.hour(), n.minute(), n.second());
  return String(buf);
}

// Punctuality classification: first 25% of the session duration = EARLY,
// everything from 25% onward = LATE. (E.g. a 2-hour class: first 30 min = EARLY,
// 30 min onward = LATE.) Falls back to "ON TIME" if duration can't be computed.
String classifyPunctuality(Session &sess) {
  if (!hw_rtcOK) return "ON TIME";
  int sh = String(sess.startTime).substring(0,2).toInt();
  int sm = String(sess.startTime).substring(3,5).toInt();
  int eh = String(sess.endTime).substring(0,2).toInt();
  int em = String(sess.endTime).substring(3,5).toInt();
  int startMin = sh * 60 + sm;
  int endMin = eh * 60 + em;
  int totalDuration = endMin - startMin;
  if (totalDuration <= 0) return "ON TIME";

  DateTime n = rtc.now();
  int nowMin = n.hour() * 60 + n.minute();
  int elapsed = nowMin - startMin;
  if (elapsed < 0) elapsed = 0;

  float pct = (elapsed * 100.0f) / totalDuration;
  return (pct <= 25.0f) ? "EARLY" : "LATE";
}

// ============================================================================
// SECTION 14: SESSION LIFECYCLE
// ============================================================================
int getActiveSessionIndex() {
  int impromptuIdx = -1, scheduledIdx = -1;
  for (uint16_t i = 0; i < sessionCount; i++) {
    if (!sessions[i].used) continue;
    if (sessions[i].status == SESS_ACTIVE) {
      if (sessions[i].type == SESS_IMPROMPTU && impromptuIdx < 0) impromptuIdx = i;
      else if (scheduledIdx < 0) scheduledIdx = i;
    }
  }
  if (impromptuIdx >= 0) return impromptuIdx;
  return scheduledIdx;
}

bool timeInRange(const String &cur, const String &start, const String &end) {
  return cur >= start && cur < end;
}

void updateSessions() {
  DateTime n = rtc.now();
  int dow = n.dayOfTheWeek();
  char curBuf[6];
  snprintf(curBuf, sizeof(curBuf), "%02d:%02d", n.hour(), n.minute());
  String curTime = String(curBuf);
  String today = nowDateStr();
  String todayDay = String(DAY_NAMES[dow]);

  // 1) auto-create scheduled sessions from timetable
  for (uint8_t i = 0; i < timetableCount; i++) {
    if (!timetable[i].active) continue;
    if (timetable[i].day != dow) continue;
    if (!timeInRange(curTime, String(timetable[i].startTime), String(timetable[i].endTime))) continue;

    bool exists = false;
    for (uint16_t j = 0; j < sessionCount; j++) {
      if (!sessions[j].used) continue;
      if (sessions[j].type == SESS_SCHEDULED &&
          String(sessions[j].date) == today &&
          String(sessions[j].course) == String(timetable[i].course) &&
          String(sessions[j].startTime) == String(timetable[i].startTime)) {
        exists = true; break;
      }
    }
    if (!exists && sessionCount < MAX_SESSIONS) {
      Session s;
      s.id = sessionIdCounter++;
      strncpy(s.course, timetable[i].course, sizeof(s.course)-1); s.course[sizeof(s.course)-1]=0;
      strncpy(s.date, today.c_str(), sizeof(s.date)-1); s.date[sizeof(s.date)-1]=0;
      strncpy(s.day, todayDay.c_str(), sizeof(s.day)-1); s.day[sizeof(s.day)-1]=0;
      strncpy(s.startTime, timetable[i].startTime, sizeof(s.startTime)-1); s.startTime[sizeof(s.startTime)-1]=0;
      strncpy(s.endTime, timetable[i].endTime, sizeof(s.endTime)-1); s.endTime[sizeof(s.endTime)-1]=0;
      s.type = SESS_SCHEDULED;
      s.status = SESS_ACTIVE;
      s.used = true;
      s.synced = false;
      sessions[sessionCount++] = s;
      saveSessions();
    }
  }

  // 2) expire sessions whose end time has passed
  bool changed = false;
  for (uint16_t j = 0; j < sessionCount; j++) {
    if (!sessions[j].used) continue;
    if (sessions[j].status == SESS_ACTIVE && String(sessions[j].date) == today &&
        curTime >= String(sessions[j].endTime)) {
      sessions[j].status = SESS_ENDED;
      sessions[j].synced = false;
      changed = true;
    }
    // sessions from a previous date that were never closed (e.g. power loss) - close them too
    if (sessions[j].status == SESS_ACTIVE && String(sessions[j].date) != today) {
      sessions[j].status = SESS_ENDED;
      sessions[j].synced = false;
      changed = true;
    }
  }
  if (changed) saveSessions();
}

// ============================================================================
// SECTION 15: LCD HELPERS
// ============================================================================
void lcdClearLine(int row) {
  lcd.setCursor(0, row);
  lcd.print("                    "); // 20 spaces
}

void lcdPrint(int row, int col, const String &s) {
  lcd.setCursor(col, row);
  lcd.print(s);
}

void goHome() {
  state = STATE_HOME;
  stateEnteredAt = millis();
  fpFailCount = 0;
  showHomeScreen(true);
}

void showHomeScreen(bool force) {
  static String lastLine3 = "";
  if (force) {
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("ATTENDANCE SYSTEM");
    lastLine3 = "";
  }
  lcdClearLine(1);
  lcdPrint(1, 0, nowShortDateHeader());

  int sessIdx = getActiveSessionIndex();
  String line3;
  if (sessIdx >= 0) {
    line3 = String(sessions[sessIdx].course) + " (" + String(sessions[sessIdx].startTime) +
            "-" + String(sessions[sessIdx].endTime) + ")";
  } else {
    line3 = "NO ACTIVE SESSION";
  }
  if (line3 != lastLine3 || force) {
    lcdClearLine(2);
    lcdPrint(2, 0, line3);
    lastLine3 = line3;
  }

  if (force) {
    lcd.setCursor(0,3);
    lcd.print(hw_fpOK ? ">> Place Finger <<" : "FP SENSOR OFFLINE");
  }
}

// ============================================================================
// SECTION 16: INDICATORS (LED / BUZZER) - non-blocking
// Success: GREEN LED flashes once + ONE short beep.
// Failure: RED LED flashes 3 times, buzzer stays SILENT (no beep at all).
// ============================================================================
void indicateSuccess() {
  Serial.println("[INDICATOR] indicateSuccess() called -> GREEN HIGH, BUZZER HIGH");
  // cancel any leftover failure indication so success is always clean
  redFlashesLeft = 0;
  digitalWrite(LED_RED_PIN, LOW);

  digitalWrite(LED_GREEN_PIN, HIGH);
  greenOffAt = millis() + 500;   // one visible flash
  digitalWrite(BUZZER_PIN, HIGH);
  buzzerOffAt = millis() + 120;  // ONE short beep only
  Serial.printf("[INDICATOR]   pin %d (GREEN) now reads: %d | pin %d (BUZZER) now reads: %d\n",
                LED_GREEN_PIN, digitalRead(LED_GREEN_PIN), BUZZER_PIN, digitalRead(BUZZER_PIN));
}

void indicateFailure() {
  Serial.println("[INDICATOR] indicateFailure() called -> RED HIGH (synchronous)");
  // cancel any leftover success indication so failure is always clean
  digitalWrite(LED_GREEN_PIN, LOW);
  greenOffAt = 0;
  digitalWrite(BUZZER_PIN, LOW);
  buzzerOffAt = 0;

  // Fire the FIRST flash synchronously, right now - don't just schedule it for the next
  // loop() tick. Every caller of indicateFailure() is immediately followed by a blocking
  // delay() (for the LCD message), which meant the scheduled flash never got a chance to
  // execute until AFTER that delay - visually it looked like "nothing happened". Turning
  // the LED on here, immediately, guarantees it's lit the instant this function returns,
  // regardless of what the caller does next.
  digitalWrite(LED_RED_PIN, HIGH);
  redState = true;
  redFlashesLeft = 5;   // 1 synchronous ON (above) + 5 more scheduled toggles = 3 full flashes
  redNextToggle = millis() + 150;
  Serial.printf("[INDICATOR]   pin %d (RED) now reads: %d\n", LED_RED_PIN, digitalRead(LED_RED_PIN));
}

void updateIndicators() {
  unsigned long now = millis();

  if (greenOffAt && now >= greenOffAt) {
    digitalWrite(LED_GREEN_PIN, LOW);
    greenOffAt = 0;
  }
  if (buzzerOffAt && now >= buzzerOffAt) {
    digitalWrite(BUZZER_PIN, LOW);
    buzzerOffAt = 0;
  }
  if (redFlashesLeft > 0 && now >= redNextToggle) {
    redState = !redState;
    digitalWrite(LED_RED_PIN, redState ? HIGH : LOW);
    Serial.printf("[INDICATOR]   scheduled RED toggle -> %s (pin now reads %d), %d toggle(s) left\n",
                  redState ? "HIGH" : "LOW", digitalRead(LED_RED_PIN), redFlashesLeft - 1);
    redFlashesLeft--;
    redNextToggle = now + 150;
    if (redFlashesLeft == 0) digitalWrite(LED_RED_PIN, LOW);
  }
}

// ============================================================================
// SECTION 17: SD PERSISTENCE
// ============================================================================
int splitCSV(const String &line, String *out, int maxOut) {
  int count = 0, start = 0;
  while (count < maxOut) {
    int idx = line.indexOf(',', start);
    if (idx == -1) {
      out[count++] = line.substring(start);
      break;
    } else {
      out[count++] = line.substring(start, idx);
      start = idx + 1;
    }
  }
  return count;
}

void loadAllData() {
  xSemaphoreTakeRecursive(sdMutex, portMAX_DELAY);

  // ---- Students ----
  studentCount = 0;
  if (SD.exists(STUDENTS_FILE)) {
    File f = SD.open(STUDENTS_FILE, FILE_READ);
    if (f) {
      while (f.available() && studentCount < MAX_STUDENTS) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) continue;
        String fld[8];
        int n = splitCSV(line, fld, 8);
        if (n < 7) continue;
        Student &s = students[studentCount];
        strncpy(s.matric, fld[0].c_str(), sizeof(s.matric)-1); s.matric[sizeof(s.matric)-1]=0;
        strncpy(s.name, fld[1].c_str(), sizeof(s.name)-1); s.name[sizeof(s.name)-1]=0;
        s.level = fld[2].toInt();
        s.fingerprintID = fld[3].toInt();
        strncpy(s.pin, fld[4].c_str(), sizeof(s.pin)-1); s.pin[sizeof(s.pin)-1]=0;
        strncpy(s.courses, fld[5].c_str(), sizeof(s.courses)-1); s.courses[sizeof(s.courses)-1]=0;
        strncpy(s.carryover, fld[6].c_str(), sizeof(s.carryover)-1); s.carryover[sizeof(s.carryover)-1]=0;
        s.active = true;
        s.synced = (n >= 8) ? (fld[7] == "Y") : false; // old files (no synced column) count as unsynced
        studentCount++;
      }
      f.close();
    }
  }

  // ---- Courses ----
  courseCount = 0;
  if (SD.exists(COURSES_FILE)) {
    File f = SD.open(COURSES_FILE, FILE_READ);
    if (f) {
      while (f.available() && courseCount < MAX_COURSES) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) continue;
        String fld[3];
        int n = splitCSV(line, fld, 3);
        if (n < 2) continue;
        strncpy(courses[courseCount].code, fld[0].c_str(), sizeof(courses[courseCount].code)-1);
        courses[courseCount].code[sizeof(courses[courseCount].code)-1]=0;
        courses[courseCount].level = fld[1].toInt();
        courses[courseCount].active = true;
        courses[courseCount].synced = (n >= 3) ? (fld[2] == "Y") : false;
        courseCount++;
      }
      f.close();
    }
  }

  // ---- Timetable ----
  timetableCount = 0;
  if (SD.exists(TIMETABLE_FILE)) {
    File f = SD.open(TIMETABLE_FILE, FILE_READ);
    if (f) {
      while (f.available() && timetableCount < MAX_TIMETABLE) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) continue;
        String fld[5];
        int n = splitCSV(line, fld, 5);
        if (n < 4) continue;
        timetable[timetableCount].day = fld[0].toInt();
        strncpy(timetable[timetableCount].startTime, fld[1].c_str(), 5); timetable[timetableCount].startTime[5]=0;
        strncpy(timetable[timetableCount].endTime, fld[2].c_str(), 5); timetable[timetableCount].endTime[5]=0;
        strncpy(timetable[timetableCount].course, fld[3].c_str(), sizeof(timetable[timetableCount].course)-1);
        timetable[timetableCount].course[sizeof(timetable[timetableCount].course)-1]=0;
        timetable[timetableCount].active = true;
        timetable[timetableCount].synced = (n >= 5) ? (fld[4] == "Y") : false;
        timetableCount++;
      }
      f.close();
    }
  }

  // ---- Sessions ----
  sessionCount = 0;
  sessionIdCounter = 1;
  if (SD.exists(SESSIONS_FILE)) {
    File f = SD.open(SESSIONS_FILE, FILE_READ);
    if (f) {
      while (f.available() && sessionCount < MAX_SESSIONS) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) continue;
        String fld[9];
        int n = splitCSV(line, fld, 9);
        if (n < 8) continue;
        Session &s = sessions[sessionCount];
        s.id = fld[0].toInt();
        strncpy(s.course, fld[1].c_str(), sizeof(s.course)-1); s.course[sizeof(s.course)-1]=0;
        strncpy(s.date, fld[2].c_str(), sizeof(s.date)-1); s.date[sizeof(s.date)-1]=0;
        strncpy(s.day, fld[3].c_str(), sizeof(s.day)-1); s.day[sizeof(s.day)-1]=0;
        strncpy(s.startTime, fld[4].c_str(), 5); s.startTime[5]=0;
        strncpy(s.endTime, fld[5].c_str(), 5); s.endTime[5]=0;
        s.type = (SessionType)fld[6].toInt();
        s.status = (SessionStatus)fld[7].toInt();
        s.used = true;
        s.synced = (n >= 9) ? (fld[8] == "Y") : false;
        if (s.id >= sessionIdCounter) sessionIdCounter = s.id + 1;
        sessionCount++;
      }
      f.close();
    }
  }

  // ---- Admin ----
  if (SD.exists(ADMIN_FILE)) {
    File f = SD.open(ADMIN_FILE, FILE_READ);
    if (f) {
      String line = f.readStringUntil('\n');
      line.trim();
      String fld[2];
      int n = splitCSV(line, fld, 2);
      if (n >= 1 && fld[0].length() == PIN_LEN) strncpy(adminPin, fld[0].c_str(), PIN_LEN);
      if (n >= 2) adminFingerprintID = fld[1].toInt();
      f.close();
    }
  } else {
    saveAdmin(); // persist the default so it's visible/editable on the card
  }

  // ---- Wi-Fi Station config ----
  if (SD.exists(WIFI_CONFIG_FILE)) {
    File f = SD.open(WIFI_CONFIG_FILE, FILE_READ);
    if (f) {
      String line = f.readStringUntil('\n');
      line.trim();
      String fld[2];
      int n = splitCSV(line, fld, 2);
      if (n >= 1) { strncpy(staSSID, fld[0].c_str(), sizeof(staSSID)-1); staSSID[sizeof(staSSID)-1]=0; }
      if (n >= 2) { strncpy(staPassword, fld[1].c_str(), sizeof(staPassword)-1); staPassword[sizeof(staPassword)-1]=0; }
      f.close();
      staConfigured = (strlen(staSSID) > 0);
    }
  }

  // ---- Supabase config ----
  if (SD.exists(SUPABASE_CONFIG_FILE)) {
    File f = SD.open(SUPABASE_CONFIG_FILE, FILE_READ);
    if (f) {
      String line = f.readStringUntil('\n');
      line.trim();
      String fld[2];
      int n = splitCSV(line, fld, 2);
      if (n >= 1) { strncpy(supabaseUrl, fld[0].c_str(), sizeof(supabaseUrl)-1); supabaseUrl[sizeof(supabaseUrl)-1]=0; }
      if (n >= 2) { strncpy(supabaseServiceKey, fld[1].c_str(), sizeof(supabaseServiceKey)-1); supabaseServiceKey[sizeof(supabaseServiceKey)-1]=0; }
      f.close();
      supabaseConfigured = (strlen(supabaseUrl) > 0 && strlen(supabaseServiceKey) > 0);
    }
  }

  xSemaphoreGiveRecursive(sdMutex);
}

bool rewriteFile(const char *path, const String &content) {
  if (!hw_sdOK) return false;
  xSemaphoreTakeRecursive(sdMutex, portMAX_DELAY);
  if (SD.exists(path)) SD.remove(path);
  File f = SD.open(path, FILE_WRITE);
  if (!f) {
    Serial.printf("[SD] ERROR: could not open %s for write\n", path);
    xSemaphoreGiveRecursive(sdMutex);
    return false;
  }
  f.print(content);
  f.close();
  xSemaphoreGiveRecursive(sdMutex);
  return true;
}

bool saveStudents() {
  String out = "";
  for (uint8_t i = 0; i < studentCount; i++) {
    if (!students[i].active) continue;
    out += String(students[i].matric) + "," + String(students[i].name) + "," +
           String(students[i].level) + "," + String(students[i].fingerprintID) + "," +
           String(students[i].pin) + "," + String(students[i].courses) + "," +
           String(students[i].carryover) + "," + (students[i].synced ? "Y" : "N") + "\n";
  }
  return rewriteFile(STUDENTS_FILE, out);
}

bool saveCourses() {
  String out = "";
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    out += String(courses[i].code) + "," + String(courses[i].level) + "," +
           (courses[i].synced ? "Y" : "N") + "\n";
  }
  return rewriteFile(COURSES_FILE, out);
}

bool saveTimetable() {
  String out = "";
  for (uint8_t i = 0; i < timetableCount; i++) {
    if (!timetable[i].active) continue;
    out += String(timetable[i].day) + "," + String(timetable[i].startTime) + "," +
           String(timetable[i].endTime) + "," + String(timetable[i].course) + "," +
           (timetable[i].synced ? "Y" : "N") + "\n";
  }
  return rewriteFile(TIMETABLE_FILE, out);
}

bool saveSessions() {
  String out = "";
  for (uint16_t i = 0; i < sessionCount; i++) {
    if (!sessions[i].used) continue;
    out += String(sessions[i].id) + "," + String(sessions[i].course) + "," +
           String(sessions[i].date) + "," + String(sessions[i].day) + "," +
           String(sessions[i].startTime) + "," + String(sessions[i].endTime) + "," +
           String((int)sessions[i].type) + "," + String((int)sessions[i].status) + "," +
           (sessions[i].synced ? "Y" : "N") + "\n";
  }
  return rewriteFile(SESSIONS_FILE, out);
}

bool saveAdmin() {
  String out = String(adminPin) + "," + String(adminFingerprintID) + "\n";
  return rewriteFile(ADMIN_FILE, out);
}

bool saveWifiConfig() {
  String out = String(staSSID) + "," + String(staPassword) + "\n";
  return rewriteFile(WIFI_CONFIG_FILE, out);
}

bool saveSupabaseConfig() {
  String out = String(supabaseUrl) + "," + String(supabaseServiceKey) + "\n";
  return rewriteFile(SUPABASE_CONFIG_FILE, out);
}

bool appendAttendance(uint16_t sessionId, const String &date, const String &day,
                       const String &course, const String &matric, const String &name,
                       const String &method, const String &timestamp, const String &status) {
  if (!hw_sdOK) return false;
  xSemaphoreTakeRecursive(sdMutex, portMAX_DELAY);
  File f = SD.open(ATTENDANCE_FILE, FILE_APPEND);
  if (!f) { xSemaphoreGiveRecursive(sdMutex); return false; }
  f.print(String(sessionId)); f.print(",");
  f.print(date); f.print(",");
  f.print(day); f.print(",");
  f.print(course); f.print(",");
  f.print(matric); f.print(",");
  f.print(name); f.print(",");
  f.print(method); f.print(",");
  f.print(timestamp); f.print(",");
  f.print(status); f.print(",");
  f.println("N"); // synced flag - the Supabase sync task flips matching rows to "Y"
  f.close();
  xSemaphoreGiveRecursive(sdMutex);

  // Nudge the sync task to push this new record immediately rather than waiting for
  // its next periodic scan - this is what makes the dashboard feel "live".
  if (supabaseSyncTaskHandle) xTaskNotifyGive(supabaseSyncTaskHandle);
  return true;
}

bool isDuplicateAttendance(uint16_t sessionId, const String &matric) {
  if (!hw_sdOK || !SD.exists(ATTENDANCE_FILE)) return false;
  xSemaphoreTakeRecursive(sdMutex, portMAX_DELAY);
  File f = SD.open(ATTENDANCE_FILE, FILE_READ);
  if (!f) { xSemaphoreGiveRecursive(sdMutex); return false; }
  bool dup = false;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    String fld[9];
    int n = splitCSV(line, fld, 9);
    if (n < 5) continue;
    if ((uint16_t)fld[0].toInt() == sessionId && fld[4] == matric) { dup = true; break; }
  }
  f.close();
  xSemaphoreGiveRecursive(sdMutex);
  return dup;
}

// ============================================================================
// SECTION 18: WI-FI ACCESS POINT CONTROL
// ============================================================================
// Local admin hotspot (AP). If Wi-Fi Station (internet) is configured/connected, this
// switches to AP_STA mode so the local panel and Supabase sync run at the same time -
// starting the AP never interrupts internet sync, and vice versa.
void startAP() {
  if (apActive) return; // already running - do not restart
  WiFi.mode(staConfigured ? WIFI_AP_STA : WIFI_AP);
  bool ok = WiFi.softAP(WIFI_AP_SSID, WIFI_AP_PASS);
  if (ok) {
    apActive = true;
    setupWebServer();
    server.begin();
    Serial.print("[WIFI] AP started. IP: ");
    Serial.println(WiFi.softAPIP());
  } else {
    apActive = false;
    Serial.println("[WIFI] AP FAILED TO START.");
  }
}

// Turning the local hotspot off only drops the AP interface. If Wi-Fi Station is
// configured, STA keeps running (or keeps trying to connect) so Supabase sync is
// completely unaffected by whether an admin happens to be using the local panel.
void stopAP() {
  if (!apActive) return;
  server.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(staConfigured ? WIFI_STA : WIFI_OFF);
  apActive = false;
  Serial.println("[WIFI] AP stopped (admin mode deactivated).");
}

// Called once from setup() and then periodically from the Supabase sync task.
// Non-blocking: WiFi.begin() kicks off the connection attempt and returns immediately;
// actual connection happens in the background and is checked via WiFi.status().
void maintainStaConnection() {
  if (!staConfigured) { staConnected = false; return; }

  wl_status_t st = WiFi.status();
  if (st == WL_CONNECTED) {
    staConnected = true;
    return;
  }
  staConnected = false;

  // Only re-issue WiFi.begin() every ~15s so we're not hammering a reconnect attempt
  static unsigned long lastAttempt = 0;
  unsigned long now = millis();
  if (now - lastAttempt < 15000) return;
  lastAttempt = now;

  Serial.println("[WIFI-STA] Attempting to connect to configured network...");
  WiFi.mode(apActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.begin(staSSID, staPassword);
}

// ============================================================================
// SECTION 18B: SUPABASE SYNC
// ----------------------------------------------------------------------------
// Everything here runs on a SEPARATE FreeRTOS task (see supabaseSyncTask, pinned
// to core 0) so a slow/unavailable network connection can NEVER stall the main
// loop (core 1) - keypad, fingerprint, and the local web panel stay responsive
// regardless of internet state. The device is fully offline-first: every write
// happens to SD first and is marked synced=false; this module's only job is to
// notice unsynced rows and push them whenever Wi-Fi + Supabase are reachable,
// retrying indefinitely (and surviving reboots, since "synced" is persisted).
// ============================================================================

String urlEncodeSimple(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (isalnum((unsigned char)c) || c=='-' || c=='_' || c=='.' || c=='~') out += c;
    else {
      char buf[4];
      snprintf(buf, sizeof(buf), "%%%02X", (unsigned char)c);
      out += buf;
    }
  }
  return out;
}

struct PendingDelete { char table[16]; char filter[96]; bool used; };
#define MAX_PENDING_DELETES 10
PendingDelete pendingDeletes[MAX_PENDING_DELETES];

// filterQuery is a pre-built PostgREST filter, e.g. "matric_no=eq.U2021%2F1234567"
// or a composite one like "day=eq.1&start_time=eq.08%3A00&course_code=eq.EEE501".
void queueSupabaseDelete(const char* table, const String& filterQuery) {
  for (int i = 0; i < MAX_PENDING_DELETES; i++) {
    if (!pendingDeletes[i].used) {
      strncpy(pendingDeletes[i].table, table, sizeof(pendingDeletes[i].table)-1);
      strncpy(pendingDeletes[i].filter, filterQuery.c_str(), sizeof(pendingDeletes[i].filter)-1);
      pendingDeletes[i].used = true;
      break;
    }
  }
  if (supabaseSyncTaskHandle) xTaskNotifyGive(supabaseSyncTaskHandle);
}

// Generic upsert: POST a JSON object (or array, for batched attendance) to a Supabase
// table, using Postgres's ON CONFLICT ... DO UPDATE behaviour via PostgREST's
// "resolution=merge-duplicates" + "on_conflict" combo. Uses the service_role key -
// this function must NEVER be reachable from anything the browser dashboard runs.
bool supabaseUpsert(const char* table, const String& jsonBody, const char* onConflictCols) {
  if (!supabaseConfigured) { Serial.println("[SUPABASE] Skipped: not configured."); return false; }
  if (!staConnected) { Serial.println("[SUPABASE] Skipped: Wi-Fi Station not connected."); return false; }

  WiFiClientSecure client;
  // NOTE: setInsecure() skips TLS certificate validation. This is a deliberate,
  // documented trade-off for project simplicity (Supabase can rotate certs, and
  // pinning a cert can silently break sync later). The data involved is attendance
  // records, not credentials - PINs are never sent to Supabase. For a stronger
  // guarantee, replace this with a proper CA certificate bundle.
  client.setInsecure();

  HTTPClient http;
  String url = String(supabaseUrl) + "/rest/v1/" + table + "?on_conflict=" + onConflictCols;
  if (!http.begin(client, url)) {
    Serial.printf("[SUPABASE] http.begin() FAILED for URL: %s\n", url.c_str());
    Serial.println("[SUPABASE] This usually means the Project URL is malformed - check it "
                    "starts with https:// and matches Project Settings > API exactly.");
    return false;
  }
  http.setTimeout(8000);
  http.addHeader("apikey", supabaseServiceKey);
  http.addHeader("Authorization", String("Bearer ") + supabaseServiceKey);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Prefer", "resolution=merge-duplicates,return=minimal");

  int code = http.POST(jsonBody);
  bool ok = (code >= 200 && code < 300);

  if (!ok) {
    String body = http.getString(); // PostgREST error responses are JSON and say exactly what's wrong
    Serial.println("========== [SUPABASE] UPSERT FAILED ==========");
    Serial.printf("  Table       : %s\n", table);
    Serial.printf("  URL         : %s\n", url.c_str());
    Serial.printf("  HTTP code   : %d", code);
    if (code < 0) Serial.printf("   (%s)", http.errorToString(code).c_str());
    Serial.println();
    Serial.printf("  Response    : %s\n", body.c_str());
    Serial.printf("  Key length  : %d chars (service_role keys are typically 200+ chars)\n", (int)strlen(supabaseServiceKey));
    Serial.println("================================================");
  }

  http.end();
  supabaseLastSyncOK = ok;
  lastSyncAttemptMs = millis();
  return ok;
}

bool supabaseDelete(const char* table, const String& filterQuery) {
  if (!supabaseConfigured || !staConnected) return false;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String(supabaseUrl) + "/rest/v1/" + table + "?" + filterQuery;
  if (!http.begin(client, url)) return false;
  http.setTimeout(6000);
  http.addHeader("apikey", supabaseServiceKey);
  http.addHeader("Authorization", String("Bearer ") + supabaseServiceKey);
  int code = http.sendRequest("DELETE");
  bool ok = (code >= 200 && code < 300);
  if (!ok) Serial.printf("[SUPABASE] Delete on %s failed, HTTP %d: %s\n", table, code, http.getString().c_str());
  http.end();
  return ok;
}

void processPendingDeletes() {
  for (int i = 0; i < MAX_PENDING_DELETES; i++) {
    if (!pendingDeletes[i].used) continue;
    if (supabaseDelete(pendingDeletes[i].table, pendingDeletes[i].filter)) {
      pendingDeletes[i].used = false;
    }
  }
}

void syncPendingCourses() {
  bool changed = false;
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active || courses[i].synced) continue;
    StaticJsonDocument<128> doc;
    doc["code"] = courses[i].code;
    doc["level"] = courses[i].level;
    String body; serializeJson(doc, body);
    if (supabaseUpsert("courses", body, "code")) { courses[i].synced = true; changed = true; }
  }
  if (changed) saveCourses();
}

void syncPendingTimetable() {
  bool changed = false;
  for (uint8_t i = 0; i < timetableCount; i++) {
    if (!timetable[i].active || timetable[i].synced) continue;
    StaticJsonDocument<256> doc;
    doc["day"] = timetable[i].day;
    doc["start_time"] = timetable[i].startTime;
    doc["end_time"] = timetable[i].endTime;
    doc["course_code"] = timetable[i].course;
    String body; serializeJson(doc, body);
    if (supabaseUpsert("timetable", body, "day,start_time,course_code")) { timetable[i].synced = true; changed = true; }
  }
  if (changed) saveTimetable();
}

void syncPendingStudents() {
  bool changed = false;
  for (uint8_t i = 0; i < studentCount; i++) {
    if (!students[i].active || students[i].synced) continue;
    StaticJsonDocument<512> doc;
    doc["matric_no"] = students[i].matric;
    doc["name"] = students[i].name;
    doc["level"] = students[i].level;
    if (students[i].fingerprintID >= 0) doc["fingerprint_id"] = students[i].fingerprintID;
    else doc["fingerprint_id"] = nullptr;
    doc["courses"] = students[i].courses;
    doc["carryover"] = students[i].carryover;
    // PIN is intentionally NEVER included here - it must never leave the device.
    String body; serializeJson(doc, body);
    if (supabaseUpsert("students", body, "matric_no")) { students[i].synced = true; changed = true; }
  }
  if (changed) saveStudents();
}

void syncPendingSessions() {
  bool changed = false;
  for (uint16_t i = 0; i < sessionCount; i++) {
    if (!sessions[i].used || sessions[i].synced) continue;
    StaticJsonDocument<384> doc;
    doc["device_session_id"] = sessions[i].id;
    doc["course_code"] = sessions[i].course;
    doc["session_date"] = sessions[i].date;
    doc["day"] = sessions[i].day;
    doc["start_time"] = sessions[i].startTime;
    doc["end_time"] = sessions[i].endTime;
    doc["type"] = sessionTypeName(sessions[i].type);
    doc["status"] = sessionStatusName(sessions[i].status);
    String body; serializeJson(doc, body);
    if (supabaseUpsert("sessions", body, "device_session_id")) { sessions[i].synced = true; changed = true; }
  }
  if (changed) saveSessions();
}

// Syncs up to maxBatch pending attendance rows in ONE Supabase call (bulk upsert),
// then rewrites ATTENDANCE.csv once marking all of them synced. Batching (instead of
// one HTTP request + one file rewrite per row) keeps this efficient even if the
// device was offline for a while and built up a backlog. Returns how many were synced.
int syncPendingAttendanceBatch(int maxBatch) {
  if (!hw_sdOK || !supabaseConfigured || !staConnected) return 0;
  if (!SD.exists(ATTENDANCE_FILE)) return 0;

  xSemaphoreTakeRecursive(sdMutex, portMAX_DELAY);
  File f = SD.open(ATTENDANCE_FILE, FILE_READ);
  if (!f) { xSemaphoreGiveRecursive(sdMutex); return 0; }

  std::vector<String> lines;
  std::vector<int> pendingIdx;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    lines.push_back(line);
    if ((int)pendingIdx.size() < maxBatch && line.endsWith(",N")) {
      pendingIdx.push_back((int)lines.size() - 1);
    }
  }
  f.close();
  xSemaphoreGiveRecursive(sdMutex);

  if (pendingIdx.empty()) return 0;

  DynamicJsonDocument doc(6144);
  JsonArray arr = doc.to<JsonArray>();
  for (int idx : pendingIdx) {
    String tmp[10];
    splitCSV(lines[idx], tmp, 10);
    JsonObject o = arr.createNestedObject();
    o["device_session_id"] = tmp[0].toInt();
    o["attendance_date"] = tmp[1];
    o["day"] = tmp[2];
    o["course_code"] = tmp[3];
    o["matric_no"] = tmp[4];
    o["student_name"] = tmp[5];
    o["method"] = tmp[6];
    o["attendance_time"] = tmp[7];
    o["punctuality"] = tmp[8];
  }
  String body;
  serializeJson(doc, body);

  if (!supabaseUpsert("attendance", body, "device_session_id,matric_no")) return 0;

  for (int idx : pendingIdx) {
    String tmp[10];
    splitCSV(lines[idx], tmp, 10);
    lines[idx] = tmp[0] + "," + tmp[1] + "," + tmp[2] + "," + tmp[3] + "," + tmp[4] + "," +
                 tmp[5] + "," + tmp[6] + "," + tmp[7] + "," + tmp[8] + ",Y";
  }
  String out;
  for (auto &l : lines) out += l + "\n";
  rewriteFile(ATTENDANCE_FILE, out);

  return (int)pendingIdx.size();
}

int countPendingAttendance() {
  if (!hw_sdOK || !SD.exists(ATTENDANCE_FILE)) return 0;
  xSemaphoreTakeRecursive(sdMutex, portMAX_DELAY);
  File f = SD.open(ATTENDANCE_FILE, FILE_READ);
  int count = 0;
  if (f) {
    while (f.available()) {
      String line = f.readStringUntil('\n');
      line.trim();
      if (line.endsWith(",N")) count++;
    }
    f.close();
  }
  xSemaphoreGiveRecursive(sdMutex);
  return count;
}

// Background task body. Runs forever on core 0. Wakes either every 8s, or immediately
// when notified (appendAttendance()/queueSupabaseDelete() do this) for near-instant sync.
void supabaseSyncTask(void *param) {
  maintainStaConnection(); // kick off the first connection attempt right away
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(8000));
    maintainStaConnection();

    Serial.printf("[SUPABASE] Sync cycle - Wi-Fi STA: %s | Supabase configured: %s\n",
                   staConnected ? "CONNECTED" : "NOT CONNECTED",
                   supabaseConfigured ? "YES" : "NO");

    if (staConnected && supabaseConfigured) {
      syncPendingCourses();
      syncPendingTimetable();
      syncPendingStudents();
      syncPendingSessions();
      processPendingDeletes();

      int totalSynced = 0, batch;
      do {
        batch = syncPendingAttendanceBatch(20);
        totalSynced += batch;
        vTaskDelay(pdMS_TO_TICKS(50));
      } while (batch > 0 && totalSynced < 200); // safety cap per wake cycle
    }

    int pending = 0;
    for (uint8_t i = 0; i < courseCount; i++) if (courses[i].active && !courses[i].synced) pending++;
    for (uint8_t i = 0; i < timetableCount; i++) if (timetable[i].active && !timetable[i].synced) pending++;
    for (uint8_t i = 0; i < studentCount; i++) if (students[i].active && !students[i].synced) pending++;
    for (uint16_t i = 0; i < sessionCount; i++) if (sessions[i].used && !sessions[i].synced) pending++;
    pending += countPendingAttendance();
    pendingSyncCount = pending;
  }
}

// ============================================================================
// SECTION 19: WEB ADMIN PANEL - HTML HELPERS
// ============================================================================
String esc(String s) {

  s.replace("&", "&amp;");
  s.replace("<", "&lt;");
  s.replace(">", "&gt;");
  s.replace("\"", "&quot;");
  return s;
}

const char *PAGE_CSS =
  "body{font-family:Arial,Helvetica,sans-serif;background:#f2f4f7;margin:0;padding:0;color:#222}"
  "header{background:#1e3a5f;color:#fff;padding:14px 16px}"
  "header h1{margin:0;font-size:18px}"
  "nav{background:#274b76;padding:8px 10px;display:flex;flex-wrap:wrap;gap:6px}"
  "nav a{color:#fff;text-decoration:none;font-size:13px;padding:6px 9px;border-radius:4px;background:#33608f}"
  "nav a:hover{background:#3f75ad}"
  ".wrap{padding:14px}"
  "table{width:100%;border-collapse:collapse;background:#fff;font-size:13px}"
  "th,td{border:1px solid #ccc;padding:6px 8px;text-align:left}"
  "th{background:#1e3a5f;color:#fff}"
  "form{background:#fff;padding:12px;border-radius:6px;margin-bottom:14px}"
  "label{display:block;margin-top:8px;font-size:13px;font-weight:bold}"
  "input[type=text],input[type=number],input[type=password],select{width:100%;padding:7px;margin-top:3px;box-sizing:border-box;font-size:14px}"
  "input[type=submit],.btn{background:#1e3a5f;color:#fff;border:none;padding:9px 14px;border-radius:4px;margin-top:10px;font-size:14px;cursor:pointer;text-decoration:none;display:inline-block}"
  ".btn-danger{background:#a83232}"
  ".btn-warn{background:#c47f0e}"
  ".card{background:#fff;padding:12px;border-radius:6px;margin-bottom:10px}"
  ".ok{color:#1a7a2e;font-weight:bold} .bad{color:#a83232;font-weight:bold}"
  ".msg{background:#fff9d6;border:1px solid #e0d27a;padding:8px;border-radius:4px;margin-bottom:10px;font-size:13px}"
  "@media(max-width:480px){nav a{font-size:12px;padding:5px 7px}}";

void sendHeader(const String &title) {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/html", "");
  server.sendContent("<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>");
  server.sendContent("<title>" + esc(title) + "</title><style>");
  server.sendContent(PAGE_CSS);
  server.sendContent("</style></head><body>");
  server.sendContent("<header><h1>Biometric Attendance - Admin Panel</h1></header>");
  server.sendContent("<nav>"
    "<a href='/'>Home</a>"
    "<a href='/students'>Students</a>"
    "<a href='/enrollment'>Enroll Student</a>"
    "<a href='/courses'>Courses</a>"
    "<a href='/timetable'>Timetable</a>"
    "<a href='/sessions'>Sessions</a>"
    "<a href='/attendance'>Attendance</a>"
    "<a href='/status'>Status</a>"
    "<a href='/adminsettings'>Admin Settings</a>"
    "<a href='/adminoff' class='btn-danger' style='background:#a83232;padding:6px 9px;border-radius:4px'>Turn Off Admin Mode</a>"
    "</nav><div class='wrap'>");
}

void sendFooter() {
  server.sendContent("</div></body></html>");
  server.sendContent("");
}

// ============================================================================
// SECTION 20: WEB ROUTES
// ============================================================================
void handleRoot() {
  sendHeader("Admin Home");
  server.sendContent("<div class='card'><h2>Welcome</h2>"
    "<p>Connected to <b>" WIFI_AP_SSID "</b>. This panel manages students, courses, "
    "the timetable, sessions and attendance while the device continues to accept "
    "fingerprint attendance normally.</p></div>");

  int sessIdx = getActiveSessionIndex();
  server.sendContent("<div class='card'><h3>Active Session</h3>");
  if (sessIdx >= 0) {
    server.sendContent("<p class='ok'>" + esc(String(sessions[sessIdx].course)) + " | " +
      esc(String(sessions[sessIdx].date)) + " " + esc(String(sessions[sessIdx].day)) + " | " +
      esc(String(sessions[sessIdx].startTime)) + "-" + esc(String(sessions[sessIdx].endTime)) + "</p>");
  } else {
    server.sendContent("<p class='bad'>No active session right now.</p>");
  }
  server.sendContent("</div>");

  server.sendContent("<div class='card'><h3>Quick Links</h3><p>"
    "<a class='btn' href='/enrollment'>Enroll Student</a> "
    "<a class='btn' href='/createsession'>Create Impromptu Session</a> "
    "<a class='btn' href='/attendance'>View Attendance</a></p></div>");
  sendFooter();
}

// ---- STUDENTS ----
// Returns a sorted list of ACTIVE student indices (insertion sort - fine for MAX_STUDENTS=50).
// key: "matric" | "name" | "level"
void getSortedStudentIndices(const String &key, uint8_t *outIdx, uint8_t &outCount) {
  outCount = 0;
  for (uint8_t i = 0; i < studentCount; i++) {
    if (students[i].active) outIdx[outCount++] = i;
  }
  for (uint8_t i = 1; i < outCount; i++) {
    uint8_t cur = outIdx[i];
    int j = i - 1;
    bool swap;
    while (j >= 0) {
      uint8_t a = outIdx[j];
      if (key == "level") {
        swap = students[a].level > students[cur].level;
      } else if (key == "name") {
        swap = String(students[a].name) > String(students[cur].name);
      } else { // "matric" default
        swap = String(students[a].matric) > String(students[cur].matric);
      }
      if (!swap) break;
      outIdx[j + 1] = outIdx[j];
      j--;
    }
    outIdx[j + 1] = cur;
  }
}

void handleStudents() {
  const int PAGE_SIZE = 20;
  String sortKey = server.arg("sort");
  if (sortKey != "name" && sortKey != "level") sortKey = "matric";
  int page = server.arg("page").toInt();
  if (page < 1) page = 1;

  sendHeader("Students");
  if (pendingEnrollMatric.length() > 0) {
    server.sendContent("<div class='msg'>Fingerprint capture in progress on the device for <b>" +
      esc(pendingEnrollName) + "</b> (" + esc(pendingEnrollMatric) + "). Go to the LCD and follow the prompts.</div>");
  }
  server.sendContent("<div class='card'><h2>Registered Students (" + String(studentCount) + "/" + String(MAX_STUDENTS) + ")</h2></div>");
  server.sendContent("<table><tr>"
    "<th><a href='/students?sort=matric' style='color:#fff'>Matric No</a></th>"
    "<th><a href='/students?sort=name' style='color:#fff'>Name</a></th>"
    "<th><a href='/students?sort=level' style='color:#fff'>Level</a></th>"
    "<th>FP ID</th><th>Courses</th><th>Carryover</th><th>Action</th></tr>");

  uint8_t order[MAX_STUDENTS];
  uint8_t orderCount = 0;
  getSortedStudentIndices(sortKey, order, orderCount);

  int totalPages = (orderCount == 0) ? 1 : ((orderCount + PAGE_SIZE - 1) / PAGE_SIZE);
  if (page > totalPages) page = totalPages;
  int startIdx = (page - 1) * PAGE_SIZE;
  int endIdx = min((int)orderCount, startIdx + PAGE_SIZE);

  for (int k = startIdx; k < endIdx; k++) {
    uint8_t i = order[k];
    String courseList = String(students[i].courses); courseList.replace(";", ", ");
    String coList = String(students[i].carryover); coList.replace(";", ", ");
    bool fpPending = (students[i].fingerprintID < 0);
    String fpStatus = fpPending ? "PENDING" : String(students[i].fingerprintID);
    server.sendContent("<tr><td>" + esc(String(students[i].matric)) + "</td><td>" + esc(String(students[i].name)) +
      "</td><td>" + String(students[i].level) + "</td><td>" + fpStatus + "</td><td>" + esc(courseList) +
      "</td><td>" + esc(coList) + "</td><td>");
    server.sendContent("<a class='btn' href='/editstudent?matric=" + esc(String(students[i].matric)) + "'>Edit</a> ");
    if (fpPending) {
      server.sendContent("<a class='btn' href='/startenroll?matric=" + esc(String(students[i].matric)) +
        "'>Enroll FP</a> ");
    } else {
      server.sendContent("<a class='btn btn-warn' href='/startenroll?matric=" + esc(String(students[i].matric)) +
        "' onclick=\"return confirm('Replace this student\\'s existing fingerprint?')\">Re-enroll FP</a> ");
    }
    server.sendContent("<a class='btn btn-danger' href='/deletestudent?matric=" +
      esc(String(students[i].matric)) + "' onclick=\"return confirm('Delete this student?')\">Delete</a></td></tr>");
  }
  server.sendContent("</table>");
  server.sendContent("<p style='margin-top:10px'><i>PINs are hidden here for security - open Edit to view/change a PIN.</i></p>");
  renderPager("/students", "&sort=" + sortKey, page, totalPages);
  sendFooter();
}

void handleStartEnroll() {
  String matric = server.arg("matric");

  int idx = findStudentByMatric(matric);
  if (idx >= 0) {
    // Works both for first-time enrollment (fingerprintID == -1) and re-enrollment
    // (fingerprintID already set) - beginFingerprintEnrollment() frees the old
    // template first in the re-enrollment case.
    pendingEnrollMatric = String(students[idx].matric);
    pendingEnrollName = String(students[idx].name);
  }
  server.sendHeader("Location", "/students");
  server.send(303);
}

void handleDeleteStudent() {
  String matric = server.arg("matric");
  int idx = findStudentByMatric(matric);
  if (idx >= 0) {
    if (hw_fpOK && students[idx].fingerprintID >= 0) {
      finger.deleteModel(students[idx].fingerprintID);
    }
    queueSupabaseDelete("students", "matric_no=eq." + urlEncodeSimple(matric));
    // compact array
    for (uint8_t i = idx; i < studentCount - 1; i++) students[i] = students[i+1];
    studentCount--;
    saveStudents();
  }
  server.sendHeader("Location", "/students");
  server.send(303);
}

// ---- ENROLLMENT ----
void handleEnrollmentForm() {
  sendHeader("Enroll Student");
  server.sendContent("<form method='POST' action='/enrollprocess'>");
  server.sendContent("<h2>New Student</h2>");
  server.sendContent("<label>Full Name</label><input type='text' name='name' required>");
  server.sendContent("<label>Matriculation No. (format U20YY/NNNNNNN - e.g. U2021/1234567, "
    "where 20YY is the admission year)</label>"
    "<input type='text' name='matric' maxlength='13' placeholder='U20YY/NNNNNNN' "
    "pattern='U[0-9]{4}/[0-9]{7}' title='Format: U20YY/NNNNNNN' required>");
  server.sendContent("<label>Level</label>"
    "<select name='level' id='levelSelect' onchange='filterCourses()' required>"
    "<option value=''>-- Select Level --</option>"
    "<option value='100'>100</option><option value='200'>200</option>"
    "<option value='300'>300</option><option value='400'>400</option>"
    "<option value='500'>500</option><option value='600'>600</option></select>");
  server.sendContent("<label>6-digit PIN</label><input type='text' name='pin' maxlength='6' required>");

  server.sendContent("<label>Courses (choose a level above to see relevant courses)</label>");
  server.sendContent("<div id='courseSection'>");
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    String code = String(courses[i].code);
    server.sendContent("<div class='courseItem' data-level='" + String(courses[i].level) + "' style='display:none'>"
      "<input type='checkbox' name='course_" + esc(code) + "' value='1' id='c" + String(i) + "'> "
      "<label style='display:inline' for='c" + String(i) + "'>" + esc(code) + " (Level " + String(courses[i].level) + ")</label></div>");
  }
  server.sendContent("</div>");

  server.sendContent("<label>Carryover?</label>"
    "<select name='carryover' onchange=\"document.getElementById('coBlock').style.display=(this.value=='YES')?'block':'none'\">"
    "<option value='NO'>NO</option><option value='YES'>YES</option></select>");

  server.sendContent("<div id='coBlock' style='display:none'><label>Carryover Courses (only levels below your selected level)</label>");
  server.sendContent("<div id='coSection'>");
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    String code = String(courses[i].code);
    server.sendContent("<div class='coItem' data-level='" + String(courses[i].level) + "' style='display:none'>"
      "<input type='checkbox' name='co_" + esc(code) + "' value='1' id='co" + String(i) + "'> "
      "<label style='display:inline' for='co" + String(i) + "'>" + esc(code) + " (Level " + String(courses[i].level) + ")</label></div>");
  }
  server.sendContent("</div></div>");

  server.sendContent("<input type='submit' value='Save &amp; Enroll Fingerprint'></form>");
  server.sendContent("<div class='msg'>After saving, the device LCD will automatically prompt for the "
    "student's fingerprint - no keypad press needed. Place the finger twice as shown, and the LCD will "
    "confirm with the student's name, matric number and assigned fingerprint ID.</div>");

  server.sendContent("<script>"
    "function filterCourses(){"
    "var lvl=document.getElementById('levelSelect').value;"
    "var lvlNum=parseInt(lvl)||0;"
    "var items=document.querySelectorAll('#courseSection .courseItem');"
    "for(var i=0;i<items.length;i++){"
    "items[i].style.display=(items[i].getAttribute('data-level')===lvl)?'block':'none';"
    "if(items[i].style.display==='none'){var cb=items[i].querySelector('input');if(cb)cb.checked=false;}"
    "}"
    "var co=document.querySelectorAll('#coSection .coItem');"
    "for(var j=0;j<co.length;j++){"
    "var coLvl=parseInt(co[j].getAttribute('data-level'))||0;"
    "var show=(lvlNum>0 && coLvl<lvlNum);"
    "co[j].style.display=show?'block':'none';"
    "if(!show){var cb2=co[j].querySelector('input');if(cb2)cb2.checked=false;}"
    "}"
    "}"
    "</script>");
  sendFooter();
}

void handleEnrollProcess() {
  String name = server.arg("name");
  String matric = server.arg("matric");
  String levelStr = server.arg("level");
  String pin = server.arg("pin");
  String carryoverFlag = server.arg("carryover");

  name.trim(); matric.trim(); pin.trim();

  String err = "";
  int levelVal = levelStr.toInt();
  if (name.length() == 0 || name.length() > 31) err = "Invalid name.";
  else if (!isValidMatric(matric)) err = "Invalid matric format. Must be U20YY/NNNNNNN.";
  else if (!isValidPin(pin)) err = "PIN must be exactly 6 digits.";
  else if (levelVal < 100 || levelVal > 600 || (levelVal % 100) != 0) err = "Please select a valid level (100-600).";
  else if (findStudentByMatric(matric) >= 0) err = "Duplicate matriculation number.";
  else if (studentCount >= MAX_STUDENTS) err = "Student storage is full.";

  if (err.length() > 0) {
    sendHeader("Enrollment Error");
    server.sendContent("<div class='msg bad'>" + esc(err) + "</div><p><a href='/enrollment'>Back</a></p>");
    sendFooter();
    return;
  }

  Student s;
  memset(&s, 0, sizeof(s));
  strncpy(s.matric, matric.c_str(), sizeof(s.matric)-1);
  strncpy(s.name, name.c_str(), sizeof(s.name)-1);
  s.level = (uint16_t)levelVal;
  s.fingerprintID = -1;
  strncpy(s.pin, pin.c_str(), sizeof(s.pin)-1);
  s.active = true;

  String courseCsv = "";
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    String code = String(courses[i].code);
    if (server.hasArg("course_" + code)) {
      if (courseCsv.length() > 0) courseCsv += ";";
      courseCsv += code;
    }
  }
  strncpy(s.courses, courseCsv.c_str(), sizeof(s.courses)-1);

  String coCsv = "";
  if (carryoverFlag == "YES") {
    for (uint8_t i = 0; i < courseCount; i++) {
      if (!courses[i].active) continue;
      if (courses[i].level >= (uint16_t)levelVal) continue; // server-side guard: carryover must be a lower level
      String code = String(courses[i].code);
      if (server.hasArg("co_" + code)) {
        if (coCsv.length() > 0) coCsv += ";";
        coCsv += code;
      }
    }
  }
  strncpy(s.carryover, coCsv.c_str(), sizeof(s.carryover)-1);

  students[studentCount++] = s;
  saveStudents();
  pendingEnrollMatric = matric; // device will automatically prompt fingerprint capture next
  pendingEnrollName = name;

  server.sendHeader("Location", "/students");
  server.send(303);
}

// ---- EDIT STUDENT ----
void handleEditStudentForm() {
  String matric = server.arg("matric");
  int idx = findStudentByMatric(matric);
  if (idx < 0) {
    sendHeader("Edit Student");
    server.sendContent("<div class='msg bad'>Student not found.</div><p><a href='/students'>Back</a></p>");
    sendFooter();
    return;
  }
  Student &s = students[idx];
  String curCourses = String(s.courses);   // ';' separated
  String curCarry = String(s.carryover);   // ';' separated

  sendHeader("Edit Student");
  server.sendContent("<form method='POST' action='/editstudentprocess'>");
  server.sendContent("<h2>Edit Student</h2>");
  server.sendContent("<input type='hidden' name='original_matric' value='" + esc(String(s.matric)) + "'>");
  server.sendContent("<label>Full Name</label><input type='text' name='name' value='" + esc(String(s.name)) + "' required>");
  server.sendContent("<label>Matriculation No. (format U20YY/NNNNNNN)</label>"
    "<input type='text' name='matric' maxlength='13' value='" + esc(String(s.matric)) + "' "
    "pattern='U[0-9]{4}/[0-9]{7}' title='Format: U20YY/NNNNNNN' required>");

  server.sendContent("<label>Level</label><select name='level' id='levelSelect' onchange='filterCourses()' required>");
  int levels[] = {100,200,300,400,500,600};
  for (int L : levels) {
    server.sendContent("<option value='" + String(L) + "'" + (s.level == (uint16_t)L ? " selected" : "") + ">" + String(L) + "</option>");
  }
  server.sendContent("</select>");

  server.sendContent("<label>6-digit PIN (visible for editing)</label>"
    "<input type='text' name='pin' maxlength='6' value='" + esc(String(s.pin)) + "' required>");

  server.sendContent("<label>Courses</label><div id='courseSection'>");
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    String code = String(courses[i].code);
    bool checked = listContainsCode(curCourses, code);
    server.sendContent("<div class='courseItem' data-level='" + String(courses[i].level) + "' style='display:none'>"
      "<input type='checkbox' name='course_" + esc(code) + "' value='1' id='c" + String(i) + "'" +
      (checked ? " checked" : "") + "> "
      "<label style='display:inline' for='c" + String(i) + "'>" + esc(code) + " (Level " + String(courses[i].level) + ")</label></div>");
  }
  server.sendContent("</div>");

  bool hasCarry = curCarry.length() > 0;
  server.sendContent("<label>Carryover?</label>"
    "<select name='carryover' onchange=\"document.getElementById('coBlock').style.display=(this.value=='YES')?'block':'none'\">"
    "<option value='NO'" + String(hasCarry ? "" : " selected") + ">NO</option>"
    "<option value='YES'" + String(hasCarry ? " selected" : "") + ">YES</option></select>");

  server.sendContent("<div id='coBlock' style='display:" + String(hasCarry ? "block" : "none") +
    "'><label>Carryover Courses (only levels below your selected level)</label><div id='coSection'>");
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    String code = String(courses[i].code);
    bool checked = listContainsCode(curCarry, code);
    server.sendContent("<div class='coItem' data-level='" + String(courses[i].level) + "' style='display:none'>"
      "<input type='checkbox' name='co_" + esc(code) + "' value='1' id='co" + String(i) + "'" +
      (checked ? " checked" : "") + "> "
      "<label style='display:inline' for='co" + String(i) + "'>" + esc(code) + " (Level " + String(courses[i].level) + ")</label></div>");
  }
  server.sendContent("</div></div>");

  server.sendContent("<input type='submit' value='Save Changes'></form>");
  server.sendContent("<p><i>Fingerprint is not changed here - use the \"Re-enroll FP\" link on the Students "
    "page if a fingerprint needs to be re-captured.</i></p>");

  // Same filtering logic as the enrollment page. Note function declarations are hoisted in JS,
  // so calling filterCourses() before its textual definition below is valid.
  server.sendContent("<script>"
    "filterCourses();"
    "function filterCourses(){"
    "var lvl=document.getElementById('levelSelect').value;"
    "var lvlNum=parseInt(lvl)||0;"
    "var items=document.querySelectorAll('#courseSection .courseItem');"
    "for(var i=0;i<items.length;i++){"
    "var show=(items[i].getAttribute('data-level')===lvl);"
    "items[i].style.display=show?'block':'none';"
    "if(!show){var cb=items[i].querySelector('input');if(cb)cb.checked=false;}"
    "}"
    "var co=document.querySelectorAll('#coSection .coItem');"
    "for(var j=0;j<co.length;j++){"
    "var coLvl=parseInt(co[j].getAttribute('data-level'))||0;"
    "var show2=(lvlNum>0 && coLvl<lvlNum);"
    "co[j].style.display=show2?'block':'none';"
    "if(!show2){var cb2=co[j].querySelector('input');if(cb2)cb2.checked=false;}"
    "}"
    "}"
    "</script>");
  sendFooter();
}

void handleEditStudentProcess() {
  String originalMatric = server.arg("original_matric");
  int idx = findStudentByMatric(originalMatric);
  if (idx < 0) {
    sendHeader("Edit Student");
    server.sendContent("<div class='msg bad'>Student not found.</div><p><a href='/students'>Back</a></p>");
    sendFooter();
    return;
  }

  String name = server.arg("name");
  String matric = server.arg("matric");
  String levelStr = server.arg("level");
  String pin = server.arg("pin");
  String carryoverFlag = server.arg("carryover");
  name.trim(); matric.trim(); pin.trim();

  int levelVal = levelStr.toInt();
  String err = "";
  if (name.length() == 0 || name.length() > 31) err = "Invalid name.";
  else if (!isValidMatric(matric)) err = "Invalid matric format. Must be U20YY/NNNNNNN.";
  else if (!isValidPin(pin)) err = "PIN must be exactly 6 digits.";
  else if (levelVal < 100 || levelVal > 600 || (levelVal % 100) != 0) err = "Please select a valid level (100-600).";
  else {
    int dupIdx = findStudentByMatric(matric);
    if (dupIdx >= 0 && dupIdx != idx) err = "That matriculation number belongs to another student.";
  }

  if (err.length() > 0) {
    sendHeader("Edit Student Error");
    server.sendContent("<div class='msg bad'>" + esc(err) + "</div><p><a href='/editstudent?matric=" +
      esc(originalMatric) + "'>Back</a></p>");
    sendFooter();
    return;
  }

  Student &s = students[idx];
  strncpy(s.matric, matric.c_str(), sizeof(s.matric)-1); s.matric[sizeof(s.matric)-1] = 0;
  strncpy(s.name, name.c_str(), sizeof(s.name)-1); s.name[sizeof(s.name)-1] = 0;
  s.level = (uint16_t)levelVal;
  strncpy(s.pin, pin.c_str(), sizeof(s.pin)-1); s.pin[sizeof(s.pin)-1] = 0;
  s.synced = false; // edited - needs re-push to Supabase
  // fingerprintID intentionally left untouched here

  String courseCsv = "";
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    String code = String(courses[i].code);
    if (server.hasArg("course_" + code)) {
      if (courseCsv.length() > 0) courseCsv += ";";
      courseCsv += code;
    }
  }
  strncpy(s.courses, courseCsv.c_str(), sizeof(s.courses)-1); s.courses[sizeof(s.courses)-1] = 0;

  String coCsv = "";
  if (carryoverFlag == "YES") {
    for (uint8_t i = 0; i < courseCount; i++) {
      if (!courses[i].active) continue;
      if (courses[i].level >= (uint16_t)levelVal) continue; // server-side guard
      String code = String(courses[i].code);
      if (server.hasArg("co_" + code)) {
        if (coCsv.length() > 0) coCsv += ";";
        coCsv += code;
      }
    }
  }
  strncpy(s.carryover, coCsv.c_str(), sizeof(s.carryover)-1); s.carryover[sizeof(s.carryover)-1] = 0;

  saveStudents();
  server.sendHeader("Location", "/students");
  server.send(303);
}

// ---- COURSES ----
void handleCourses() {
  sendHeader("Courses");
  server.sendContent("<form method='POST' action='/addcourse'><h2>Add Course</h2>"
    "<label>Course Code (max 11 characters)</label><input type='text' name='code' maxlength='11' required>"
    "<label>Level</label><select name='level' required>"
    "<option value=''>-- Select Level --</option>"
    "<option value='100'>100</option><option value='200'>200</option>"
    "<option value='300'>300</option><option value='400'>400</option>"
    "<option value='500'>500</option><option value='600'>600</option></select>"
    "<input type='submit' value='Add Course'></form>");

  server.sendContent("<table><tr><th>Code</th><th>Level</th><th>Action</th></tr>");
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    server.sendContent("<tr><td>" + esc(String(courses[i].code)) + "</td><td>" + String(courses[i].level) +
      "</td><td><a class='btn btn-danger' href='/deletecourse?code=" + esc(String(courses[i].code)) +
      "' onclick=\"return confirm('Delete this course?')\">Delete</a></td></tr>");
  }
  server.sendContent("</table>");
  sendFooter();
}

void handleAddCourse() {
  String code = server.arg("code");
  String levelStr = server.arg("level");
  code.trim(); code.toUpperCase();
  int levelVal = levelStr.toInt();

  String err = "";
  if (code.length() == 0) err = "Course code cannot be empty.";
  else if (code.length() > 11) err = "Course code is too long (max 11 characters).";
  else if (code.indexOf(';') >= 0 || code.indexOf(',') >= 0) err = "Course code cannot contain ';' or ','.";
  else if (levelVal < 100 || levelVal > 600 || (levelVal % 100) != 0) err = "Please select a valid level (100-600).";
  else if (findCourseIndex(code) >= 0) err = "Course already exists.";
  else if (courseCount >= MAX_COURSES) err = "Course storage is full.";

  if (err.length() > 0) {
    sendHeader("Course Error");
    server.sendContent("<div class='msg bad'>" + esc(err) + "</div><p><a href='/courses'>Back</a></p>");
    sendFooter();
    return;
  }

  strncpy(courses[courseCount].code, code.c_str(), sizeof(courses[courseCount].code)-1);
  courses[courseCount].code[sizeof(courses[courseCount].code)-1] = 0;
  courses[courseCount].level = (uint16_t)levelVal;
  courses[courseCount].active = true;
  courses[courseCount].synced = false;
  courseCount++;
  saveCourses();
  server.sendHeader("Location", "/courses");
  server.send(303);
}

void handleDeleteCourse() {
  String code = server.arg("code");
  int idx = findCourseIndex(code);
  if (idx >= 0) {
    queueSupabaseDelete("courses", "code=eq." + urlEncodeSimple(code));
    for (uint8_t i = idx; i < courseCount - 1; i++) courses[i] = courses[i+1];
    courseCount--;
    saveCourses();
  }
  server.sendHeader("Location", "/courses");
  server.send(303);
}

// ---- TIMETABLE ----
const char* dayOptionsHtml(uint8_t selected) {
  static String html;
  html = "";
  for (int d = 0; d < 7; d++) {
    html += "<option value='" + String(d) + "'" + (d == selected ? " selected" : "") + ">" + DAY_NAMES[d] + "</option>";
  }
  return html.c_str();
}

void handleTimetable() {
  sendHeader("Timetable");
  server.sendContent("<form method='POST' action='/addtimetable'><h2>Add Timetable Entry</h2>");
  server.sendContent("<label>Day</label><select name='day'>" + String(dayOptionsHtml(1)) + "</select>");
  server.sendContent("<label>Start (HH:MM)</label><input type='text' name='start' placeholder='08:00' maxlength='5' required>");
  server.sendContent("<label>End (HH:MM)</label><input type='text' name='end' placeholder='10:00' maxlength='5' required>");
  server.sendContent("<label>Course</label><select name='course'>");
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    server.sendContent("<option value='" + esc(String(courses[i].code)) + "'>" + esc(String(courses[i].code)) + "</option>");
  }
  server.sendContent("</select><input type='submit' value='Add Entry'></form>");

  server.sendContent("<table><tr><th>Day</th><th>Start</th><th>End</th><th>Course</th><th>Action</th></tr>");
  for (uint8_t i = 0; i < timetableCount; i++) {
    if (!timetable[i].active) continue;
    server.sendContent("<tr><td>" + String(DAY_NAMES[timetable[i].day]) + "</td><td>" + esc(String(timetable[i].startTime)) +
      "</td><td>" + esc(String(timetable[i].endTime)) + "</td><td>" + esc(String(timetable[i].course)) +
      "</td><td><a class='btn btn-danger' href='/deletetimetable?idx=" + String(i) +
      "' onclick=\"return confirm('Delete this slot?')\">Delete</a></td></tr>");
  }
  server.sendContent("</table>");
  sendFooter();
}

bool isValidHHMM(const String &t) {
  if (t.length() != 5) return false;
  if (!isDigit(t.charAt(0)) || !isDigit(t.charAt(1))) return false;
  if (t.charAt(2) != ':') return false;
  if (!isDigit(t.charAt(3)) || !isDigit(t.charAt(4))) return false;
  int hh = t.substring(0,2).toInt();
  int mm = t.substring(3,5).toInt();
  return hh >= 0 && hh < 24 && mm >= 0 && mm < 60;
}

void handleAddTimetable() {
  int day = server.arg("day").toInt();
  String start = server.arg("start");
  String end = server.arg("end");
  String course = server.arg("course");

  if (day < 0 || day > 6 || !isValidHHMM(start) || !isValidHHMM(end) || end <= start || findCourseIndex(course) < 0) {
    sendHeader("Timetable Error");
    server.sendContent("<div class='msg bad'>Invalid timetable entry (check day/time/course).</div><p><a href='/timetable'>Back</a></p>");
    sendFooter();
    return;
  }
  if (timetableCount >= MAX_TIMETABLE) {
    sendHeader("Timetable Error");
    server.sendContent("<div class='msg bad'>Timetable storage is full.</div><p><a href='/timetable'>Back</a></p>");
    sendFooter();
    return;
  }
  TimetableSlot t;
  t.day = day;
  strncpy(t.startTime, start.c_str(), 5); t.startTime[5]=0;
  strncpy(t.endTime, end.c_str(), 5); t.endTime[5]=0;
  strncpy(t.course, course.c_str(), sizeof(t.course)-1); t.course[sizeof(t.course)-1]=0;
  t.active = true;
  t.synced = false;
  timetable[timetableCount++] = t;
  saveTimetable();
  server.sendHeader("Location", "/timetable");
  server.send(303);
}

void handleDeleteTimetable() {
  int idx = server.arg("idx").toInt();
  if (idx >= 0 && idx < timetableCount) {
    String filter = "day=eq." + String(timetable[idx].day) +
                     "&start_time=eq." + urlEncodeSimple(String(timetable[idx].startTime)) +
                     "&course_code=eq." + urlEncodeSimple(String(timetable[idx].course));
    queueSupabaseDelete("timetable", filter);
    for (uint8_t i = idx; i < timetableCount - 1; i++) timetable[i] = timetable[i+1];
    timetableCount--;
    saveTimetable();
  }
  server.sendHeader("Location", "/timetable");
  server.send(303);
}

// ---- SESSIONS ----
const char* sessionTypeName(SessionType t) {
  switch (t) {
    case SESS_SCHEDULED: return "SCHEDULED";
    case SESS_IMPROMPTU: return "IMPROMPTU";
    case SESS_MAKEUP: return "MAKEUP";
    case SESS_TUTORIAL: return "TUTORIAL";
    case SESS_PRACTICAL: return "PRACTICAL";
    case SESS_SEMINAR: return "SEMINAR";
  }
  return "?";
}
const char* sessionStatusName(SessionStatus s) {
  switch (s) {
    case SESS_UPCOMING: return "UPCOMING";
    case SESS_ACTIVE: return "ACTIVE";
    case SESS_ENDED: return "ENDED";
  }
  return "?";
}

void handleSessions() {
  const int PAGE_SIZE = 20;
  int page = server.arg("page").toInt();
  if (page < 1) page = 1;

  // Build the list of active (used) session indices, newest-first, then slice for this page.
  std::vector<int> order;
  for (int i = sessionCount - 1; i >= 0; i--) {
    if (sessions[i].used) order.push_back(i);
  }
  int total = order.size();
  int totalPages = (total == 0) ? 1 : ((total + PAGE_SIZE - 1) / PAGE_SIZE);
  if (page > totalPages) page = totalPages;
  int startIdx = (page - 1) * PAGE_SIZE;
  int endIdx = min((int)order.size(), startIdx + PAGE_SIZE);

  sendHeader("Sessions");
  server.sendContent("<p><a class='btn' href='/createsession'>+ Create Impromptu Session</a></p>");
  server.sendContent("<table><tr><th>ID</th><th>Course</th><th>Date</th><th>Day</th><th>Start</th><th>End</th><th>Type</th><th>Status</th><th>Action</th></tr>");
  for (int k = startIdx; k < endIdx; k++) {
    int i = order[k];
    server.sendContent("<tr><td>" + String(sessions[i].id) + "</td><td>" + esc(String(sessions[i].course)) +
      "</td><td>" + esc(String(sessions[i].date)) + "</td><td>" + esc(String(sessions[i].day)) +
      "</td><td>" + esc(String(sessions[i].startTime)) + "</td><td>" + esc(String(sessions[i].endTime)) +
      "</td><td>" + sessionTypeName(sessions[i].type) + "</td><td>" + sessionStatusName(sessions[i].status) + "</td><td>");
    if (sessions[i].status == SESS_ACTIVE) {
      server.sendContent("<a class='btn btn-danger' href='/stopsession?id=" + String(sessions[i].id) +
        "' onclick=\"return confirm('Stop this session now? Attendance will close immediately.')\">Stop</a>");
    }
    server.sendContent("</td></tr>");
  }
  server.sendContent("</table>");
  renderPager("/sessions", "", page, totalPages);
  sendFooter();
}

void handleStopSession() {
  uint16_t id = (uint16_t)server.arg("id").toInt();
  for (uint16_t i = 0; i < sessionCount; i++) {
    if (sessions[i].used && sessions[i].id == id && sessions[i].status == SESS_ACTIVE) {
      sessions[i].status = SESS_ENDED;
      sessions[i].synced = false; // status changed - needs re-push to Supabase
      saveSessions();
      break;
    }
  }
  server.sendHeader("Location", "/sessions");
  server.send(303);
}

void handleCreateSessionForm() {
  sendHeader("Create Impromptu Session");
  server.sendContent("<form method='POST' action='/createsession'><h2>New Impromptu Session</h2>");
  server.sendContent("<label>Course</label><select name='course'>");
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    server.sendContent("<option value='" + esc(String(courses[i].code)) + "'>" + esc(String(courses[i].code)) + "</option>");
  }
  server.sendContent("</select>");
  server.sendContent("<label>Duration (minutes)</label><input type='number' name='minutes' min='5' max='480' value='60' required>");
  server.sendContent("<input type='submit' value='Create Session'></form>");
  sendFooter();
}

void handleCreateSessionSubmit() {
  String course = server.arg("course");
  int minutes = server.arg("minutes").toInt();
  if (findCourseIndex(course) < 0 || minutes <= 0) {
    sendHeader("Session Error");
    server.sendContent("<div class='msg bad'>Invalid course or duration.</div><p><a href='/sessions'>Back</a></p>");
    sendFooter();
    return;
  }
  if (!hw_rtcOK) {
    sendHeader("Session Error");
    server.sendContent("<div class='msg bad'>RTC unavailable - cannot timestamp a session.</div><p><a href='/sessions'>Back</a></p>");
    sendFooter();
    return;
  }
  if (sessionCount >= MAX_SESSIONS) {
    sendHeader("Session Error");
    server.sendContent("<div class='msg bad'>Session storage is full.</div><p><a href='/sessions'>Back</a></p>");
    sendFooter();
    return;
  }
  createImpromptuSession(course, minutes); // also updates the LCD; harmless while in admin mode
  server.sendHeader("Location", "/sessions");
  server.send(303);
}

// ---- ATTENDANCE ----
void renderPager(const String &basePath, const String &extraQuery, int page, int totalPages) {
  if (totalPages <= 1) return;
  server.sendContent("<div style='margin-top:12px;display:flex;gap:8px;align-items:center;justify-content:center'>");
  if (page > 1) {
    server.sendContent("<a class='btn' href='" + basePath + "?page=" + String(page - 1) + extraQuery + "'>&laquo; Prev</a>");
  }
  server.sendContent("<span>Page " + String(page) + " of " + String(totalPages) + "</span>");
  if (page < totalPages) {
    server.sendContent("<a class='btn' href='" + basePath + "?page=" + String(page + 1) + extraQuery + "'>Next Page &raquo;</a>");
  }
  server.sendContent("</div>");
}

void handleAttendance() {
  const int PAGE_SIZE = 25;
  String fDate = server.arg("date");
  String fCourse = server.arg("course");
  String fSessionId = server.arg("session");
  int page = server.arg("page").toInt();
  if (page < 1) page = 1;

  sendHeader("Attendance");
  server.sendContent("<form method='GET' action='/attendance'><h2>Filter</h2>");
  server.sendContent("<label>Date (DD/MM/YYYY)</label><input type='text' name='date' value='" + esc(fDate) + "' placeholder='19/08/2026'>");
  server.sendContent("<label>Course</label><select name='course'><option value=''>-- All --</option>");
  for (uint8_t i = 0; i < courseCount; i++) {
    if (!courses[i].active) continue;
    String code = String(courses[i].code);
    server.sendContent("<option value='" + esc(code) + "'" + (code == fCourse ? " selected" : "") + ">" + esc(code) + "</option>");
  }
  server.sendContent("</select>");
  server.sendContent("<label>Session ID (optional)</label><input type='text' name='session' value='" + esc(fSessionId) + "'>");
  server.sendContent("<input type='submit' value='Filter'></form>");

  if (!hw_sdOK || !SD.exists(ATTENDANCE_FILE)) {
    server.sendContent("<div class='msg'>No attendance records yet.</div>");
    sendFooter();
    return;
  }

  String extraQuery = "&date=" + esc(fDate) + "&course=" + esc(fCourse) + "&session=" + esc(fSessionId);

  // Pass 1: record the file OFFSET of every line that matches the filter (cheap - 4 bytes
  // per match, not the full line), so we can page/reverse without holding the whole file
  // in RAM. Newest-first means "last written" = highest offset = shown first.
  xSemaphoreTakeRecursive(sdMutex, portMAX_DELAY);
  std::vector<uint32_t> matchOffsets;
  File f = SD.open(ATTENDANCE_FILE, FILE_READ);
  if (f) {
    while (f.available()) {
      uint32_t lineStart = f.position();
      String line = f.readStringUntil('\n');
      line.trim();
      if (line.length() == 0) continue;
      String fld[9];
      int n = splitCSV(line, fld, 9);
      if (n < 9) continue;
      if (fDate.length() && fld[1] != fDate) continue;
      if (fCourse.length() && fld[3] != fCourse) continue;
      if (fSessionId.length() && fld[0] != fSessionId) continue;
      matchOffsets.push_back(lineStart);
    }
    f.close();
  }

  int total = matchOffsets.size();
  int totalPages = (total == 0) ? 1 : ((total + PAGE_SIZE - 1) / PAGE_SIZE);
  if (page > totalPages) page = totalPages;

  // Newest-first slice for this page
  int endIdx = total - (page - 1) * PAGE_SIZE;       // exclusive
  int startIdx = endIdx - PAGE_SIZE;
  if (endIdx > total) endIdx = total;
  if (startIdx < 0) startIdx = 0;

  server.sendContent("<table><tr><th>SessID</th><th>Date</th><th>Day</th><th>Course</th><th>Matric</th><th>Name</th><th>Method</th><th>Time</th><th>Status</th></tr>");
  int shown = 0;
  if (total > 0) {
    File f2 = SD.open(ATTENDANCE_FILE, FILE_READ);
    if (f2) {
      for (int i = endIdx - 1; i >= startIdx; i--) {  // reverse = newest first within the page
        f2.seek(matchOffsets[i]);
        String line = f2.readStringUntil('\n');
        line.trim();
        String fld[9];
        splitCSV(line, fld, 9);
        server.sendContent("<tr><td>" + esc(fld[0]) + "</td><td>" + esc(fld[1]) + "</td><td>" + esc(fld[2]) +
          "</td><td>" + esc(fld[3]) + "</td><td>" + esc(fld[4]) + "</td><td>" + esc(fld[5]) +
          "</td><td>" + esc(fld[6]) + "</td><td>" + esc(fld[7]) + "</td><td>" + esc(fld[8]) + "</td></tr>");
        shown++;
        if (shown % 10 == 0) server.sendContent(""); // encourage chunk flush
      }
      f2.close();
    }
  }
  xSemaphoreGiveRecursive(sdMutex);

  server.sendContent("</table>");
  if (shown == 0) server.sendContent("<p>No matching records.</p>");
  renderPager("/attendance", extraQuery, page, totalPages);
  sendFooter();
}

// ---- STATUS ----
void handleStatus() {
  sendHeader("System Status");
  server.sendContent("<div class='card'><h2>Hardware</h2><table>");
  server.sendContent("<tr><td>ESP32</td><td class='ok'>ONLINE</td></tr>");
  server.sendContent(String("<tr><td>RTC</td><td class='") + (hw_rtcOK ? "ok'>CONNECTED" : "bad'>NOT AVAILABLE") + "</td></tr>");
  server.sendContent(String("<tr><td>Fingerprint</td><td class='") + (hw_fpOK ? "ok'>CONNECTED" : "bad'>NOT AVAILABLE") + "</td></tr>");
  server.sendContent(String("<tr><td>SD Card</td><td class='") + (hw_sdOK ? "ok'>READY" : "bad'>NOT AVAILABLE") + "</td></tr>");
  server.sendContent("<tr><td>Local Admin Hotspot</td><td class='ok'>" + String(apActive ? ("ON (" + WiFi.softAPIP().toString() + ")") : "OFF") + "</td></tr>");
  server.sendContent(String("<tr><td>Internet Wi-Fi</td><td class='") +
    (staConnected ? ("ok'>CONNECTED (" + WiFi.localIP().toString() + ")") :
     (staConfigured ? "bad'>CONFIGURED, NOT CONNECTED" : "bad'>NOT CONFIGURED")) + "</td></tr>");
  server.sendContent(String("<tr><td>Supabase Sync</td><td class='") +
    (!supabaseConfigured ? "bad'>NOT CONFIGURED" : (supabaseLastSyncOK ? "ok'>OK" : "bad'>LAST ATTEMPT FAILED")) +
    " (" + String(pendingSyncCount) + " pending)</td></tr>");
  server.sendContent("</table></div>");

  server.sendContent("<div class='card'><h2>Data</h2><table>");
  server.sendContent("<tr><td>Students</td><td>" + String(studentCount) + " / " + String(MAX_STUDENTS) + "</td></tr>");
  server.sendContent("<tr><td>Courses</td><td>" + String(courseCount) + " / " + String(MAX_COURSES) + "</td></tr>");
  server.sendContent("<tr><td>Timetable Slots</td><td>" + String(timetableCount) + " / " + String(MAX_TIMETABLE) + "</td></tr>");
  server.sendContent("<tr><td>Sessions Stored</td><td>" + String(sessionCount) + " / " + String(MAX_SESSIONS) + "</td></tr>");
  int sessIdx = getActiveSessionIndex();
  server.sendContent("<tr><td>Active Session</td><td>" + (sessIdx >= 0 ? esc(String(sessions[sessIdx].course)) : String("None")) + "</td></tr>");
  server.sendContent("<tr><td>Free Heap</td><td>" + String(ESP.getFreeHeap()) + " bytes</td></tr>");
  server.sendContent("</table></div>");
  server.sendContent("<p><a class='btn' href='/adminsettings'>Configure Wi-Fi / Supabase</a></p>");
  sendFooter();
}

// ---- ADMIN SETTINGS (PIN change + admin fingerprint) ----
void handleAdminSettings() {
  sendHeader("Admin Settings");

  if (pendingAdminFPEnroll) {
    server.sendContent("<div class='msg'>Waiting for fingerprint capture on the device LCD - "
      "place the finger twice as prompted.</div>");
  }

  server.sendContent("<div class='card'><h2>Admin PIN</h2>"
    "<form method='POST' action='/changeadminpin'>"
    "<label>Current PIN</label><input type='text' name='current' maxlength='6' required>"
    "<label>New PIN (6 digits)</label><input type='text' name='newpin' maxlength='6' required>"
    "<label>Confirm New PIN</label><input type='text' name='confirm' maxlength='6' required>"
    "<input type='submit' value='Change PIN'></form></div>");

  server.sendContent("<div class='card'><h2>Admin Fingerprint</h2>");
  if (adminFingerprintID >= 0) {
    server.sendContent("<p class='ok'>Admin fingerprint is set (ID: " + String(adminFingerprintID) + ").</p>");
  } else {
    server.sendContent("<p class='bad'>No admin fingerprint set yet - PIN is the only way into Admin Mode.</p>");
  }
  server.sendContent("<p><a class='btn' href='/setadminfingerprint' "
    "onclick=\"return confirm('This will start fingerprint capture on the device. Continue?')\">" +
    String(adminFingerprintID >= 0 ? "Replace Admin Fingerprint" : "Set Admin Fingerprint") + "</a></p>"
    "<p><i>After clicking, go to the device LCD - it will automatically prompt you to place your "
    "finger twice, the same way student enrollment works.</i></p></div>");

  // ---- Wi-Fi Station (internet) ----
  server.sendContent("<div class='card'><h2>Internet Wi-Fi (for Supabase sync)</h2>"
    "<p>This is separate from the local admin hotspot (<b>" WIFI_AP_SSID "</b>) and can run "
    "at the same time as it. Enter your normal router/office Wi-Fi here so the device can "
    "reach the internet to sync attendance to Supabase.</p>");
  server.sendContent(String("<p>Status: ") + (staConfigured ? (staConnected ? "<span class='ok'>CONNECTED</span> (" + WiFi.localIP().toString() + ")" : "<span class='bad'>CONFIGURED, NOT CONNECTED</span>") : "<span class='bad'>NOT CONFIGURED</span>") + "</p>");
  server.sendContent("<form method='POST' action='/savewifi'>"
    "<label>Wi-Fi Network Name (SSID)</label><input type='text' name='ssid' maxlength='32' value='" + esc(String(staSSID)) + "'>"
    "<label>Wi-Fi Password</label><input type='text' name='password' maxlength='64' value='" + esc(String(staPassword)) + "'>"
    "<input type='submit' value='Save Wi-Fi Settings'></form></div>");

  // ---- Supabase ----
  server.sendContent("<div class='card'><h2>Supabase (cloud sync)</h2>"
    "<p>Paste your Supabase project's URL and <b>service_role</b> key here (Project Settings "
    "&gt; API in the Supabase dashboard). This key has full write access and is only ever "
    "used by the device - never put it in the browser dashboard.</p>");
  server.sendContent(String("<p>Status: ") + (supabaseConfigured ? "<span class='ok'>CONFIGURED</span>" : "<span class='bad'>NOT CONFIGURED</span>") +
    (supabaseConfigured ? String(" - last sync attempt ") + (supabaseLastSyncOK ? "<span class='ok'>OK</span>" : "<span class='bad'>FAILED</span>") : "") + "</p>");
  server.sendContent("<p>Pending records waiting to sync: <b>" + String(pendingSyncCount) + "</b></p>");
  server.sendContent("<form method='POST' action='/savesupabase'>"
    "<label>Supabase Project URL</label><input type='text' name='url' maxlength='127' "
    "placeholder='https://xxxxxxxx.supabase.co' value='" + esc(String(supabaseUrl)) + "'>"
    "<label>service_role Key</label><input type='text' name='key' maxlength='511' value='" + esc(String(supabaseServiceKey)) + "'>"
    "<input type='submit' value='Save Supabase Settings'></form></div>");

  sendFooter();
}

void handleSaveWifi() {
  String ssid = server.arg("ssid");
  String pass = server.arg("password");
  ssid.trim();
  strncpy(staSSID, ssid.c_str(), sizeof(staSSID)-1); staSSID[sizeof(staSSID)-1] = 0;
  strncpy(staPassword, pass.c_str(), sizeof(staPassword)-1); staPassword[sizeof(staPassword)-1] = 0;
  staConfigured = (strlen(staSSID) > 0);
  saveWifiConfig();
  if (supabaseSyncTaskHandle) xTaskNotifyGive(supabaseSyncTaskHandle); // reconnect now
  server.sendHeader("Location", "/adminsettings");
  server.send(303);
}

void handleSaveSupabase() {
  String url = server.arg("url");
  String key = server.arg("key");
  url.trim(); key.trim();
  while (url.endsWith("/")) url.remove(url.length()-1); // no trailing slash
  strncpy(supabaseUrl, url.c_str(), sizeof(supabaseUrl)-1); supabaseUrl[sizeof(supabaseUrl)-1] = 0;
  strncpy(supabaseServiceKey, key.c_str(), sizeof(supabaseServiceKey)-1); supabaseServiceKey[sizeof(supabaseServiceKey)-1] = 0;
  supabaseConfigured = (strlen(supabaseUrl) > 0 && strlen(supabaseServiceKey) > 0);
  saveSupabaseConfig();
  if (supabaseSyncTaskHandle) xTaskNotifyGive(supabaseSyncTaskHandle); // try syncing now
  server.sendHeader("Location", "/adminsettings");
  server.send(303);
}

void handleChangeAdminPin() {
  String cur = server.arg("current");
  String np = server.arg("newpin");
  String cf = server.arg("confirm");

  String err = "";
  if (cur != String(adminPin)) err = "Current PIN is incorrect.";
  else if (!isValidPin(np)) err = "New PIN must be exactly 6 digits.";
  else if (np != cf) err = "New PIN and confirmation do not match.";

  if (err.length() > 0) {
    sendHeader("Admin Settings");
    server.sendContent("<div class='msg bad'>" + esc(err) + "</div><p><a href='/adminsettings'>Back</a></p>");
    sendFooter();
    return;
  }

  strncpy(adminPin, np.c_str(), PIN_LEN);
  adminPin[PIN_LEN] = 0;
  saveAdmin();

  sendHeader("Admin Settings");
  server.sendContent("<div class='msg'>Admin PIN updated successfully.</div><p><a href='/adminsettings'>Back</a></p>");
  sendFooter();
}

void handleSetAdminFingerprint() {
  pendingAdminFPEnroll = true;
  server.sendHeader("Location", "/adminsettings");
  server.send(303);
}

// ---- ADMIN OFF ----
void handleAdminOff() {
  sendHeader("Admin Mode");
  server.sendContent("<div class='msg'>Admin mode will turn off now. The Wi-Fi hotspot and this web "
    "panel will disconnect in a couple of seconds. Fingerprint attendance keeps running on the device.</div>");
  sendFooter();
  adminOffRequested = true;
  adminOffAt = millis() + 1200; // let the response above actually reach the browser first
  // also return the device LCD to Home immediately
  if (state == STATE_ADMIN_MODE) goHome();
}

void handleNotFound() {
  server.send(404, "text/plain", "Not found");
}

void setupWebServer() {
  server.on("/", handleRoot);
  server.on("/students", handleStudents);
  server.on("/startenroll", handleStartEnroll);
  server.on("/deletestudent", handleDeleteStudent);
  server.on("/editstudent", HTTP_GET, handleEditStudentForm);
  server.on("/editstudentprocess", HTTP_POST, handleEditStudentProcess);
  server.on("/enrollment", HTTP_GET, handleEnrollmentForm);
  server.on("/enrollprocess", HTTP_POST, handleEnrollProcess);
  server.on("/courses", handleCourses);
  server.on("/addcourse", HTTP_POST, handleAddCourse);
  server.on("/deletecourse", handleDeleteCourse);
  server.on("/timetable", handleTimetable);
  server.on("/addtimetable", HTTP_POST, handleAddTimetable);
  server.on("/deletetimetable", handleDeleteTimetable);
  server.on("/sessions", handleSessions);
  server.on("/stopsession", handleStopSession);
  server.on("/createsession", HTTP_GET, handleCreateSessionForm);
  server.on("/createsession", HTTP_POST, handleCreateSessionSubmit);
  server.on("/attendance", handleAttendance);
  server.on("/status", handleStatus);
  server.on("/adminsettings", HTTP_GET, handleAdminSettings);
  server.on("/changeadminpin", HTTP_POST, handleChangeAdminPin);
  server.on("/setadminfingerprint", handleSetAdminFingerprint);
  server.on("/savewifi", HTTP_POST, handleSaveWifi);
  server.on("/savesupabase", HTTP_POST, handleSaveSupabase);
  server.on("/adminoff", handleAdminOff);
  server.onNotFound(handleNotFound);
}

// ============================================================================
// END OF FILE
// ============================================================================

