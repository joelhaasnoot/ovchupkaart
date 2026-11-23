// OVchupkaart — tap the Cheap Yellow Display, get a random OV validator response.
// With a PN532 attached, tapping a real card or phone checks it in and out.

#include <Arduino.h>
#include <Preferences.h>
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
// each OV-chipkaart a pretend saldo that goes down with every ride. The table
// is saved to flash (NVS) after every tap, so it survives a reboot.
struct CardState {
  uint8_t uid[10];
  uint8_t uidLen;
  bool used;
  bool checkedIn;
  uint32_t lastTap;  // millis(); meaningless after a reboot, so reset on load
  int balance;       // cents
};

CardState cards[16];

// Bump when CardState or the table size changes, so old saves are ignored.
constexpr uint32_t CARD_STORE_VERSION = 1;
Preferences store;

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

void showResponse(int idx, int fare, int balance, const char* extra = nullptr) {
  lastResponse = idx;
  const Response& r = RESPONSES[idx];

  char clock[6];
  formatClock(clock, sizeof(clock));
  uiDrawResponse(r, clock, fare, balance, extra);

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

void printUid(const uint8_t* uid, uint8_t len) {
  for (int i = 0; i < len; i++) {
    Serial.printf("%02X", uid[i]);
  }
}

void loadCards() {
  store.begin("ovchupkaart", false);
  if (store.getUInt("version", 0) != CARD_STORE_VERSION ||
      store.getBytesLength("cards") != sizeof(cards)) {
    Serial.println("Cards: no saved state");
    return;
  }
  store.getBytes("cards", cards, sizeof(cards));
  int used = 0;
  for (CardState& c : cards) {
    c.lastTap = 0;
    if (c.used) {
      used++;
    }
  }
  Serial.printf("Cards: loaded %d from flash\n", used);
}

void saveCards() {
  uint32_t t = millis();
  store.putBytes("cards", cards, sizeof(cards));
  store.putUInt("version", CARD_STORE_VERSION);
  Serial.printf("Cards: saved in %lu ms\n", (unsigned long)(millis() - t));
}

void clearCards() {
  memset(cards, 0, sizeof(cards));
  saveCards();
}

void listCards() {
  int used = 0;
  for (const CardState& c : cards) {
    if (!c.used) {
      continue;
    }
    used++;
    Serial.print("  ");
    printUid(c.uid, c.uidLen);
    Serial.printf("  %s  saldo %d,%02d\n", c.checkedIn ? "ingecheckt" : "uitgecheckt",
                  c.balance / 100, c.balance % 100);
  }
  Serial.printf("Cards: %d known\n", used);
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
  printUid(tap.uid, tap.uidLen);
  const char* kinds[] = {"OV-chipkaart", "payment", "NS ticket", "unsupported", "read error"};
  Serial.printf(" -> %s%s", kinds[(int)tap.kind], tap.randomUid ? " (random UID)" : "");
  if (tap.expiry == EXPIRY_UNREADABLE) {
    Serial.print(", expiry unreadable");
  } else if (tap.expiry) {
    Serial.printf(", expires 20%02lu-%02lu", (unsigned long)(tap.expiry / 10000),
                  (unsigned long)(tap.expiry / 100 % 100));
  }
  Serial.println();

  // Bank cards: show the expiry date on every screen, if the card gave one.
  char expires[28] = "";
  bool hasExpiry = tap.expiry && tap.expiry != EXPIRY_UNREADABLE &&
                   (tap.kind == CardKind::Payment || tap.kind == CardKind::OvChipkaart);
  if (hasExpiry) {
    // "Verliep ..." once the date has passed, "Geldig tot ..." while still valid.
    const char* verb = tap.expiry < firmwareDate() ? "Verliep" : "Geldig tot";
    if (tap.kind == CardKind::OvChipkaart) {
      // The OV-chipkaart gives a full date: "Verliep 23-08-2022".
      snprintf(expires, sizeof(expires), "%s %02lu-%02lu-20%02lu", verb,
               (unsigned long)(tap.expiry % 100), (unsigned long)(tap.expiry / 100 % 100),
               (unsigned long)(tap.expiry / 10000));
    } else {
      // Bank cards give only month and year: "Verliep 08-2022".
      snprintf(expires, sizeof(expires), "%s %02lu-20%02lu", verb,
               (unsigned long)(tap.expiry / 100 % 100), (unsigned long)(tap.expiry / 10000));
    }
  }
  auto show = [&](int idx, int fare, int balance) { showResponse(idx, fare, balance, expires); };

  switch (tap.kind) {
    case CardKind::ReadError:
      show(R_PROBEER_OPNIEUW, 0, 0);
      return;
    case CardKind::Unsupported:
      show(R_NIET_GESCHIKT, 0, 0);
      return;
    case CardKind::NsTicket:
      show(R_WELKOM_NS, 0, 0);
      return;
    case CardKind::Payment:
      if (tap.expiry != 0 && tap.expiry < firmwareDate()) {
        show(R_VERLOPEN, 0, 0);
        return;
      }
      if (tap.randomUid) {
        // Phones and many bank cards change UID every tap, so the validator
        // can't know whether this is a check-in or check-out: "OK".
        show(R_OK_CREDITCARD, 0, 0);
        return;
      }
      break;
    case CardKind::OvChipkaart:
      if (tap.expiry == EXPIRY_UNREADABLE) {
        show(R_PROBEER_OPNIEUW, 0, 0);  // card there but sector 0 didn't read
        return;
      }
      if (tap.expiry != 0 && tap.expiry < firmwareDate()) {
        show(R_VERLOPEN, 0, 0);
        return;
      }
      break;
  }

  uint32_t now = millis();
  CardState& c = cardFor(tap);
  bool repeat = c.lastTap != 0 && now - c.lastTap < REPEAT_TAP_MS;
  c.lastTap = now;
  bool ov = (tap.kind == CardKind::OvChipkaart);

  if (repeat) {
    show(c.checkedIn ? R_AL_INGECHECKT : R_AL_UITGECHECKT, 0, 0);
  } else if (!c.checkedIn) {
    if (ov && c.balance < MIN_CHECKIN_BALANCE) {
      show(R_SALDO_TE_LAAG, 0, 0);
    } else {
      c.checkedIn = true;
      show(ov ? R_IN_OV : R_IN_BETAALPAS, 0, 0);
    }
  } else {
    c.checkedIn = false;
    int fare = min<int>(90 + randomBelow(300), c.balance);
    c.balance -= fare;
    show(ov ? R_UIT_OV : R_UIT_BETAALPAS, fare, c.balance);
  }
  // After the screen is up, so a slow flash write never delays the response.
  saveCards();
}

// --- Serial commands ----------------------------------------------------------
// For testing without a reader:
//   ov <hex uid>    fake an OV-chipkaart tap     (e.g. "ov 04A1B2C3")
//   pay <hex uid>   fake a bank card tap (fixed UID)
//   cards           list saved cards
//   clear           forget all cards
bool parseHexUid(const char* s, CardTap& tap) {
  tap.uidLen = 0;
  while (*s && tap.uidLen < sizeof(tap.uid)) {
    unsigned int b;
    if (!isxdigit((unsigned char)s[0]) || !isxdigit((unsigned char)s[1]) ||
        sscanf(s, "%2x", &b) != 1) {
      return false;
    }
    tap.uid[tap.uidLen++] = b;
    s += 2;
  }
  return *s == '\0' && tap.uidLen >= 4;
}

void runCommand(char* line) {
  char* arg = strchr(line, ' ');
  if (arg) {
    *arg++ = '\0';
  }
  bool ov = strcmp(line, "ov") == 0;
  if (ov || strcmp(line, "pay") == 0) {
    CardTap tap = {};
    if (!arg || !parseHexUid(arg, tap)) {
      Serial.println("Usage: ov|pay <uid: 4 to 10 bytes in hex>");
      return;
    }
    tap.kind = ov ? CardKind::OvChipkaart : CardKind::Payment;
    tap.atqa = ov ? 0x0004 : 0x0044;
    tap.sak = ov ? 0x08 : 0x20;
    tap.randomUid = !ov && tap.uidLen == 4 && tap.uid[0] == 0x08;
    handleCard(tap);
  } else if (strcmp(line, "cards") == 0) {
    listCards();
  } else if (strcmp(line, "clear") == 0) {
    clearCards();
    Serial.println("Cards: cleared");
  } else if (line[0] != '\0') {
    Serial.println("Commands: ov <uid>, pay <uid>, cards, clear");
  }
}

void pollSerial() {
  static char buf[48];
  static size_t len = 0;
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\r' || ch == '\n') {
      buf[len] = '\0';
      runCommand(buf);
      len = 0;
    } else if (len < sizeof(buf) - 1) {
      buf[len++] = ch;
    }
  }
}

// The reader can be plugged in later: while it's missing, look again every
// few seconds.
constexpr uint32_t READER_RETRY_MS = 5000;
uint32_t lastReaderTry = 0;

void connectReader() {
  lastReaderTry = millis();
  if (reader.begin(NFC_SDA, NFC_SCL)) {
    Serial.printf("PN532 found, firmware %08lX (longest clock stretch %lu us)\n",
                  (unsigned long)reader.firmware(), (unsigned long)reader.maxClockStretchUs());
  } else {
    Serial.println("No PN532 found on I2C (SDA 27, SCL 22): touch-only mode, retrying");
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
  loadCards();

  tft.init();
  tft.setRotation(1);  // landscape, USB connector on the right
  uiBegin(tft);

  touchSpi.begin(TOUCH_CLK, TOUCH_MISO, TOUCH_MOSI, TOUCH_CS);
  touch.begin(touchSpi);
  touch.setRotation(1);

  connectReader();

  stopIndex = randomBelow(STOP_COUNT);
  lastClockMinute = currentMinute();
  showIdle();
}

void loop() {
  uint32_t now = millis();
  beeper.update();

  if (!reader.present() && state == State::Idle && now - lastReaderTry >= READER_RETRY_MS) {
    connectReader();
    now = millis();
  }

  CardTap tap;
  if (reader.poll(tap)) {
    handleCard(tap);
  }
  pollSerial();
  now = millis();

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
