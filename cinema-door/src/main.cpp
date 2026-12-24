#include <Arduino.h>
#include <WebServer.h>
#include <esp_task_wdt.h>
#include <mutex>
#include "door_hardware.h"

namespace {
constexpr uint32_t kDefaultOpenSeconds = 10;
constexpr uint32_t kMaxOpenSeconds = 120;

WebServer server(80);
enum class Mode { Off, Timed, Held };

struct DoorState {
  Mode mode = Mode::Off;
  uint32_t closeAtMs = 0;
};

std::mutex doorMutex;
DoorState door;

DoorState currentDoor() {
  std::lock_guard<std::mutex> lock(doorMutex);
  return door;
}

bool setDoor(Mode mode, uint32_t seconds = 0) {
  std::lock_guard<std::mutex> lock(doorMutex);
  if (!ethernetReady()) {
    return false;
  }
  writeDoorRelay(mode != Mode::Off);
  door.mode = mode;
  door.closeAtMs = millis() + seconds * 1000UL;
  return true;
}

void serviceDoor(bool failOff) {
  std::lock_guard<std::mutex> lock(doorMutex);
  const bool expired = door.mode == Mode::Timed && static_cast<int32_t>(millis() - door.closeAtMs) >= 0;
  if (door.mode != Mode::Off && (expired || failOff)) {
    writeDoorRelay(false);
    door = {};
  }
}

// Enforce shutdown independently of HTTP and SPI, even for a held relay.
void relayTask(void *) {
  ESP_ERROR_CHECK(esp_task_wdt_add(nullptr));
  for (;;) {
    ESP_ERROR_CHECK(esp_task_wdt_reset());
    serviceDoor(ethernetFailed());
    delay(10);
  }
}

void sendJson(int code, const String &body) {
  recordHttpTraffic();
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", body);
}

void sendError(int code, const String &message) {
  sendJson(code, "{\"error\":\"" + message + "\"}");
}

bool parseSeconds(uint32_t *seconds) {
  if (!server.hasArg("seconds")) {
    *seconds = kDefaultOpenSeconds;
    return true;
  }

  String raw = server.arg("seconds");
  raw.trim();
  if (raw.length() == 0) {
    return false;
  }

  for (size_t i = 0; i < raw.length(); i++) {
    if (!isDigit(raw[i])) {
      return false;
    }
  }

  const int parsed = raw.toInt();
  if (parsed < 1 || parsed > static_cast<int>(kMaxOpenSeconds)) {
    return false;
  }

  *seconds = static_cast<uint32_t>(parsed);
  return true;
}

bool parseBoolArg(const char *name, bool *value, bool *present) {
  if (!server.hasArg(name)) {
    *present = false;
    *value = false;
    return true;
  }

  *present = true;
  String raw = server.arg(name);
  raw.trim();
  raw.toLowerCase();
  if (raw.length() == 0) {
    *value = true;
    return true;
  }

  if (raw == "1" || raw == "true" || raw == "yes" || raw == "on") {
    *value = true;
    return true;
  }

  if (raw == "0" || raw == "false" || raw == "no" || raw == "off") {
    *value = false;
    return true;
  }

  return false;
}

void handleOpen() {
  bool hasKeepOpenArg = false;
  bool requestedKeepOpen = false;
  if (!parseBoolArg("keepOpen", &requestedKeepOpen, &hasKeepOpenArg)) {
    sendError(400, "keepOpen must be true or false");
    return;
  }

  if (requestedKeepOpen || (!hasKeepOpenArg && currentDoor().mode == Mode::Held)) {
    if (!setDoor(Mode::Held)) {
      return;
    }
    sendJson(200, "{\"relay\":1,\"open\":true,\"keepOpen\":true,\"seconds\":null}");
    return;
  }

  uint32_t seconds = 0;
  if (!parseSeconds(&seconds)) {
    sendError(400, "seconds must be between 1 and 120");
    return;
  }

  if (!setDoor(Mode::Timed, seconds)) {
    return;
  }

  String json = "{";
  json += "\"relay\":1,\"open\":true,\"keepOpen\":false,\"seconds\":";
  json += String(seconds);
  json += "}";
  sendJson(200, json);
}

void handleStatus() {
  const DoorState state = currentDoor();
  String json = "{";
  json += "\"ok\":true,\"role\":\"cinema-door\",\"uptimeMs\":";
  json += String(millis());
  json += ",\"open\":";
  json += (state.mode != Mode::Off ? "true" : "false");
  json += ",\"keepOpen\":";
  json += (state.mode == Mode::Held ? "true" : "false");
  json += "}";
  sendJson(200, json);
}

void handleNotFound() { sendError(404, "Not found"); }

void configureHttpServer() {
  server.on("/", HTTP_GET, handleStatus);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/open", HTTP_GET, handleOpen);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.println("HTTP server started on port 80");
}

}  // namespace

void setup() {
#ifdef CINEMA_ENC28J60
  // The TX activity LED doubles as the heartbeat. Buffer complete pulses
  // so the HTTP and relay tasks can keep running during transmission.
  Serial.setTxBufferSize(512);
  Serial.begin(9600);
#else
  Serial.begin(115200);
#endif
  initDoorRelay();
  connectEthernet();
  if (xTaskCreate(relayTask, "doorRelay", 4096, nullptr, 2, nullptr) != pdPASS) {
    Serial.println("Cannot start relay task, restarting with relay off");
    delay(1000);
    ESP.restart();
  }
  configureHttpServer();
}

void loop() {
  pollEthernet();
  if (ethernetReady()) {
    server.handleClient();
  } else {
    // Drop queued commands while the link is unstable. A brief outage
    // preserves the current hold or timer, but never extends its deadline.
    server.stop();
    recoverEthernet([] { serviceDoor(true); });
    server.begin();
  }
  delay(5);
}
