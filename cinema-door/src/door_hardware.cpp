#include "door_hardware.h"
#include <Arduino.h>

#ifndef ETH_HOSTNAME
#define ETH_HOSTNAME "cinema-door-iot"
#endif

#ifdef CINEMA_ENC28J60
#include <EthernetESP32.h>
#include <SPI.h>
#include <atomic>
#include <driver/gpio.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <ping/ping_sock.h>
#include <soc/gpio_reg.h>
#include <utility/enc28j60/enc28j60.h>

namespace {
constexpr gpio_num_t kRelayPin = GPIO_NUM_32;
constexpr gpio_num_t kChipSelect = GPIO_NUM_25;
constexpr gpio_num_t kReset = GPIO_NUM_27;
constexpr uint32_t kPowerSettleMs = 1500;
constexpr unsigned kMaxInstallAttempts = 3;
constexpr unsigned long kStartupTimeoutMs = 30000;
constexpr uint32_t kLossGraceMs = 6000;
constexpr uint32_t kStableMs = 1000;
constexpr uint32_t kSampleMs = 100;
constexpr uint32_t kReconnectTimeoutMs = 12000;
// Drive RST ourselves so it stays asserted while the supply stabilizes.
ENC28J60Driver ethernetDriver(kChipSelect, 26);  // CS, INT
std::atomic<bool> interrupted{false};
std::atomic<uint32_t> lastHealthyMs{0};
std::atomic<uint32_t> lastTrafficMs{0};

// The onboard LED follows UART TX. Each buffered status line lights it
// for about 120 ms at 9600 baud. Only the HTTP loop schedules flashes.
constexpr uint32_t kPulseSpacingMs = 300;
constexpr uint32_t kHeartbeatMs = 3000;
uint32_t burstStartMs = 0;
unsigned pulsesSent = 0;
bool commandBurst = false;

void startBurst(bool command) {
  burstStartMs = millis();
  pulsesSent = 0;
  commandBurst = command;
}

void updateStatusLed() {
  const uint32_t now = millis();
  const uint32_t elapsed = now - burstStartMs;
  if (elapsed >= kHeartbeatMs) {
    startBurst(false);
    return;
  }
  const unsigned count = commandBurst ? 5 : 3;
  const unsigned slot = elapsed / kPulseSpacingMs;
  // Skip missed slots instead of queueing a backlog after a slow request.
  if (slot >= count || slot < pulsesSent) {
    return;
  }
  pulsesSent = slot + 1;
  if (Serial.availableForWrite() >= 256) {
    Serial.printf("[%lu ms] cinema-door | %s %u/%u | Ethernet ready | last link check %lu ms ago | HTTP active | relay GPIO 32 %s\r\n",
                  now, commandBurst ? "command" : "heartbeat", pulsesSent, count,
                  now - lastHealthyMs.load(), digitalRead(kRelayPin) ? "HIGH" : "LOW");
  }
}

[[noreturn]] void restartWithRelayOff() {
  gpio_set_level(kRelayPin, LOW);
  ESP_ERROR_CHECK(gpio_hold_en(kRelayPin));
  esp_restart();
}

void resetController() {
  digitalWrite(kChipSelect, HIGH);
  digitalWrite(kReset, LOW);
  delay(250);
  digitalWrite(kReset, HIGH);
  delay(100);
}

// A wedged packet path can leave both the PHY and the SPI bus responsive.
// Only enforce the local gateway heartbeat once it has actually replied.
void monitorGateway() {
  IPAddress gateway = Ethernet.gatewayIP();
  if (gateway == IPAddress()) {
    return;
  }
  esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
  gateway.to_ip_addr_t(&config.target_addr);
  config.count = ESP_PING_COUNT_INFINITE;
  config.interval_ms = 1000;
  config.timeout_ms = 700;
  esp_ping_callbacks_t callbacks = {};
  callbacks.on_ping_success = [](esp_ping_handle_t, void *) {
    if (lastTrafficMs.exchange(millis()) == 0) {
      Serial.println("Gateway heartbeat active");
    }
  };
  esp_ping_handle_t session = nullptr;
  ESP_ERROR_CHECK(esp_ping_new_session(&config, &callbacks, &session));
  ESP_ERROR_CHECK(esp_ping_start(session));
}

bool trafficTimedOut() {
  const uint32_t last = lastTrafficMs.load();
  return last && millis() - last >= kLossGraceMs;
}

bool receiverEnabled() {
  // ECON1 is bank independent. The driver's SPI transaction leaves the
  // current bank untouched. Both 0x00 and 0xff indicate a failed read here.
  uint8_t control = 0;
  ethernetDriver.read(ENC28J60_SPI_CMD_RCR, ENC28J60_ECON1, &control, 1);
  return (control & (ECON1_RXRST | ECON1_RXEN)) == ECON1_RXEN;
}

bool controllerResponding() {
  // AUTOINC stays set even with the cable removed. A missing controller
  // may read all ones, so reject the powered-down state too.
  uint8_t control = 0;
  ethernetDriver.read(ENC28J60_SPI_CMD_RCR, ENC28J60_ECON2, &control, 1);
  return (control & (ECON2_AUTOINC | ECON2_PWRSV)) == ECON2_AUTOINC;
}

// A single bad sample restarts the healthy interval. It never extends
// the grace period, which is measured from the last known good poll.
class StableLink {
 public:
  bool update(bool healthy) {
    if (!healthy || !checking) {
      since = millis();
      checking = healthy;
    }
    return checking && millis() - since >= kStableMs;
  }

 private:
  uint32_t since = 0;
  bool checking = false;
};
}  // namespace

// The watchdog interrupt must not wait for the scheduler, SPI or a mutex.
extern "C" void IRAM_ATTR esp_task_wdt_isr_user_handler() {
  REG_WRITE(GPIO_OUT1_W1TC_REG, 1UL << (kRelayPin - 32));
}

void initDoorRelay() {
  // Preload the inactive level before enabling the output driver.
  gpio_set_level(kRelayPin, LOW);
  pinMode(kRelayPin, OUTPUT);
  // Release the software-restart hold only after restoring the LOW output.
  ESP_ERROR_CHECK(gpio_hold_dis(kRelayPin));
  writeDoorRelay(false);
}

void writeDoorRelay(bool on) {
  digitalWrite(kRelayPin, on ? HIGH : LOW);
  if (on) {
    startBurst(true);
  }
  if (Serial.availableForWrite() >= 64) {
    Serial.printf("[%lu ms] Relay 1 %s, GPIO %d reads %s\n", millis(), on ? "ON" : "OFF",
                  kRelayPin, digitalRead(kRelayPin) ? "HIGH" : "LOW");
  }
}

void connectEthernet() {
  const esp_task_wdt_config_t watchdog = {
      .timeout_ms = 8000, .idle_core_mask = 1, .trigger_panic = true};
  ESP_ERROR_CHECK(esp_task_wdt_reconfigure(&watchdog));
  ESP_ERROR_CHECK(esp_task_wdt_add(nullptr));
  gpio_set_level(kChipSelect, HIGH);
  pinMode(kChipSelect, OUTPUT);
  gpio_set_level(kReset, LOW);
  pinMode(kReset, OUTPUT);

  // Hold the ENC28J60 in reset while power settles. esp_restart() reports
  // ESP_RST_SW on the next boot, so this delay and restart run only once.
  const esp_reset_reason_t reason = esp_reset_reason();
  Serial.printf("Boot reset reason %d\n", static_cast<int>(reason));
  if (reason == ESP_RST_POWERON || reason == ESP_RST_BROWNOUT) {
    Serial.println("Power startup, waiting before one software restart");
    delay(kPowerSettleMs);
    restartWithRelayOff();
  }

  Network.onEvent([](arduino_event_id_t event) {
    if (event == ARDUINO_EVENT_ETH_START) {
      Ethernet.setHostname(ETH_HOSTNAME);
    } else if (event == ARDUINO_EVENT_ETH_GOT_IP) {
      Serial.printf("ENC28J60 %s at %s\n", Ethernet.macAddress().c_str(),
                    Ethernet.localIP().toString().c_str());
    } else if (event == ARDUINO_EVENT_ETH_DISCONNECTED ||
               event == ARDUINO_EVENT_ETH_LOST_IP || event == ARDUINO_EVENT_ETH_STOP) {
      interrupted = true;
      Serial.println("Ethernet link or IP lost");
    }
  });
  SPI.begin(18, 19, 23, kChipSelect);  // SCK, MISO, MOSI, CS
  ethernetDriver.setSpiFreq(10);
  Ethernet.init(ethernetDriver);

  // Only retry during startup, before accepting any door commands.
  for (unsigned attempt = 1; ; ++attempt) {
    ESP_ERROR_CHECK(esp_task_wdt_reset());
    resetController();
    Ethernet.begin(0UL);  // Wait for DHCP in short intervals under the watchdog.
    const uint32_t start = millis();
    StableLink stable;
    while (Ethernet.getEthHandle() && millis() - start < kStartupTimeoutMs) {
      ESP_ERROR_CHECK(esp_task_wdt_reset());
      if (stable.update(!interrupted.exchange(false) && Ethernet.connected() &&
                        Ethernet.hasIP() && receiverEnabled())) {
        lastHealthyMs = millis();
        monitorGateway();
        startBurst(false);
        return;
      }
      delay(kSampleMs);
    }
    if (Ethernet.getEthHandle() == nullptr) {
      // A failed install leaves the driver's MAC and PHY allocated.
      ethernetDriver.end();
      if (attempt >= kMaxInstallAttempts) {
        Serial.println("ENC28J60 install retries exhausted, restarting with relay off");
        restartWithRelayOff();
      }
      Serial.println("ENC28J60 initialization failed, retrying");
    } else {
      // EthernetESP32 1.1.0 lacks the PHY set_link callback used by
      // esp_eth_stop on an active link. Avoid tearing down a live driver.
      Serial.println("Ethernet startup timed out, restarting with relay off");
      restartWithRelayOff();
    }
    delay(2000);
  }
}

void pollEthernet() {
  ESP_ERROR_CHECK(esp_task_wdt_reset());
  if (!ethernetReady()) {
    return;
  }
  if (millis() - lastHealthyMs.load() >= kSampleMs) {
    if (!Ethernet.connected() || !Ethernet.hasIP() || !receiverEnabled()) {
      interrupted = true;
      return;
    }
    lastHealthyMs = millis();
  }
  updateStatusLed();
}

bool ethernetReady() {
  return !interrupted && !ethernetFailed();
}

bool ethernetFailed() {
  // Called by the relay task. Never wait on SPI or the HTTP task here.
  const uint32_t last = lastHealthyMs.load();
  return millis() - last >= kLossGraceMs || trafficTimedOut();
}

void recordHttpTraffic() {
  // Successful local TCP connections prove the packet path still works
  // even when the gateway is busy or rate-limiting ping replies.
  if (lastTrafficMs.load()) {
    lastTrafficMs = millis();
  }
}

void recoverEthernet(void (*failOff)()) {
  Serial.printf("[%lu ms] Ethernet interrupted, checking link\n", millis());
  const uint32_t start = millis();
  uint32_t lastOffline = start;
  unsigned failedReads = 0;
  bool confirmed = false;
  StableLink stable;
  while (millis() - start < kReconnectTimeoutMs) {
    ESP_ERROR_CHECK(esp_task_wdt_reset());
    // The driver disables RX while the cable is out. Let it restore the
    // link and DHCP lease in place. Only expect RX on a live link.
    const bool link = Ethernet.connected();
    const bool controllerOk = link ? receiverEnabled() : controllerResponding();
    failedReads = controllerOk ? 0 : failedReads + 1;
    const bool online = link && Ethernet.hasIP() && controllerOk;
    if (!online) {
      lastOffline = millis();
    }
    if (!confirmed && ethernetFailed()) {
      failOff();
      confirmed = true;
      Serial.printf("[%lu ms] Ethernet watchdog tripped, relay off\n", millis());
    }
    if (stable.update(!interrupted.exchange(false) && online && !trafficTimedOut())) {
      lastHealthyMs = millis();
      Serial.printf("[%lu ms] Ethernet recovered without reboot\n", millis());
      startBurst(false);
      return;
    }
    if (confirmed && (failedReads >= 3 || (trafficTimedOut() && millis() - lastOffline >= 2000))) {
      break;
    }
    delay(kSampleMs);
  }
  failOff();
  Serial.println("Ethernet unresponsive, restarting with relay off");
  restartWithRelayOff();
}

#else
#include "I2C_Driver.h"
#include "WS_ETH.h"
#include "WS_GPIO.h"
#include "WS_Relay.h"

void initDoorRelay() {
  GPIO_Init();
  I2C_Init();
  Relay_Init();
  Relay_CHxs_PinState(0x00);
  for (bool &flag : Relay_Flag) {
    flag = false;
  }
}

void writeDoorRelay(bool on) {
  if (Relay_Flag[0] != on) {
    Relay_CHx(1, on);
    Relay_Flag[0] = on;
  }
}

void connectEthernet() {
  WS_ETH_Init(ETH_HOSTNAME);
}

void pollEthernet() {}
bool ethernetReady() { return true; }
bool ethernetFailed() { return false; }
void recordHttpTraffic() {}
void recoverEthernet(void (*)()) {}
#endif
