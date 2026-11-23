// OVchupkaart — tap the Cheap Yellow Display, get a random OV validator response.
// With a PN532 attached, tapping a real card or phone checks it in and out.

#include <Arduino.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>

#include "nfc.h"
#include "screens.h"

// --- CYD (ESP32-2432S028R) pins --------------------------------------------
constexpr int TOUCH_IRQ = 36;
constexpr int TOUCH_MOSI = 32;
constexpr int TOUCH_MISO = 39;
constexpr int TOUCH_CLK = 25;
constexpr int TOUCH_CS = 33;
constexpr int LED_R = 4;  // RGB LED, active LOW
constexpr int LED_G = 16;
constexpr int LED_B = 17;
constexpr int SPEAKER = 26;
constexpr int NFC_SDA = 27;  // PN532 in I2C mode on the CN1 connector
constexpr int NFC_SCL = 22;

// --- Behaviour ---------------------------------------------------------------
constexpr uint32_t RESPONSE_MS = 4000;     // how long a response stays up
constexpr uint32_t LONG_PRESS_MS = 2500;   // hold to toggle the idle style
constexpr uint32_t RELEASE_MS = 120;       // touch must be gone this long to count as released
constexpr uint32_t BEEP_FREQ = 2400;
constexpr uint32_t BEEP_ON_MS = 110;
constexpr uint32_t BEEP_GAP_MS = 90;
constexpr int BEEP_CHANNEL = 0;
constexpr uint32_t REPEAT_TAP_MS = 4000;   // same card again this soon = "U bent al ..."
constexpr int MIN_CHECKIN_BALANCE = 400;   // instaptarief bus: € 4,00

const char* const STOPS[] = {
  "Leeuwarden, Station",
  "Sneek, Station",
  "Drachten, Busstation",
  "Heerenveen, Station",
  "Harlingen, Haven",
  "Maastricht, Station",
  "Heerlen, Station",
  "Sittard, Station",
  "Roermond, Station",
  "Venlo, Station",
  "Valkenburg, Station",
  "Loon op Zand, Busstation",
  "Sprang-Capelle, Sprang Kruispunt",
  "'s-Hertogenbosch, Onderwijsboulevard",
};
constexpr size_t STOP_COUNT = sizeof(STOPS) / sizeof(STOPS[0]);

TFT_eSPI tft;
SPIClass touchSpi(VSPI);
XPT2046_Touchscreen touch(TOUCH_CS, TOUCH_IRQ);

// --- Non-blocking beeper ----------------------------------------------------
class Beeper {
 public:
  void begin() {
    ledcSetup(BEEP_CHANNEL, BEEP_FREQ, 8);
    ledcAttachPin(SPEAKER, BEEP_CHANNEL);
    ledcWriteTone(BEEP_CHANNEL, 0);
  }

  void start(uint8_t count) {
    ledcWriteTone(BEEP_CHANNEL, 0);
    remaining_ = count;
    on_ = false;
    nextAt_ = millis();
  }

  void update() {
    if (remaining_ == 0 && !on_) {
      return;
    }
    uint32_t now = millis();
    if ((int32_t)(now - nextAt_) < 0) {
      return;
    }
    if (on_) {
      ledcWriteTone(BEEP_CHANNEL, 0);
      on_ = false;
      remaining_--;
      nextAt_ = now + BEEP_GAP_MS;
    } else {
      ledcWriteTone(BEEP_CHANNEL, BEEP_FREQ);
      on_ = true;
      nextAt_ = now + BEEP_ON_MS;
    }
  }

 private:
  uint8_t remaining_ = 0;
  bool on_ = false;
  uint32_t nextAt_ = 0;
};

Beeper beeper;
CardReader reader;

// --- Simulated card state -----------------------------------------------------
// Remembers recently seen cards (by UID) so they alternate IN / UIT, and gives
// each OV-chipkaart a pretend saldo that goes down with every ride.
struct CardState {
  uint8_t uid[10];
  uint8_t uidLen;
  bool used;
  bool checkedIn;
  uint32_t lastTap;
  int balance;  // cents
};

CardState cards[16];

// --- Helpers ----------------------------------------------------------------
void setLed(bool r, bool g, bool b) {
  digitalWrite(LED_R, r ? LOW : HIGH);
  digitalWrite(LED_G, g ? LOW : HIGH);
  digitalWrite(LED_B, b ? LOW : HIGH);
}

// No RTC on the board: the clock starts at the firmware build time.
uint32_t bootSecondsOfDay() {
  const char* t = __TIME__;  // "HH:MM:SS"
  return ((t[0] - '0') * 10 + (t[1] - '0')) * 3600 +
         ((t[3] - '0') * 10 + (t[4] - '0')) * 60 +
         ((t[6] - '0') * 10 + (t[7] - '0'));
}

uint32_t currentMinute() {
  return ((bootSecondsOfDay() + millis() / 1000) / 60) % (24 * 60);
}

void formatClock(char* buf, size_t len) {
  uint32_t m = currentMinute();
  snprintf(buf, len, "%02lu:%02lu", (unsigned long)(m / 60), (unsigned long)(m % 60));
}

uint32_t randomBelow(uint32_t n) {
  return esp_random() % n;
}

// --- State --------------------------------------------------------------------
enum class State { Idle, Response };

State state = State::Idle;
IdleStyle idleStyle = IdleStyle::Blue;
size_t stopIndex = 0;
int lastResponse = -1;
uint32_t responseShownAt = 0;
uint32_t lastClockMinute = 0;

bool pressed = false;
bool longPressHandled = false;
uint32_t pressStartedAt = 0;
uint32_t lastTouchSeenAt = 0;

void showIdle() {
  char clock[6];
  formatClock(clock, sizeof(clock));
  uiDrawIdle(idleStyle, STOPS[stopIndex], clock);
  setLed(false, false, false);
  state = State::Idle;
}

void showResponse(int idx, int fare, int balance) {
  lastResponse = idx;
  const Response& r = RESPONSES[idx];

  char clock[6];
  formatClock(clock, sizeof(clock));
  uiDrawResponse(r, clock, fare, balance);

  if (r.tone == Tone::Success) {
    setLed(false, true, false);
  } else {
    setLed(true, false, false);
  }
  beeper.start(r.beeps);

  Serial.printf("Response #%d: %s / %s\n", idx, r.title, r.subtitle ? r.subtitle : "");
  responseShownAt = millis();
  state = State::Response;
}

void showRandomResponse() {
  // Pick a random response, never the same one twice in a row.
  int idx;
  if (lastResponse < 0) {
    idx = randomBelow(RESPONSE_COUNT);
  } else {
    idx = randomBelow(RESPONSE_COUNT - 1);
    if (idx >= lastResponse) {
      idx++;
    }
  }
  int fare = (randomBelow(5) == 0) ? 0 : 90 + randomBelow(400);
  int balance = 150 + randomBelow(6000);
  showResponse(idx, fare, balance);
}

CardState& cardFor(const CardTap& tap) {
  CardState* oldest = &cards[0];
  for (CardState& c : cards) {
    if (c.used && c.uidLen == tap.uidLen && memcmp(c.uid, tap.uid, tap.uidLen) == 0) {
      return c;
    }
    if (!c.used || (oldest->used && c.lastTap < oldest->lastTap)) {
      oldest = &c;
    }
  }
  // New card (or evict the least recently used one).
  CardState& c = *oldest;
  memcpy(c.uid, tap.uid, tap.uidLen);
  c.uidLen = tap.uidLen;
  c.used = true;
  c.checkedIn = false;
  c.lastTap = 0;
  c.balance = 300 + randomBelow(4200);  // some cards start below the instaptarief
  return c;
}

void handleCard(const CardTap& tap) {
  Serial.printf("Card: ATQA %04X SAK %02X UID ", tap.atqa, tap.sak);
  for (int i = 0; i < tap.uidLen; i++) {
    Serial.printf("%02X", tap.uid[i]);
  }
  const char* kinds[] = {"OV-chipkaart", "payment", "unsupported", "read error"};
  Serial.printf(" -> %s%s\n", kinds[(int)tap.kind], tap.randomUid ? " (random UID)" : "");

  switch (tap.kind) {
    case CardKind::ReadError:
      showResponse(R_PROBEER_OPNIEUW, 0, 0);
      return;
    case CardKind::Unsupported:
      showResponse(R_NIET_GESCHIKT, 0, 0);
      return;
    case CardKind::Payment:
      if (tap.randomUid) {
        // Phones and many bank cards change UID every tap, so the validator
        // can't know whether this is a check-in or check-out: "OK".
        showResponse(R_OK_CREDITCARD, 0, 0);
        return;
      }
      break;
    case CardKind::OvChipkaart:
      break;
  }

  uint32_t now = millis();
  CardState& c = cardFor(tap);
  bool repeat = c.lastTap != 0 && now - c.lastTap < REPEAT_TAP_MS;
  c.lastTap = now;
  bool ov = (tap.kind == CardKind::OvChipkaart);

  if (repeat) {
    showResponse(c.checkedIn ? R_AL_INGECHECKT : R_AL_UITGECHECKT, 0, 0);
  } else if (!c.checkedIn) {
    if (ov && c.balance < MIN_CHECKIN_BALANCE) {
      showResponse(R_SALDO_TE_LAAG, 0, 0);
      return;
    }
    c.checkedIn = true;
    showResponse(ov ? R_IN_OV : R_IN_BETAALPAS, 0, 0);
  } else {
    c.checkedIn = false;
    int fare = min<int>(90 + randomBelow(300), c.balance);
    c.balance -= fare;
    showResponse(ov ? R_UIT_OV : R_UIT_BETAALPAS, fare, c.balance);
  }
}

// --- Arduino ------------------------------------------------------------------
void setup() {
  Serial.begin(115200);

  pinMode(LED_R, OUTPUT);
  pinMode(LED_G, OUTPUT);
  pinMode(LED_B, OUTPUT);
  setLed(false, false, false);

  beeper.begin();

  tft.init();
  tft.setRotation(1);  // landscape, USB connector on the right
  uiBegin(tft);

  touchSpi.begin(TOUCH_CLK, TOUCH_MISO, TOUCH_MOSI, TOUCH_CS);
  touch.begin(touchSpi);
  touch.setRotation(1);

  if (reader.begin(NFC_SDA, NFC_SCL)) {
    Serial.printf("PN532 found, firmware %08lX\n", (unsigned long)reader.firmware());
  } else {
    Serial.println("No PN532 found on I2C (SDA 27, SCL 22): touch-only mode");
  }

  stopIndex = randomBelow(STOP_COUNT);
  lastClockMinute = currentMinute();
  showIdle();
}

void loop() {
  uint32_t now = millis();
  beeper.update();

  CardTap tap;
  if (reader.poll(tap)) {
    handleCard(tap);
    now = millis();
  }

  // Touch handling with release debounce: one response per tap.
  if (touch.touched()) {
    lastTouchSeenAt = now;
    if (!pressed) {
      pressed = true;
      longPressHandled = false;
      pressStartedAt = now;
      showRandomResponse();
    } else if (!longPressHandled && now - pressStartedAt >= LONG_PRESS_MS) {
      longPressHandled = true;
      idleStyle = (idleStyle == IdleStyle::Blue) ? IdleStyle::Black : IdleStyle::Blue;
      beeper.start(1);
      showIdle();
    }
  } else if (pressed && now - lastTouchSeenAt >= RELEASE_MS) {
    pressed = false;
    if (longPressHandled) {
      // Don't let the long-press release immediately time out the idle screen.
      responseShownAt = now;
    }
  }

  // Back to idle after a while; the "bus" moves on to the next stop.
  if (state == State::Response && !pressed && now - responseShownAt >= RESPONSE_MS) {
    stopIndex = (stopIndex + 1) % STOP_COUNT;
    showIdle();
  }

  // Keep the clock ticking.
  uint32_t minute = currentMinute();
  if (minute != lastClockMinute) {
    lastClockMinute = minute;
    char clock[6];
    formatClock(clock, sizeof(clock));
    uiUpdateClock(clock);
  }
}
