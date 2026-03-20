#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <WiFiManager.h>      // https://github.com/tzapu/WiFiManager
#include <LittleFS.h>
#include <time.h>
#include <PZEM004Tv30.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64

// OLED pins (SPI)
#define OLED_DC    D1
#define OLED_RESET D2
#define OLED_CS    D8

// Maximum size for the log file before it rotates (1020 KB)
const size_t MAX_LOG_SIZE = 1020000;

// Reset Button Pin
#define RESET_PIN  D3

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &SPI, OLED_DC, OLED_RESET, OLED_CS);

// PZEM on hardware serial (Note: This shares the TX/RX pins used for Serial Monitor)
PZEM004Tv30 pzem(Serial);

// Web Server on port 80
ESP8266WebServer server(80);

// Timers
unsigned long previousDisplayTime = 0;
unsigned long previousLogTime = 0;
const long displayInterval = 2000;    // Update OLED every 2 seconds
const long logInterval = 300000;      // Log to LittleFS every 5 minutes (300,000 ms)
const unsigned long screenTimeout = 60000; // Turn off screen after 60 seconds (60,000 ms)
unsigned long lastInteractionTime = 0;
bool isScreenOn = true;

// Global Variables to hold sensor data
float voltage, current, power, energy;

void setup() {
  // Serial.begin(9600); // Commented out to prevent conflict with PZEM on hardware serial
  
  pinMode(RESET_PIN, INPUT_PULLUP);

  display.begin(SSD1306_SWITCHCAPVCC);
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(WHITE);
  display.setCursor(0,0);
  display.println("Starting up...");
  display.display();

  // Initialize LittleFS
  if (!LittleFS.begin()) {
    display.println("LittleFS Mount Failed");
    display.display();
    return;
  }

  // WiFiManager Setup
  WiFiManager wifiManager;
  display.clearDisplay();
  display.setCursor(0,0);
  display.println("Connecting WiFi...");
  display.println("Or connect to AP:");
  display.println("PZEM-Setup");
  display.display();

  // This blocks until it connects or a user configures it via the AP
  wifiManager.autoConnect("PZEM-Setup");

  // If we get here, we are connected
  display.clearDisplay();
  display.setCursor(0,0);
  display.println("WiFi Connected!");
  display.println(WiFi.localIP().toString());
  display.display();
  delay(3000);

  // Setup NTP Time
  configTime(19800, 0, "pool.ntp.org"); // 19800 seconds = IST (UTC +5:30)

  // Web Server Routing
  server.on("/", HTTP_GET, handleRoot);
  server.on("/data", HTTP_GET, handleData); // Returns current data as JSON
  server.on("/log", HTTP_GET, handleLog);   // Downloads the CSV log file
  server.on("/log_old", HTTP_GET, handleLogOld); // Downloads the backup log
  server.on("/manual", HTTP_GET, handleManual);
  server.begin();
}

void loop() {
  server.handleClient();
  checkButton(); // Renamed from checkResetButton

  unsigned long currentMillis = millis();

  // Screen Timeout Logic
  if (isScreenOn && (currentMillis - lastInteractionTime >= screenTimeout)) {
    display.ssd1306_command(SSD1306_DISPLAYOFF); // Hardware command to turn off pixels
    isScreenOn = false;
  }

  // 1. Read Sensors and Update Display (Every 2 Seconds)
  if (currentMillis - previousDisplayTime >= displayInterval) {
    previousDisplayTime = currentMillis;
    
    voltage = pzem.voltage();
    current = pzem.current();
    power = pzem.power();
    energy = pzem.energy();

    // Only waste CPU cycles updating the screen if it is actually ON
    if (isScreenOn) {
      updateOLED();
    }
  }

  // 2. Log Data to LittleFS (Every 5 Minutes)
  if (currentMillis - previousLogTime >= logInterval) {
    previousLogTime = currentMillis;
    logData();
  }
}

void checkButton() {
  if (digitalRead(RESET_PIN) == LOW) {
    unsigned long pressStartTime = millis();
    
    // Wait until the button is released
    while (digitalRead(RESET_PIN) == LOW) {
      delay(10); // Small delay for debounce
      server.handleClient(); // Keep web server alive while holding button
    }
    
    unsigned long pressDuration = millis() - pressStartTime;

    // Action 1: Short Press (Wake Screen)
    if (pressDuration > 50 && pressDuration < 2000) { 
      lastInteractionTime = millis(); // Reset the timeout timer
      if (!isScreenOn) {
        display.ssd1306_command(SSD1306_DISPLAYON); // Turn pixels back on
        isScreenOn = true;
        updateOLED(); // Force an immediate update so it doesn't wait 2 seconds
      }
    } 
    // Action 2: Long Press (Reset WiFi)
    else if (pressDuration >= 3000) {
      display.ssd1306_command(SSD1306_DISPLAYON);
      display.clearDisplay();
      display.setCursor(0,0);
      display.println("Resetting WiFi...");
      display.display();
      
      WiFiManager wifiManager;
      wifiManager.resetSettings();
      ESP.restart();
    }
  }
}

void updateOLED() {
  display.clearDisplay();
  display.setCursor(0,0);

  if (isnan(voltage)) {
    display.println("PZEM ERROR");
  } else {
    display.print("V: "); display.print(voltage); display.println(" V");
    display.print("I: "); display.print(current); display.println(" A");
    display.print("P: "); display.print(power); display.println(" W");
    display.print("E: "); display.print(energy); display.println(" kWh");
    display.print("IP: "); display.println(WiFi.localIP().toString());
  }
  display.display();
}

void logData() {
  if (isnan(voltage)) return; // Don't log errors

  time_t now = time(nullptr);
  String timeString = String(ctime(&now));
  timeString.trim(); // Remove newline

  // 1. Check file size before opening for append
  File checkFile = LittleFS.open("/log.csv", "r");
  if (checkFile) {
    size_t fileSize = checkFile.size();
    checkFile.close();

    // 2. If the file is too big, rotate it
    if (fileSize >= MAX_LOG_SIZE) {
      if (LittleFS.exists("/log_old.csv")) {
        LittleFS.remove("/log_old.csv"); // Delete the older backup
      }
      LittleFS.rename("/log.csv", "/log_old.csv"); // Move current to old
    }
  }

  // 3. Now open the current log file (creates it if it doesn't exist)
  File file = LittleFS.open("/log.csv", "a");
  if (!file) {
    return;
  }

  // 4. Add CSV Header if it's a brand new file
  if (file.size() == 0) {
      file.println("Time,Voltage(V),Current(A),Power(W),Energy(kWh)");
  }

  // 5. Write the actual data
  String logEntry = timeString + "," + String(voltage) + "," + String(current) + "," + String(power) + "," + String(energy) + "\n";
  file.print(logEntry);
  file.close();
}

void handleRoot() {
  // A simple HTML page that fetches /data every 2 seconds via JavaScript
  String html = "<!DOCTYPE html><html><head><title>PZEM Dashboard</title>";
  html += "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">";
  html += "<style>body{font-family:Arial;text-align:center;margin-top:50px;} .card{display:inline-block;padding:20px;margin:10px;border-radius:10px;box-shadow:2px 2px 12px #aaa;} h2{margin:0;font-size:2rem;}</style>";
  html += "<script>setInterval(function(){fetch('/data').then(r=>r.json()).then(d=>{document.getElementById('v').innerText=d.voltage+' V';document.getElementById('i').innerText=d.current+' A';document.getElementById('p').innerText=d.power+' W';document.getElementById('e').innerText=d.energy+' kWh';});}, 2000);</script>";
  html += "</head><body><h1>Power Dashboard</h1>";
  html += "<div class='card'><h3>Voltage</h3><h2 id='v'>-- V</h2></div>";
  html += "<div class='card'><h3>Current</h3><h2 id='i'>-- A</h2></div>";
  html += "<div class='card'><h3>Power</h3><h2 id='p'>-- W</h2></div>";
  html += "<div class='card'><h3>Energy</h3><h2 id='e'>-- kWh</h2></div>";
  html += "<br><br><a href=\"/log\">Download Historical Log (CSV)</a>";
  html += "<br><br><a href=\"/log\">Download Current Log</a> | <a href=\"/log_old\">Download Old Log</a>";
  html += "</body></html>";
  
  server.send(200, "text/html", html);
}

void handleManual() {
  String html = "<!DOCTYPE html><html><head><title>User Manual</title>";
  html += "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">";
  html += "<style>body{font-family:Arial; padding:20px; max-width:800px; margin:0 auto; line-height:1.6;} .nav{text-align:center; margin-bottom:30px; font-size:1.2rem;} .nav a{text-decoration:none; color:#0056b3; font-weight:bold; margin:0 15px;} h3{color:#333;} </style>";
  html += "</head><body>";
  
  // Navigation
  html += "<div class='nav'><a href='/'>Live Dashboard</a> | <a href='/manual'>User Manual</a></div>";
  
  html += "<h1>Device Operation Manual</h1>";
  html += "<p>This page explains how the backend logic of your Smart Power Monitor works.</p>";
  
  html += "<h3>1. Automatic Data Logging</h3>";
  html += "<ul>";
  html += "<li>To protect the NodeMCU's flash memory from burning out, data is saved every <b>5 minutes</b> instead of continuously.</li>";
  html += "<li><b>File Rotation:</b> Log files are limited to ~500KB. Once a file gets full, the system automatically renames it to a backup file and starts a fresh one. This ensures it runs forever without crashing.</li>";
  html += "</ul>";

  html += "<h3>2. Hardware Button (Pin D3)</h3>";
  html += "<ul>";
  html += "<li><b>Short Press:</b> Wakes up the OLED screen. The screen turns off automatically after 60 seconds to prevent OLED burn-in.</li>";
  html += "<li><b>Long Press (3+ Seconds):</b> Hard resets the network settings. The screen will say 'Resetting WiFi'. You can then connect your phone to the <b>PZEM-Setup</b> WiFi network to enter new credentials.</li>";
  html += "</ul>";

  html += "</body></html>";
  
  server.send(200, "text/html", html);
}

void handleData() {
  // Sends current readings as a JSON object
  String json = "{\"voltage\":" + String(voltage) + ",\"current\":" + String(current) + ",\"power\":" + String(power) + ",\"energy\":" + String(energy) + "}";
  server.send(200, "application/json", json);
}

void handleLog() {
  File file = LittleFS.open("/log.csv", "r");
  if (!file) {
    server.send(404, "text/plain", "Log file not found");
    return;
  }
  server.streamFile(file, "text/csv");
  file.close();
}

void handleLogOld() {
  File file = LittleFS.open("/log_old.csv", "r");
  if (!file) {
    server.send(404, "text/plain", "Old log file not found or hasn't been created yet.");
    return;
  }
  server.streamFile(file, "text/csv");
  file.close();
}