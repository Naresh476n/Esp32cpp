// main.cpp (PlatformIO, ESP32 Arduino) — Local HTTP + Supabase polling

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>

// =====================
// Config
// =====================
#define WIFI_SSID      "Redmi Note 13 5G"
#define WIFI_PASSWORD  "12345678"

// mDNS hostname: esp32.local
#define MDNS_HOST      "esp32"

// Relay pins: load 1..4 -> GPIO 16..19
const int RELAY_PINS[4] = {16, 17, 18, 19};

// Set true if relay is ON at HIGH. Set false if your board is active-low.
const bool RELAY_ACTIVE_HIGH = true;

// Supabase REST endpoint for relays table
// Example: https://<project>.supabase.co/rest/v1/relays?select=*
const char* SUPABASE_BASE_URL = "https://rsviyzxwvqreoarnkgwq.supabase.co";
const char* SUPABASE_RELAYS_URL = "https://rsviyzxwvqreoarnkgwq.supabase.co/rest/v1/relays?select=*";
const char* SUPABASE_UPSERT_URL = "https://rsviyzxwvqreoarnkgwq.supabase.co/rest/v1/relays";
const char* SUPABASE_ANON_KEY = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6InJzdml5enh3dnFyZW9hcm5rZ3dxIiwicm9sZSI6ImFub24iLCJpYXQiOjE3NjQ2MDU0NDUsImV4cCI6MjA4MDE4MTQ0NX0.aa33iLf4wmbjgLdxS6_9oUNHYj_31nG-I2Tmwb-3_eo"; // use anon or service key

// Poll interval (ms)
const unsigned long SUPABASE_POLL_MS = 3000;

// =====================
// Globals
// =====================
WebServer server(80);
bool relayStates[4] = {false, false, false, false};
unsigned long lastPoll = 0;

// =====================
// Helpers
// =====================
void setRelayPhysical(int idx, bool on) {
  int pin = RELAY_PINS[idx];
  if (RELAY_ACTIVE_HIGH) {
    digitalWrite(pin, on ? HIGH : LOW);
  } else {
    digitalWrite(pin, on ? LOW : HIGH);
  }
}

void setRelayLogical(int id, bool on) {
  if (id < 1 || id > 4) return;
  int idx = id - 1;
  relayStates[idx] = on;
  setRelayPhysical(idx, on);
}

String jsonStatus() {
  String out = "{";
  for (int i = 0; i < 4; i++) {
    out += "\"load" + String(i + 1) + "\":" + String(relayStates[i] ? "true" : "false");
    if (i < 3) out += ",";
  }
  out += "}";
  return out;
}

void addCORS() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
}

// =====================
// HTTP Handlers
// =====================
void handleOptions() {
  addCORS();
  server.send(200);
}

void handleStatus() {
  addCORS();
  server.send(200, "application/json", jsonStatus());
}

void handleRelay() {
  addCORS();
  if (!server.hasArg("id") || !server.hasArg("state")) {
    server.send(400, "application/json", "{\"error\":\"missing id/state\"}");
    return;
  }
  int id = server.arg("id").toInt();
  String st = server.arg("state");
  if (id < 1 || id > 4) {
    server.send(400, "application/json", "{\"error\":\"id out of range\"}");
    return;
  }
  bool on = (st == "on" || st == "1" || st == "true");

  // Apply locally
  setRelayLogical(id, on);

  // Best-effort upsert back to Supabase (keeps cloud in sync with local toggles)
  // Body: [{ id, pin, state, updated_at }]
  WiFiClientSecure client;
  client.setInsecure(); // skip cert validation for simplicity
  HTTPClient http;
  if (http.begin(client, SUPABASE_UPSERT_URL)) {
    http.addHeader("apikey", SUPABASE_ANON_KEY);
    http.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Prefer", "resolution=merge-duplicates");

    // Pin mapping for Supabase record
    int pin = RELAY_PINS[id - 1];

    StaticJsonDocument<256> doc;
    JsonArray arr = doc.to<JsonArray>();
    JsonObject row = arr.createNestedObject();
    row["id"] = id;
    row["pin"] = pin;
    row["state"] = on;
    row["updated_at"] = millis(); // optional; server can set now()

    String body;
    serializeJson(arr, body);

    int code = http.POST(body);
    http.end();
  }

  server.send(200, "application/json", jsonStatus());
}

// =====================
// Supabase Polling
// =====================
void applySupabaseRows(const String& payload) {
  // Payload is a JSON array of rows: [{id, pin, state, updated_at}, ...]
  StaticJsonDocument<4096> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.printf("JSON parse error: %s\n", err.c_str());
    return;
  }
  if (!doc.is<JsonArray>()) return;

  JsonArray arr = doc.as<JsonArray>();
  for (JsonObject row : arr) {
    if (!row.containsKey("id")) continue;
    int id = row["id"];
    bool st = row.containsKey("state") ? (bool)row["state"] : false;
    if (id >= 1 && id <= 4) {
      // Only update if different to avoid relay chatter
      int idx = id - 1;
      if (relayStates[idx] != st) {
        Serial.printf("Supabase -> Relay %d: %s\n", id, st ? "ON" : "OFF");
        setRelayLogical(id, st);
      }
    }
  }
}

void pollSupabase() {
  WiFiClientSecure client;
  client.setInsecure(); // skip cert verification; for production, load root CA
  HTTPClient http;
  if (!http.begin(client, SUPABASE_RELAYS_URL)) {
    return;
  }
  http.addHeader("apikey", SUPABASE_ANON_KEY);
  http.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);

  int code = http.GET();
  if (code == 200) {
    String payload = http.getString();
    applySupabaseRows(payload);
  } else {
    Serial.printf("Supabase GET %d\n", code);
  }
  http.end();
}

// =====================
// Setup / Loop
// =====================
void setup() {
  Serial.begin(115200);

  // Init relays OFF
  for (int i = 0; i < 4; i++) {
    pinMode(RELAY_PINS[i], OUTPUT);
    setRelayPhysical(i, false);
  }

  // WiFi
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  int retries = 0;
  while (WiFi.status() != WL_CONNECTED && retries < 60) {
    delay(500);
    Serial.print(".");
    retries++;
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("IP: ");
    Serial.println(WiFi.localIP());
    if (MDNS.begin(MDNS_HOST)) {
      Serial.printf("mDNS started: http://%s.local\n", MDNS_HOST);
    } else {
      Serial.println("mDNS start failed");
    }
  } else {
    Serial.println("WiFi connect failed; continuing without network.");
  }

  // HTTP routes
  server.onNotFound([]() {
    addCORS();
    server.send(404, "application/json", "{\"error\":\"not found\"}");
  });
  server.on("/relay", HTTP_GET, handleRelay);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/relay", HTTP_OPTIONS, handleOptions);
  server.on("/status", HTTP_OPTIONS, handleOptions);

  server.begin();
  Serial.println("HTTP server started.");

  // Initial sync from Supabase (best-effort)
  if (WiFi.status() == WL_CONNECTED) {
    pollSupabase();
  }
}

void loop() {
  server.handleClient();

  // Periodic Supabase poll
  if (WiFi.status() == WL_CONNECTED) {
    unsigned long now = millis();
    if (now - lastPoll >= SUPABASE_POLL_MS) {
      lastPoll = now;
      pollSupabase();
    }
  }
}
