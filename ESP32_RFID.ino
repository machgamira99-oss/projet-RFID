/*
  ╔══════════════════════════════════════════════════════════╗
  ║   ESP32 Access Control v3 — Entry/Exit Buttons          ║
  ╚══════════════════════════════════════════════════════════╝
  Hardware:
    - ESP32
    - MFRC522 RFID (SPI)
    - 4×3 Keypad
    - Buzzer active-LOW (GPIO17) — rings on LOW, silent on HIGH
    - LCD 16×2 I2C (address 0x27, SDA=21, SCL=22)
    - ENTRY push-button → GPIO 39 (active LOW:  btn→GND, 10k→3V3)
    - EXIT  push-button → GPIO 36 (active HIGH: btn→3V3, 10k→GND)

  Libraries needed:
    - MFRC522
    - Keypad
    - LiquidCrystal_I2C  (by Frank de Brabander)
*/

#include <SPI.h>
#include <MFRC522.h>
#include <Keypad.h>
#include <WiFi.h>
#include <WebServer.h>
#include <time.h>
#include <EEPROM.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// ─── WiFi Config ─────────────────────────────────────────────
const char* ssid     = "Isra";
const char* password = "012345678988";

WebServer server(80);

// ─── NTP Config (UTC+1) ───────────────────────────────────────
const char* ntpServer      = "pool.ntp.org";
const long  gmtOffset      = 3600;
const int   daylightOffset = 0;

// ─── LCD ──────────────────────────────────────────────────────
LiquidCrystal_I2C lcd(0x27, 16, 2);

// ─── Pins ─────────────────────────────────────────────────────
#define SS_PIN        5
#define RST_PIN       4
#define BUZZER_PIN    17  // bare piezo — driven with tone()

#define BTN_ENTRY_PIN 34   // active LOW  (btn→GND, 10k→3V3)
#define BTN_EXIT_PIN  39   // active HIGH (btn→3V3, 10k→GND)

MFRC522 rfid(SS_PIN, RST_PIN);

// ─── EEPROM layout ────────────────────────────────────────────
#define EEPROM_SIZE  512
#define MAX_EMP      12
#define RECORD_SIZE  32
#define EMP_START    1

struct Employee {
  uint8_t type;    // 0=RFID, 1=PIN, 2=BOTH
  byte    uid[4];
  char    pin[6];
  char    name[17];
};

Employee employees[MAX_EMP];
int numEmployees = 0;

// ─── Mode tracking ───────────────────────────────────────────
enum AccessMode { MODE_NONE, MODE_ENTRY, MODE_EXIT };
AccessMode pendingMode = MODE_NONE;

// ─── Per-employee check-in timestamp ─────────────────────────
unsigned long checkInTime[MAX_EMP];

// ─── EEPROM Helpers ───────────────────────────────────────────
void saveEmployees() {
  EEPROM.write(0, (uint8_t)numEmployees);
  for (int i = 0; i < numEmployees; i++) {
    int base = EMP_START + i * RECORD_SIZE;
    EEPROM.write(base, employees[i].type);
    for (int b = 0; b < 4;  b++) EEPROM.write(base + 1  + b, employees[i].uid[b]);
    for (int b = 0; b < 6;  b++) EEPROM.write(base + 5  + b, employees[i].pin[b]);
    for (int b = 0; b < 17; b++) EEPROM.write(base + 11 + b, employees[i].name[b]);
  }
  EEPROM.commit();
}

void loadEmployees() {
  numEmployees = EEPROM.read(0);
  if (numEmployees > MAX_EMP || numEmployees < 0) numEmployees = 0;
  for (int i = 0; i < numEmployees; i++) {
    int base = EMP_START + i * RECORD_SIZE;
    employees[i].type = EEPROM.read(base);
    for (int b = 0; b < 4;  b++) employees[i].uid[b]  = EEPROM.read(base + 1  + b);
    for (int b = 0; b < 6;  b++) employees[i].pin[b]  = EEPROM.read(base + 5  + b);
    for (int b = 0; b < 17; b++) employees[i].name[b] = EEPROM.read(base + 11 + b);
    employees[i].pin[5]   = '\0';
    employees[i].name[16] = '\0';
    checkInTime[i] = 0;
  }
}

// ─── Keypad ───────────────────────────────────────────────────
const byte ROWS = 4;
const byte COLS = 3;

char keys[ROWS][COLS] = {
  {'1','2','3'},
  {'4','5','6'},
  {'7','8','9'},
  {'*','0','#'}
};

byte rowPins[ROWS] = {25, 13, 12, 26};
byte colPins[COLS] = {33, 14, 32};

Keypad keypad = Keypad(makeKeymap(keys), rowPins, colPins, ROWS, COLS);
String inputCode = "";

// ─── Dashboard State ──────────────────────────────────────────
String lastUID        = "—";
String lastRFIDName   = "—";
String lastRFIDResult = "—";
String lastPIN        = "—";
String lastPINName    = "—";
String lastPINResult  = "—";
String lastMethod     = "—";
String lastAccessMode = "—";

// ─── Access Log ───────────────────────────────────────────────
struct LogEntry {
  String time, method, name, result, detail, mode, duration;
};

const int MAX_LOG = 20;
LogEntry  accessLog[MAX_LOG];
int       logCount = 0;

// ─── Time ─────────────────────────────────────────────────────
String getRealTime() {
  struct tm ti;
  if (!getLocalTime(&ti)) return "??:??:??";
  char buf[9];
  snprintf(buf, sizeof(buf), "%02d:%02d:%02d", ti.tm_hour, ti.tm_min, ti.tm_sec);
  return String(buf);
}

unsigned long getEpoch() {
  struct tm ti;
  if (!getLocalTime(&ti)) return 0;
  return (unsigned long)mktime(&ti);
}

String formatDuration(unsigned long secs) {
  if (secs == 0) return "—";
  unsigned long h = secs / 3600;
  unsigned long m = (secs % 3600) / 60;
  unsigned long s = secs % 60;
  String r = "";
  if (h > 0) r += String(h) + "h ";
  if (m > 0 || h > 0) r += String(m) + "m ";
  r += String(s) + "s";
  return r;
}

// ─── Log ──────────────────────────────────────────────────────
void addLog(String method, String name, String result,
            String detail, String mode, String duration) {
  if (logCount >= MAX_LOG) {
    for (int i = 0; i < MAX_LOG - 1; i++) accessLog[i] = accessLog[i + 1];
    logCount = MAX_LOG - 1;
  }
  accessLog[logCount++] = { getRealTime(), method, name,
                             result, detail, mode, duration };
}

// ─── LCD ──────────────────────────────────────────────────────
void lcdShow(String line1, String line2 = "") {
  lcd.clear();
  lcd.setCursor(0, 0); lcd.print(line1.substring(0, 16));
  if (line2.length()) { lcd.setCursor(0, 1); lcd.print(line2.substring(0, 16)); }
}

// ─── Buzzer (bare piezo — use tone() for actual sound) ────────
// tone() generates a PWM square wave which a bare piezo needs.
// noTone() + pinMode INPUT stops any residual vibration.
void beep(int ms) {
  tone(BUZZER_PIN, 1000, ms);
  delay(ms + 10);
  noTone(BUZZER_PIN);
  pinMode(BUZZER_PIN, INPUT);  // float the pin — kills residual buzz
  delay(5);
  pinMode(BUZZER_PIN, OUTPUT); // ready for next beep
}

// ─── Find by UID / PIN ────────────────────────────────────────
int findCardIdx() {
  for (int i = 0; i < numEmployees; i++) {
    if (employees[i].type == 1) continue;
    if (rfid.uid.size != 4) continue;
    bool match = true;
    for (byte b = 0; b < 4; b++)
      if (rfid.uid.uidByte[b] != employees[i].uid[b]) { match = false; break; }
    if (match) return i;
  }
  return -1;
}

int findPINIdx(String code) {
  for (int i = 0; i < numEmployees; i++) {
    if (employees[i].type == 0) continue;
    if (code == String(employees[i].pin)) return i;
  }
  return -1;
}

// ─── Button polling (non-blocking, edge detection) ────────────
int lastEntryState = HIGH;  // GPIO34 idle = HIGH (pull-up)
int lastExitState  = LOW;   // GPIO39 idle = LOW  (pull-down)

void pollButtons() {
  int entryNow = digitalRead(BTN_ENTRY_PIN);
  int exitNow  = digitalRead(BTN_EXIT_PIN);

  // ENTRY: falling edge HIGH→LOW
  if (entryNow == LOW && lastEntryState == HIGH) {
    delay(30);
    if (digitalRead(BTN_ENTRY_PIN) == LOW) {
      pendingMode = MODE_ENTRY;
      Serial.println("ENTRY selected — scan card or enter PIN");
      lcdShow("ENTRY selected", "Scan card/PIN");
    }
  }

  // EXIT: rising edge LOW→HIGH
  if (exitNow == HIGH && lastExitState == LOW) {
    delay(30);
    if (digitalRead(BTN_EXIT_PIN) == HIGH) {
      pendingMode = MODE_EXIT;
      Serial.println("EXIT selected — scan card or enter PIN");
      lcdShow("EXIT selected", "Scan card/PIN");
    }
  }

  lastEntryState = entryNow;
  lastExitState  = exitNow;
}

// ─── Access logic ─────────────────────────────────────────────
void processAccess(bool granted, int empIdx, String method, String detail) {
  String empName = (empIdx >= 0) ? String(employees[empIdx].name) : "Unknown";

  // No direction selected yet
  if (pendingMode == MODE_NONE) {
    Serial.println("No mode — press ENTRY or EXIT first");
    lcdShow("Press ENTRY or", "EXIT first!");
    beep(100); delay(100); beep(100);
    delay(2000);
    lcdShow("Scan card or", "Enter PIN #");
    return;
  }

  // DENIED
  if (!granted) {
    String modeStr = (pendingMode == MODE_ENTRY) ? "ENTRY" : "EXIT";
    Serial.println(method + " DENIED — " + detail);
    lcdShow(method + ": DENIED", method == "PIN" ? "Wrong code" : "Unknown card");
    beep(800);
    addLog(method, empName, "DENIED", detail, modeStr, "—");
    if (method == "RFID") { lastRFIDName = empName; lastRFIDResult = "DENIED"; }
    else                  { lastPINName  = empName; lastPINResult  = "DENIED"; }
    pendingMode = MODE_NONE;
    delay(2000);
    lcdShow("Scan card or", "Enter PIN #");
    return;
  }

  // GRANTED
  String modeStr     = (pendingMode == MODE_ENTRY) ? "ENTRY" : "EXIT";
  String durationStr = "—";

  if (pendingMode == MODE_ENTRY) {
    if (empIdx >= 0) checkInTime[empIdx] = getEpoch();
    Serial.println("ENTRY GRANTED — " + empName);
    lcdShow("ENTRY GRANTED", empName);
    beep(200); delay(200); beep(200);
  } else {
    if (empIdx >= 0 && checkInTime[empIdx] > 0) {
      unsigned long elapsed = getEpoch() - checkInTime[empIdx];
      durationStr = formatDuration(elapsed);
      checkInTime[empIdx] = 0;
      Serial.println("EXIT GRANTED — " + empName + " | " + durationStr);
      lcdShow("EXIT GRANTED", durationStr);
    } else {
      Serial.println("EXIT GRANTED — " + empName + " (no check-in)");
      lcdShow("EXIT GRANTED", empName);
    }
    beep(200); delay(200); beep(200);
  }

  lastAccessMode = modeStr;
  if (method == "RFID") { lastRFIDName = empName; lastRFIDResult = "GRANTED"; }
  else                  { lastPINName  = empName; lastPINResult  = "GRANTED"; }

  addLog(method, empName, "GRANTED", detail, modeStr, durationStr);
  pendingMode = MODE_NONE;
  delay(2000);
  lcdShow("Scan card or", "Enter PIN #");
}

// ─── PIN Check ────────────────────────────────────────────────
void checkPIN() {
  lastMethod = "PIN";
  lastPIN    = inputCode;
  int idx    = findPINIdx(inputCode);
  processAccess(idx >= 0, idx, "PIN", inputCode);
  inputCode  = "";
}

// ─── URL Decode ───────────────────────────────────────────────
String urlDecode(String s) {
  String r = ""; char c;
  for (int i = 0; i < (int)s.length(); i++) {
    if (s[i] == '%' && i + 2 < (int)s.length()) {
      String h = s.substring(i + 1, i + 3);
      c = (char)strtol(h.c_str(), nullptr, 16);
      r += c; i += 2;
    } else if (s[i] == '+') r += ' ';
    else r += s[i];
  }
  return r;
}

// ─── Web: Add Employee ────────────────────────────────────────
void handleAdd() {
  if (numEmployees >= MAX_EMP) { server.send(200, "text/plain", "MAX"); return; }
  String name = urlDecode(server.arg("name"));
  String type = server.arg("type");
  String uid  = server.arg("uid");
  String pin  = server.arg("pin");

  Employee e; memset(&e, 0, sizeof(e));
  name.toCharArray(e.name, 17);
  if (type == "rfid")     e.type = 0;
  else if (type == "pin") e.type = 1;
  else                    e.type = 2;

  if (e.type != 1) {
    int byteIdx = 0; String seg = "";
    for (int i = 0; i <= (int)uid.length() && byteIdx < 4; i++) {
      char c = (i < (int)uid.length()) ? uid[i] : ':';
      if (c == ':' || c == ' ') {
        e.uid[byteIdx++] = (uint8_t)strtol(seg.c_str(), nullptr, 16); seg = "";
      } else seg += c;
    }
  }
  if (e.type != 0) pin.toCharArray(e.pin, 6);

  employees[numEmployees] = e;
  checkInTime[numEmployees] = 0;
  numEmployees++;
  saveEmployees();
  server.sendHeader("Location", "/"); server.send(303);
}

// ─── Web: Delete Employee ─────────────────────────────────────
void handleDelete() {
  int idx = server.arg("idx").toInt();
  if (idx >= 0 && idx < numEmployees) {
    for (int i = idx; i < numEmployees - 1; i++) {
      employees[i]   = employees[i + 1];
      checkInTime[i] = checkInTime[i + 1];
    }
    numEmployees--;
    saveEmployees();
  }
  server.sendHeader("Location", "/"); server.send(303);
}

// ─── UID to String ────────────────────────────────────────────
String uidStr(Employee& e) {
  if (e.type == 1) return "—";
  char buf[12];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X",
           e.uid[0], e.uid[1], e.uid[2], e.uid[3]);
  return String(buf);
}

String statusBadge(int i) {
  if (checkInTime[i] == 0)
    return "<span class='badge badge-out'>OUT</span>";
  unsigned long elapsed = getEpoch() - checkInTime[i];
  return "<span class='badge badge-in'>IN " + formatDuration(elapsed) + "</span>";
}

// ─── Web Dashboard (light theme) ─────────────────────────────
String buildPage() {
  int granted = 0, denied = 0;
  for (int i = 0; i < logCount; i++) {
    if (accessLog[i].result == "GRANTED") granted++; else denied++;
  }

  // Log rows
  String logRows = "";
  for (int i = logCount - 1; i >= 0; i--) {
    String bc = (accessLog[i].result == "GRANTED") ? "badge-in" : "badge-out";
    String mc = (accessLog[i].method == "RFID") ? "meth-rfid" : "meth-pin";
    String dc = (accessLog[i].mode == "ENTRY") ? "#1565c0" : "#6a1b9a";
    logRows += "<tr>";
    logRows += "<td class='t-gray'>" + accessLog[i].time + "</td>";
    logRows += "<td class='" + mc + "'>" + accessLog[i].method + "</td>";
    logRows += "<td class='t-dark'>" + accessLog[i].name + "</td>";
    logRows += "<td><span class='badge " + bc + "'>" + accessLog[i].result + "</span></td>";
    logRows += "<td style='color:" + dc + ";font-weight:600'>" + accessLog[i].mode + "</td>";
    logRows += "<td class='t-gray'>" + accessLog[i].duration + "</td>";
    logRows += "<td class='t-gray'>" + accessLog[i].detail + "</td>";
    logRows += "</tr>";
  }
  if (logRows == "")
    logRows = "<tr><td colspan='7' class='empty'>No events yet.</td></tr>";

  // Employee rows
  String empRows = "";
  for (int i = 0; i < numEmployees; i++) {
    String typeTxt = (employees[i].type == 0) ? "RFID"
                   : (employees[i].type == 1) ? "PIN" : "BOTH";
    empRows += "<tr>";
    empRows += "<td class='t-dark fw'>" + String(employees[i].name) + "</td>";
    empRows += "<td><span class='type-badge'>" + typeTxt + "</span></td>";
    empRows += "<td class='t-gray mono'>" + uidStr(employees[i]) + "</td>";
    empRows += "<td class='t-gray'>"
            + (employees[i].type != 0 ? String(employees[i].pin) : String("—")) + "</td>";
    empRows += "<td>" + statusBadge(i) + "</td>";
    empRows += "<td><a href='/delete?idx=" + String(i)
            + "' class='del-btn' onclick=\"return confirm('Delete "
            + String(employees[i].name) + "?')\">Delete</a></td>";
    empRows += "</tr>";
  }
  if (empRows == "")
    empRows = "<tr><td colspan='6' class='empty'>No employees stored yet.</td></tr>";

  String rfidBadge = (lastRFIDResult == "GRANTED") ? "badge-in"
                   : (lastRFIDResult == "DENIED")  ? "badge-out" : "badge-idle";
  String pinBadge  = (lastPINResult  == "GRANTED") ? "badge-in"
                   : (lastPINResult  == "DENIED")  ? "badge-out" : "badge-idle";

  unsigned long t = millis() / 1000;
  char upBuf[9];
  snprintf(upBuf, sizeof(upBuf), "%02d:%02d:%02d",
           (int)(t/3600), (int)((t%3600)/60), (int)(t%60));

  String h = "";
  h += "<!DOCTYPE html><html><head>";
  h += "<meta charset='UTF-8'>";
  h += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<meta http-equiv='refresh' content='5'>";
  h += "<title>Access Control</title>";
  h += "<style>";
  // ── Light theme ──
  h += "*{box-sizing:border-box;margin:0;padding:0}";
  h += "body{font-family:Arial,sans-serif;background:#f0f4f8;color:#1a2332;min-height:100vh;padding:16px}";
  h += "a{text-decoration:none}";
  // Header
  h += ".header{display:flex;align-items:center;justify-content:space-between;padding:14px 20px;background:#fff;border:1px solid #d0d9e4;border-radius:10px;margin-bottom:14px;box-shadow:0 1px 4px rgba(0,0,0,.06)}";
  h += ".logo{font-size:15px;font-weight:700;color:#1565c0;letter-spacing:1px}";
  h += ".logo .dot{display:inline-block;width:8px;height:8px;border-radius:50%;background:#26a65b;margin-right:7px}";
  h += ".meta{font-size:11px;color:#607d8b;margin-top:3px}";
  // Cards
  h += ".grid{display:grid;grid-template-columns:repeat(3,1fr);gap:12px;margin-bottom:14px}";
  h += ".card{background:#fff;border:1px solid #d0d9e4;border-radius:10px;padding:16px;box-shadow:0 1px 4px rgba(0,0,0,.05)}";
  h += ".card-label{font-size:10px;color:#90a4ae;text-transform:uppercase;letter-spacing:1.2px;margin-bottom:6px}";
  h += ".card-name{font-size:17px;font-weight:700;color:#1565c0;margin-bottom:2px}";
  h += ".card-value{font-size:12px;color:#607d8b}";
  h += ".card-value-lg{font-size:26px;font-weight:700;color:#1a2332}";
  h += ".card-sub{font-size:11px;color:#90a4ae;margin-top:4px}";
  // Badges
  h += ".badge{display:inline-block;padding:3px 10px;border-radius:5px;font-size:11px;font-weight:700;letter-spacing:.8px;text-transform:uppercase;margin-top:6px}";
  h += ".badge-in {background:#e8f5e9;color:#2e7d32;border:1px solid #a5d6a7}";
  h += ".badge-out{background:#ffebee;color:#c62828;border:1px solid #ef9a9a}";
  h += ".badge-idle{background:#e3f2fd;color:#1565c0;border:1px solid #90caf9}";
  h += ".type-badge{display:inline-block;padding:2px 8px;border-radius:4px;font-size:10px;font-weight:700;background:#e3f2fd;color:#1565c0;border:1px solid #90caf9}";
  // Info bar
  h += ".infobar{font-size:11px;color:#607d8b;padding:8px 14px;background:#fff;border:1px solid #d0d9e4;border-radius:8px;margin-bottom:14px}";
  // Section titles
  h += ".section-title{font-size:11px;font-weight:700;color:#90a4ae;text-transform:uppercase;letter-spacing:1.2px;margin-bottom:8px;margin-top:4px}";
  // State panel
  h += ".state-panel{background:#fff;border:1px solid #d0d9e4;border-radius:10px;padding:4px 0;margin-bottom:14px;box-shadow:0 1px 4px rgba(0,0,0,.05)}";
  h += ".state-row{display:flex;justify-content:space-between;align-items:center;padding:10px 18px;border-bottom:1px solid #ecf0f4;font-size:13px}";
  h += ".state-row:last-child{border-bottom:none}";
  h += ".state-key{font-size:11px;color:#90a4ae;text-transform:uppercase;letter-spacing:.8px}";
  // Tables
  h += ".panel{background:#fff;border:1px solid #d0d9e4;border-radius:10px;overflow:hidden;margin-bottom:14px;box-shadow:0 1px 4px rgba(0,0,0,.05)}";
  h += "table{width:100%;border-collapse:collapse;font-size:13px}";
  h += "th{padding:10px 14px;background:#f5f8fb;border-bottom:1px solid #d0d9e4;font-size:10px;color:#90a4ae;text-transform:uppercase;letter-spacing:1px;text-align:left;font-weight:700}";
  h += "td{padding:10px 14px;border-bottom:1px solid #ecf0f4}";
  h += "tr:last-child td{border-bottom:none}";
  h += "tr:hover td{background:#f9fbfd}";
  h += ".t-dark{color:#1a2332;font-weight:500}";
  h += ".t-gray{color:#607d8b;font-size:12px}";
  h += ".fw{font-weight:600}";
  h += ".mono{font-family:'Courier New',monospace;font-size:11px}";
  h += ".meth-rfid{color:#6a1b9a;font-weight:600}";
  h += ".meth-pin{color:#e65100;font-weight:600}";
  h += ".empty{text-align:center;color:#90a4ae;padding:18px}";
  // Delete button
  h += ".del-btn{color:#c62828;font-size:11px;border:1px solid #ef9a9a;border-radius:4px;padding:3px 10px;background:#fff;cursor:pointer}";
  h += ".del-btn:hover{background:#ffebee}";
  // Add form
  h += ".add-form{background:#fff;border:1px solid #d0d9e4;border-radius:10px;padding:18px;margin-bottom:14px;box-shadow:0 1px 4px rgba(0,0,0,.05)}";
  h += ".form-row{display:flex;gap:10px;flex-wrap:wrap;align-items:flex-end}";
  h += ".form-group{display:flex;flex-direction:column;gap:5px}";
  h += ".form-group label{font-size:10px;color:#90a4ae;text-transform:uppercase;letter-spacing:1px;font-weight:700}";
  h += "input[type=text],input[type=password],select{background:#f5f8fb;border:1px solid #d0d9e4;color:#1a2332;padding:7px 11px;border-radius:6px;font-size:13px;outline:none}";
  h += "input:focus,select:focus{border-color:#1565c0;background:#fff}";
  h += ".add-btn{background:#1565c0;color:#fff;border:none;padding:7px 18px;border-radius:6px;font-size:13px;cursor:pointer;font-weight:700}";
  h += ".add-btn:hover{background:#0d47a1}";
  h += "@media(max-width:520px){.grid{grid-template-columns:1fr 1fr}}";
  h += "</style>";
  h += "<script>function updateFields(){var t=document.getElementById('type').value;document.getElementById('uid-group').style.display=(t==='pin')?'none':'flex';document.getElementById('pin-group').style.display=(t==='rfid')?'none':'flex';}</script>";
  h += "</head><body><div style='max-width:920px;margin:0 auto'>";

  // Header
  h += "<div class='header'>";
  h += "<div><div class='logo'><span class='dot'></span>ESP32 Access Control</div>";
  h += "<div class='meta'>IP: " + WiFi.localIP().toString()
    + " &nbsp;|&nbsp; " + getRealTime()
    + " &nbsp;|&nbsp; Uptime: " + String(upBuf) + "</div></div>";
  h += "<span class='badge badge-idle' style='margin-top:0'>ONLINE</span></div>";

  // Cards
  h += "<div class='grid'>";
  h += "<div class='card'><div class='card-label'>Last RFID</div>"
       "<div class='card-name'>" + lastRFIDName + "</div>"
       "<div class='card-value'>" + lastUID + "</div>"
       "<div><span class='badge " + rfidBadge + "'>" + lastRFIDResult + "</span></div></div>";
  h += "<div class='card'><div class='card-label'>Last PIN</div>"
       "<div class='card-name'>" + lastPINName + "</div>"
       "<div class='card-value'>" + lastPIN + "</div>"
       "<div><span class='badge " + pinBadge + "'>" + lastPINResult + "</span></div></div>";
  h += "<div class='card'><div class='card-label'>Total Events</div>"
       "<div class='card-value-lg'>" + String(logCount) + "</div>"
       "<div class='card-sub'>" + String(granted) + " granted &nbsp; "
    + String(denied) + " denied</div></div>";
  h += "</div>";

  h += "<div class='infobar'>Auto-refresh every 5 s &nbsp;|&nbsp; NTP UTC+1 &nbsp;|&nbsp; EEPROM: "
    + String(numEmployees) + "/" + String(MAX_EMP)
    + " employees &nbsp;|&nbsp; Duration = EXIT time &minus; check-in time</div>";

  // State
  h += "<div class='section-title'>Current State</div>";
  h += "<div class='state-panel'>";
  h += "<div class='state-row'><span class='state-key'>Last card</span>"
       "<span class='t-dark'>" + lastRFIDName + " <span class='t-gray'>(" + lastUID + ")</span></span></div>";
  h += "<div class='state-row'><span class='state-key'>Last PIN</span>"
       "<span class='t-dark'>" + lastPINName + " <span class='t-gray'>(" + lastPIN + ")</span></span></div>";
  h += "<div class='state-row'><span class='state-key'>Last direction</span>"
       "<span style='font-weight:700;color:#1565c0'>" + lastAccessMode + "</span></div>";
  h += "</div>";

  // Employee table
  h += "<div class='section-title'>Employees</div>";
  h += "<div class='panel'><table><thead><tr>"
       "<th>Name</th><th>Type</th><th>UID</th><th>PIN</th><th>Status</th><th>Action</th>"
       "</tr></thead><tbody>" + empRows + "</tbody></table></div>";

  // Add form
  h += "<div class='section-title'>Add Employee</div>";
  h += "<div class='add-form'><form method='GET' action='/add'><div class='form-row'>";
  h += "<div class='form-group'><label>Name</label><input type='text' name='name' placeholder='e.g. Koussay' maxlength='16' required></div>";
  h += "<div class='form-group'><label>Type</label><select name='type' id='type' onchange='updateFields()'>"
       "<option value='both'>RFID + PIN</option><option value='rfid'>RFID only</option><option value='pin'>PIN only</option></select></div>";
  h += "<div class='form-group' id='uid-group'><label>UID (hex)</label><input type='text' name='uid' placeholder='93:F2:C6:16' maxlength='11'></div>";
  h += "<div class='form-group' id='pin-group'><label>PIN</label><input type='password' name='pin' placeholder='2004' maxlength='5'></div>";
  h += "<div class='form-group'><label>&nbsp;</label><button class='add-btn' type='submit'>+ Add</button></div>";
  h += "</div></form></div>";

  // Log
  h += "<div class='section-title'>Access Log</div>";
  h += "<div class='panel'><table><thead><tr>"
       "<th>Time</th><th>Method</th><th>Name</th><th>Result</th>"
       "<th>Direction</th><th>Duration</th><th>UID / PIN</th>"
       "</tr></thead><tbody>" + logRows + "</tbody></table></div>";

  h += "</div></body></html>";
  return h;
}

void handleRoot() { server.send(200, "text/html", buildPage()); }

// ─── Setup ────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);

  EEPROM.begin(EEPROM_SIZE);
  loadEmployees();
  Serial.println("Loaded " + String(numEmployees) + " employees");

  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  lcdShow("Access Control", "Booting...");

  SPI.begin();
  rfid.PCD_Init();

  // Bare piezo: set as INPUT when idle so it floats (no constant voltage = no buzz)
  pinMode(BUZZER_PIN, INPUT);

  pinMode(BTN_ENTRY_PIN, INPUT);
  pinMode(BTN_EXIT_PIN,  INPUT);

  lcdShow("Connecting WiFi", ssid);
  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.println("\nConnected! http://" + WiFi.localIP().toString());
  lcdShow("WiFi OK", WiFi.localIP().toString());
  delay(1500);

  configTime(gmtOffset, daylightOffset, ntpServer);
  lcdShow("Syncing time...", "");
  struct tm ti;
  while (!getLocalTime(&ti)) { delay(500); Serial.print("."); }
  Serial.println("\nTime: " + getRealTime());

  server.on("/",       handleRoot);
  server.on("/add",    handleAdd);
  server.on("/delete", handleDelete);
  server.begin();

  lcdShow("Scan card or", "Enter PIN #");
  Serial.println("System Ready");
}

// ─── Loop ─────────────────────────────────────────────────────
void loop() {
  server.handleClient();
  pollButtons();

  // RFID
  if (rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
    String uid = "";
    for (byte i = 0; i < rfid.uid.size; i++) {
      if (i > 0) uid += ":";
      char buf[3]; snprintf(buf, sizeof(buf), "%02X", rfid.uid.uidByte[i]);
      uid += String(buf);
    }
    Serial.println("Card: " + uid);
    lastUID    = uid;
    lastMethod = "RFID";
    processAccess(findCardIdx() >= 0, findCardIdx(), "RFID", uid);
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();
  }

  // Keypad
  char key = keypad.getKey();
  if (key) {
    if (key == '#') {
      checkPIN();
    } else if (key == '*') {
      inputCode   = "";
      pendingMode = MODE_NONE;
      Serial.println("\nRESET");
      lcdShow("Scan card or", "Enter PIN #");
    } else {
      inputCode += key;
      Serial.print(key);
      String masked = "";
      for (int i = 0; i < (int)inputCode.length(); i++) masked += "*";
      lcdShow("PIN: " + masked, "Press # to confirm");
    }
  }
}
