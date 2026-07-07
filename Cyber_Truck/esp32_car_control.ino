/*
  Internet-controlled car - ESP32 + L298N + Firebase Realtime Database
  ---------------------------------------------------------------------------
  Board: ESP32 Dev Module (30-pin or 38-pin ESP32 DevKit)

  Required library (Arduino IDE: Sketch > Include Library > Manage Libraries):
    - "FirebaseClient" by Mobizt   (search "FirebaseClient", install latest)
  Board package required (Boards Manager):
    - "esp32" by Espressif Systems  (this sketch uses the v3.x LEDC PWM API)

  What this does:
    - Connects to Wi-Fi (using saved credentials if you've changed them
      remotely before, otherwise the WIFI_SSID/WIFI_PASSWORD below)
    - Logs into your Firebase project
    - Every 350ms, checks /car/command and drives the L298N accordingly
    - Forward/backward gradually ramp up from 0 to full speed
    - Left/right turns jump straight to half speed
    - Stop cuts power immediately
    - Every 4 seconds, checks whether you've requested a Wi-Fi change from
      the webpage. If so, it tries the new network; if that fails within
      15 seconds, it automatically reverts to the previous working network
      so the car never gets permanently stranded off-network.
*/

#define ENABLE_USER_AUTH
#define ENABLE_DATABASE

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <FirebaseClient.h>
#include <Preferences.h>

// ============================================================
//  These are only used the very first time the board boots up with
//  nothing saved yet. After that, whatever network it last successfully
//  connected to (including ones set remotely from the webpage) is used.
// ============================================================
#define WIFI_SSID       "AMT"
#define WIFI_PASSWORD   "41134114"

#define WEB_API_KEY     "AIzaSyATxWEMmsWzXgYsK-k71rcIWiGtOjkjkk4"
#define DATABASE_URL    "https://car-control-a9e92-default-rtdb.asia-southeast1.firebasedatabase.app"
#define USER_EMAIL      "abc@gmail.com"
#define USER_PASSWORD   "123456"
// ============================================================

// Database paths
#define COMMAND_PATH          "/car/command"
#define WIFI_SSID_PATH        "/car/wifiSsid"
#define WIFI_PASSWORD_PATH    "/car/wifiPassword"
#define WIFI_PENDING_PATH     "/car/wifiPending"
#define WIFI_STATUS_PATH      "/car/wifiStatus"

// ---------- L298N wiring (ESP32 GPIO numbers) ----------
// Left motor  -> OUT1/OUT2 on L298N, controlled by IN1/IN2
// Right motor -> OUT3/OUT4 on L298N, controlled by IN3/IN4
// If your car turns the wrong way, swap IN1<->IN2 or IN3<->IN4 in code, no rewiring needed.
#define IN1 27
#define IN2 26
#define IN3 25
#define IN4 33
#define ENA 14   // PWM speed control, left motor
#define ENB 32   // PWM speed control, right motor

// ---------- Speed settings ----------
const int PWM_FREQ = 5000;
const int PWM_RESOLUTION = 8;
const int MAX_SPEED = 255;      // full speed for forward/backward
const int TURN_SPEED = 127;     // half speed for left/right turns
const int RAMP_STEP = 5;
const unsigned long RAMP_INTERVAL = 20; // ms, ~1s to reach full speed

int currentSpeed = 0;
unsigned long lastRampTime = 0;

// ---------- Function prototypes ----------
void processData(AsyncResult &aResult);
void moveForward();
void moveBackward();
void turnLeft();
void turnRight();
void stopCar();
void updateSpeed();
bool connectToWifi(const String &ssid, const String &password, unsigned long timeoutMs);
void applyWifiUpdate();

// ---------- Firebase objects ----------
UserAuth user_auth(WEB_API_KEY, USER_EMAIL, USER_PASSWORD);
FirebaseApp app;
WiFiClientSecure ssl_client;
using AsyncClient = AsyncClientClass;
AsyncClient aClient(ssl_client);
RealtimeDatabase Database;

// ---------- Persistent Wi-Fi storage ----------
Preferences prefs;
String currentSsid;
String currentPassword;

// ---------- Command polling ----------
unsigned long lastPollTime = 0;
const unsigned long pollInterval = 350;
String lastCommand = "S";

// ---------- Wi-Fi update polling ----------
unsigned long lastWifiCheckTime = 0;
const unsigned long wifiCheckInterval = 4000; // check every 4 seconds
String pendingNewSsid = "";
String pendingNewPassword = "";
bool wifiSwitchInProgress = false;

void setup() {
  Serial.begin(115200);
  Serial.println();

  pinMode(IN1, OUTPUT);
  pinMode(IN2, OUTPUT);
  pinMode(IN3, OUTPUT);
  pinMode(IN4, OUTPUT);

  ledcAttach(ENA, PWM_FREQ, PWM_RESOLUTION);
  ledcAttach(ENB, PWM_FREQ, PWM_RESOLUTION);
  ledcWrite(ENA, 0);
  ledcWrite(ENB, 0);
  stopCar();

  // Load saved Wi-Fi credentials, or fall back to the compiled-in defaults
  // on first-ever boot.
  prefs.begin("wifi_cfg", false);
  currentSsid = prefs.getString("ssid", "");
  currentPassword = prefs.getString("pass", "");
  if (currentSsid.length() == 0) {
    currentSsid = WIFI_SSID;
    currentPassword = WIFI_PASSWORD;
    prefs.putString("ssid", currentSsid);
    prefs.putString("pass", currentPassword);
  }

  Serial.print("Connecting to Wi-Fi: ");
  Serial.println(currentSsid);
  connectToWifi(currentSsid, currentPassword, 20000);

  ssl_client.setInsecure();
  ssl_client.setTimeout(1000);

  Serial.println("Connecting to Firebase...");
  initializeApp(aClient, app, getAuth(user_auth), processData, "authTask");
  app.getApp<RealtimeDatabase>(Database);
  Database.url(DATABASE_URL);
}

void loop() {
  app.loop();

  if (app.ready()) {
    unsigned long now = millis();

    if (now - lastPollTime >= pollInterval) {
      lastPollTime = now;
      Database.get(aClient, COMMAND_PATH, processData, false, "getCommand");
    }

    if (!wifiSwitchInProgress && now - lastWifiCheckTime >= wifiCheckInterval) {
      lastWifiCheckTime = now;
      Database.get(aClient, WIFI_PENDING_PATH, processData, false, "getWifiPending");
    }
  }

  updateSpeed();
}

void processData(AsyncResult &aResult) {
  if (!aResult.isResult())
    return;

  if (aResult.isError()) {
    Serial.printf("Firebase error (%s): %s (code %d)\n",
                  aResult.uid().c_str(), aResult.error().message().c_str(), aResult.error().code());
    return;
  }

  if (!aResult.available())
    return;

  String uid = aResult.uid();
  String value = aResult.c_str();
  value.replace("\"", "");
  value.trim();

  if (uid == "getCommand") {
    if (value.length() > 0 && value != lastCommand) {
      lastCommand = value;
      Serial.print("New command received: ");
      Serial.println(value);

      if (value == "F") {
        currentSpeed = 0;
        lastRampTime = millis();
        moveForward();
      } else if (value == "B") {
        currentSpeed = 0;
        lastRampTime = millis();
        moveBackward();
      } else if (value == "L") {
        currentSpeed = TURN_SPEED;
        turnLeft();
      } else if (value == "R") {
        currentSpeed = TURN_SPEED;
        turnRight();
      } else {
        currentSpeed = 0;
        stopCar();
      }
    }
  }
  else if (uid == "getWifiPending") {
    if (value == "true") {
      Serial.println("Wi-Fi update requested. Fetching new credentials...");
      wifiSwitchInProgress = true;
      Database.get(aClient, WIFI_SSID_PATH, processData, false, "getWifiSsid");
    }
  }
  else if (uid == "getWifiSsid") {
    pendingNewSsid = value;
    Database.get(aClient, WIFI_PASSWORD_PATH, processData, false, "getWifiPassword");
  }
  else if (uid == "getWifiPassword") {
    pendingNewPassword = value;
    applyWifiUpdate();
  }
}

// Tries the new Wi-Fi network. Reverts to the previous known-good network
// automatically if the new one fails to connect within 15 seconds.
void applyWifiUpdate() {
  if (pendingNewSsid.length() == 0) {
    Serial.println("Wi-Fi update requested but SSID was empty, ignoring.");
    wifiSwitchInProgress = false;
    Database.set<bool>(aClient, WIFI_PENDING_PATH, false, processData, "clearWifiPending");
    return;
  }

  Serial.print("Attempting to switch Wi-Fi to: ");
  Serial.println(pendingNewSsid);

  String statusMessage;
  bool connected = connectToWifi(pendingNewSsid, pendingNewPassword, 15000);

  if (connected) {
    currentSsid = pendingNewSsid;
    currentPassword = pendingNewPassword;
    prefs.putString("ssid", currentSsid);
    prefs.putString("pass", currentPassword);
    statusMessage = "connected to " + currentSsid;
    Serial.println("New Wi-Fi connected and saved.");
  } else {
    Serial.println("New Wi-Fi failed. Reverting to previous network...");
    bool reverted = connectToWifi(currentSsid, currentPassword, 15000);
    statusMessage = reverted
      ? "failed - reverted to previous network"
      : "failed - could not reconnect to previous network either, check the car";
  }

  // Re-authenticate with Firebase since the Wi-Fi connection was reset
  initializeApp(aClient, app, getAuth(user_auth), processData, "authTask");
  app.getApp<RealtimeDatabase>(Database);
  Database.url(DATABASE_URL);

  Database.set<String>(aClient, WIFI_STATUS_PATH, statusMessage, processData, "setWifiStatus");
  Database.set<bool>(aClient, WIFI_PENDING_PATH, false, processData, "clearWifiPending");

  wifiSwitchInProgress = false;
  pendingNewSsid = "";
  pendingNewPassword = "";
}

// Blocking connect helper used only for the initial boot connection and for
// the (rare, user-triggered) Wi-Fi switch. Not used during normal operation.
bool connectToWifi(const String &ssid, const String &password, unsigned long timeoutMs) {
  WiFi.disconnect(true);
  delay(300);
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Connected. IP address: ");
    Serial.println(WiFi.localIP());
    return true;
  } else {
    Serial.println("Connection failed.");
    return false;
  }
}

void updateSpeed() {
  if (lastCommand == "F" || lastCommand == "B") {
    unsigned long now = millis();
    if (now - lastRampTime >= RAMP_INTERVAL && currentSpeed < MAX_SPEED) {
      lastRampTime = now;
      currentSpeed += RAMP_STEP;
      if (currentSpeed > MAX_SPEED) currentSpeed = MAX_SPEED;
    }
  }
  ledcWrite(ENA, currentSpeed);
  ledcWrite(ENB, currentSpeed);
}

void moveForward() {
  digitalWrite(IN1, HIGH); digitalWrite(IN2, LOW);
  digitalWrite(IN3, HIGH); digitalWrite(IN4, LOW);
}

void moveBackward() {
  digitalWrite(IN1, LOW); digitalWrite(IN2, HIGH);
  digitalWrite(IN3, LOW); digitalWrite(IN4, HIGH);
}

void turnLeft() {
  digitalWrite(IN1, LOW);  digitalWrite(IN2, HIGH);
  digitalWrite(IN3, HIGH); digitalWrite(IN4, LOW);
}

void turnRight() {
  digitalWrite(IN1, HIGH); digitalWrite(IN2, LOW);
  digitalWrite(IN3, LOW);  digitalWrite(IN4, HIGH);
}

void stopCar() {
  digitalWrite(IN1, LOW); digitalWrite(IN2, LOW);
  digitalWrite(IN3, LOW); digitalWrite(IN4, LOW);
}

/*
  ============================================================
  SETUP NOTES
  ============================================================
  1. Add these rules to your Realtime Database (Rules tab):
     {
       "rules": {
         ".read": "auth != null",
         ".write": "auth != null"
       }
     }

  2. Changing Wi-Fi from the webpage: the car must already be online
     for this to work (it needs to receive the request first).

  3. If the new network fails, the car automatically goes back to the
     last network that worked, and writes the reason to
     /car/wifiStatus so the webpage can show you what happened.

  4. Tuning: RAMP_STEP / RAMP_INTERVAL control acceleration speed.
     TURN_SPEED controls turning speed (currently half of MAX_SPEED).
  ============================================================
*/
