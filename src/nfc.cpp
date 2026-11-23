#include "nfc.h"

#include <driver/gpio.h>
#include <esp_random.h>

namespace {

constexpr uint8_t PN532_ADDR = 0x24;
constexpr uint8_t TFI_HOST = 0xD4;
constexpr uint8_t TFI_PN532 = 0xD5;

constexpr uint8_t CMD_GET_FIRMWARE = 0x02;
constexpr uint8_t CMD_SAM_CONFIG = 0x14;
constexpr uint8_t CMD_RF_CONFIG = 0x32;
constexpr uint8_t CMD_IN_DATA_EXCHANGE = 0x40;
constexpr uint8_t CMD_IN_LIST_PASSIVE = 0x4A;
constexpr uint8_t CMD_IN_RELEASE = 0x52;

constexpr uint32_t REMOVAL_POLL_MS = 250;
constexpr uint8_t REMOVAL_EMPTY_POLLS = 2;
// A card lifted slowly drops out at the edge of the field and comes back. If
// the same card reappears this soon after it was last seen, it's the same tap.
constexpr uint32_t REAPPEAR_IGNORE_MS = 2000;

// Largest normal information frame: status + preamble/start (3) + LEN/LCS (2)
// + 255 bytes (TFI, cmd, data) + DCS + postamble.
constexpr int MAX_READ = 263;

// Bit-banged I2C master. While the PN532 is busy it holds SCL low ("clock
// stretching") for longer than the ESP32's I2C peripheral tolerates: the
// hardware gives up mid-byte (i2cRead error 263) and the PN532 then NACKs
// everything until it is power-cycled. In software we can just wait.
class SoftI2C {
 public:
  void begin(int sda, int scl) {
    sda_ = (gpio_num_t)sda;
    scl_ = (gpio_num_t)scl;
    for (gpio_num_t pin : {sda_, scl_}) {
      gpio_reset_pin(pin);
      gpio_set_level(pin, 1);
      gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT_OD);
    }
    recover();
  }

  // Clock out whatever byte a slave may be stuck in the middle of, then STOP.
  void recover() {
    sdaRelease();
    for (int i = 0; i < 9; i++) {
      sclLow();
      wait();
      sclHigh();
      wait();
    }
    stop();
  }

  bool write(uint8_t addr, const uint8_t* data, size_t len) {
    bool ok = start() && writeByte(addr << 1);
    for (size_t i = 0; ok && i < len; i++) {
      ok = writeByte(data[i]);
    }
    stop();
    return ok;
  }

  bool read(uint8_t addr, uint8_t* buf, size_t len) {
    bool ok = start() && writeByte(addr << 1 | 1);
    for (size_t i = 0; ok && i < len; i++) {
      ok = readByte(buf[i], i + 1 < len);  // NACK the last byte
    }
    stop();
    return ok;
  }

  uint32_t maxStretchUs = 0;

 private:
  static constexpr uint32_t HALF_PERIOD_US = 4;  // roughly 80 kHz
  static constexpr uint32_t STRETCH_TIMEOUT_US = 100000;

  void wait() { delayMicroseconds(HALF_PERIOD_US); }
  void sdaLow() { gpio_set_level(sda_, 0); }
  void sdaRelease() { gpio_set_level(sda_, 1); }
  void sclLow() { gpio_set_level(scl_, 0); }

  // Release SCL and wait for the slave to let go of it.
  bool sclHigh() {
    gpio_set_level(scl_, 1);
    uint32_t start = micros();
    while (!gpio_get_level(scl_)) {
      if (micros() - start > STRETCH_TIMEOUT_US) {
        return false;
      }
    }
    uint32_t waited = micros() - start;
    if (waited > maxStretchUs) {
      maxStretchUs = waited;
    }
    return true;
  }

  bool start() {
    sdaRelease();
    if (!sclHigh()) {
      return false;
    }
    wait();
    sdaLow();
    wait();
    sclLow();
    wait();
    return true;
  }

  void stop() {
    sdaLow();
    wait();
    sclHigh();
    wait();
    sdaRelease();
    wait();
  }

  bool writeByte(uint8_t b) {
    for (int i = 7; i >= 0; i--) {
      if ((b >> i) & 1) {
        sdaRelease();
      } else {
        sdaLow();
      }
      wait();
      if (!sclHigh()) {
        return false;
      }
      wait();
      sclLow();
    }
    sdaRelease();
    wait();
    if (!sclHigh()) {
      return false;
    }
    bool ack = gpio_get_level(sda_) == 0;
    wait();
    sclLow();
    return ack;
  }

  bool readByte(uint8_t& b, bool ack) {
    sdaRelease();
    b = 0;
    for (int i = 0; i < 8; i++) {
      wait();
      if (!sclHigh()) {
        return false;
      }
      wait();
      b = (b << 1) | gpio_get_level(sda_);
      sclLow();
    }
    if (ack) {
      sdaLow();
    }
    wait();
    if (!sclHigh()) {
      return false;
    }
    wait();
    sclLow();
    sdaRelease();
    return true;
  }

  gpio_num_t sda_ = GPIO_NUM_NC;
  gpio_num_t scl_ = GPIO_NUM_NC;
};

SoftI2C bus;

}  // namespace

uint32_t CardReader::maxClockStretchUs() const {
  return bus.maxStretchUs;
}

bool CardReader::begin(int sda, int scl) {
  bus.begin(sda, scl);

  // The first transfer may only wake the PN532 up, so retry a few times.
  uint8_t resp[8];
  const uint8_t getFw[] = {CMD_GET_FIRMWARE};
  int n = -1;
  for (int attempt = 0; attempt < 4 && n < 4; attempt++) {
    n = command(getFw, sizeof(getFw), resp, sizeof(resp), 100);
    if (n < 4) {
      delay(50);
    }
  }
  if (n < 4) {
    return false;
  }
  firmware_ = (uint32_t)resp[0] << 24 | (uint32_t)resp[1] << 16 | (uint32_t)resp[2] << 8 | resp[3];

  // Normal mode, no IRQ line.
  const uint8_t sam[] = {CMD_SAM_CONFIG, 0x01, 0x14, 0x00};
  if (command(sam, sizeof(sam), resp, sizeof(resp), 100) < 0) {
    return false;
  }

  ok_ = true;
  state_ = State::Waiting;
  return startWaiting();
}

bool CardReader::poll(CardTap& tap) {
  if (!ok_) {
    return false;
  }
  uint32_t now = millis();

  if (state_ == State::Waiting) {
    if (!commandPending_) {
      startWaiting();
      return false;
    }
    if (!isReady()) {
      return false;
    }
    uint8_t resp[64];
    int n = readResponse(CMD_IN_LIST_PASSIVE, resp, sizeof(resp));
    commandPending_ = false;
    if (n < 1 || resp[0] == 0) {
      startWaiting();
      return false;
    }
    // resp: NbTg, Tg, ATQA[2], SAK, UIDlen, UID...
    bool reappeared = n >= 6 && n >= 6 + resp[5] && isLastCard(resp + 6, resp[5]) &&
                      now - lastSeen_ < REAPPEAR_IGNORE_MS;
    if (n >= 6 && n >= 6 + resp[5]) {
      lastUidLen_ = min<uint8_t>(resp[5], sizeof(lastUid_));
      memcpy(lastUid_, resp + 6, lastUidLen_);
    }
    if (reappeared) {
      Serial.printf("Card: same card back after %lu ms, same tap\n", (unsigned long)(now - lastSeen_));
    }
    lastSeen_ = now;
    bool got = !reappeared && classify(resp, n, tap);
    // Don't report the same card again until it has left the field.
    state_ = State::Removing;
    emptyPolls_ = 0;
    nextRemovalCheck_ = millis() + REMOVAL_POLL_MS;
    setRetries(0x01);
    return got;
  }

  // Removing: poll briefly until the card has been gone for a couple of checks.
  if ((int32_t)(now - nextRemovalCheck_) < 0) {
    return false;
  }
  nextRemovalCheck_ = now + REMOVAL_POLL_MS;
  resetField();
  const uint8_t list[] = {CMD_IN_LIST_PASSIVE, 0x01, 0x00};
  uint8_t resp[64];
  int n = command(list, sizeof(list), resp, sizeof(resp), 300);
  if (n >= 1 && resp[0] > 0) {
    emptyPolls_ = 0;
    lastSeen_ = millis();
  } else {
    emptyPolls_++;
  }
  if (emptyPolls_ >= REMOVAL_EMPTY_POLLS) {
    state_ = State::Waiting;
    startWaiting();
  }
  return false;
}

// A card that's still in the field stays selected (ACTIVE) and ignores the REQA
// of a new InListPassiveTarget, so it would look removed and then be "tapped"
// again a moment later. Releasing it and briefly switching the RF field off
// resets it to IDLE, so it answers again.
void CardReader::resetField() {
  uint8_t resp[4];
  const uint8_t release[] = {CMD_IN_RELEASE, 0x00};  // 0 = all targets
  command(release, sizeof(release), resp, sizeof(resp), 50);
  const uint8_t fieldOff[] = {CMD_RF_CONFIG, 0x01, 0x00};
  command(fieldOff, sizeof(fieldOff), resp, sizeof(resp), 50);
  delay(5);
  const uint8_t fieldOn[] = {CMD_RF_CONFIG, 0x01, 0x01};
  command(fieldOn, sizeof(fieldOn), resp, sizeof(resp), 50);
  delay(5);  // let the card power up before it's polled
}

// Same UID as the last card, or both random UIDs (a phone gets a new one
// every time it's read).
bool CardReader::isLastCard(const uint8_t* uid, uint8_t len) const {
  bool random = len == 4 && uid[0] == 0x08;
  bool lastRandom = lastUidLen_ == 4 && lastUid_[0] == 0x08;
  if (random && lastRandom) {
    return true;
  }
  return len == lastUidLen_ && memcmp(uid, lastUid_, len) == 0;
}

// --- Card classification -------------------------------------------------------

bool CardReader::classify(const uint8_t* resp, int len, CardTap& tap) {
  // InListPassiveTarget (106 kbps type A): NbTg, Tg, ATQA[2], SAK, UIDlen, UID..., [ATS]
  tap = {};
  if (len < 6 || len < 6 + resp[5]) {
    tap.kind = CardKind::ReadError;
    return true;
  }
  tap.atqa = (uint16_t)resp[2] << 8 | resp[3];
  tap.sak = resp[4];
  tap.uidLen = min<uint8_t>(resp[5], sizeof(tap.uid));
  memcpy(tap.uid, resp + 6, tap.uidLen);
  tap.randomUid = (tap.uidLen == 4 && tap.uid[0] == 0x08);

  if (tap.sak & 0x20) {
    // ISO-DEP: bank cards and phones answer the EMV payment directory select.
    uint8_t fci[MAX_READ];
    int fciLen = 0;
    int ppse = selectPpse(fci, sizeof(fci), fciLen);
    if (ppse > 0) {
      tap.kind = CardKind::Payment;
      tap.expiry = readExpiry(fci, fciLen);
    } else if (ppse < 0) {
      tap.kind = CardKind::ReadError;
    } else if (tap.sak & 0x08) {
      tap.kind = CardKind::OvChipkaart;  // MIFARE Plus/Classic-compatible
    } else {
      tap.kind = CardKind::Unsupported;
    }
  } else if (tap.sak & 0x08) {
    tap.kind = CardKind::OvChipkaart;
    tap.expiry = readOvExpiry();
  } else if (tap.sak == 0x00) {
    tap.kind = CardKind::NsTicket;
  } else {
    tap.kind = CardKind::Unsupported;
  }
  return true;
}

// --- EMV: payment detection and expiry date ------------------------------------
// Only the expiry date is kept. The records that hold it also hold the card
// number: those buffers are wiped after use and nothing from them is logged.

namespace {

bool swOk(const uint8_t* r, int n) {
  return n >= 2 && r[n - 2] == 0x90 && r[n - 1] == 0x00;
}

// Reads a BER-TLV tag (1-3 bytes). Returns the number of bytes used, or 0.
int readTag(const uint8_t* p, int len, uint32_t& tag) {
  if (len < 1) {
    return 0;
  }
  int i = 0;
  tag = p[i];
  if ((p[i++] & 0x1F) == 0x1F) {
    do {
      if (i >= len || i > 3) {
        return 0;
      }
      tag = (tag << 8) | p[i];
    } while (p[i++] & 0x80);
  }
  return i;
}

// Reads a BER-TLV header. Returns its length, or 0 if malformed.
int tlvHeader(const uint8_t* p, int len, uint32_t& tag, int& valueLen, bool& constructed) {
  int i = readTag(p, len, tag);
  if (i == 0 || i >= len) {
    return 0;
  }
  constructed = p[0] & 0x20;
  uint8_t l = p[i++];
  if (l < 0x80) {
    valueLen = l;
  } else if (l == 0x81 && i < len) {
    valueLen = p[i++];
  } else if (l == 0x82 && i + 1 < len) {
    valueLen = (p[i] << 8) | p[i + 1];
    i += 2;
  } else {
    return 0;
  }
  if (i + valueLen > len) {
    return 0;
  }
  return i;
}

// Finds `want` anywhere in BER-TLV data, including inside templates.
const uint8_t* findTag(const uint8_t* p, int len, uint32_t want, int& outLen) {
  int i = 0;
  while (i < len) {
    if (p[i] == 0x00 || p[i] == 0xFF) {  // padding between objects
      i++;
      continue;
    }
    uint32_t tag;
    int valueLen;
    bool constructed;
    int h = tlvHeader(p + i, len - i, tag, valueLen, constructed);
    if (h == 0) {
      return nullptr;
    }
    if (tag == want) {
      outLen = valueLen;
      return p + i + h;
    }
    if (constructed) {
      const uint8_t* found = findTag(p + i + h, valueLen, want, outLen);
      if (found) {
        return found;
      }
    }
    i += h + valueLen;
  }
  return nullptr;
}

uint8_t bcd(uint8_t b) {
  return (b >> 4) * 10 + (b & 0x0F);
}

uint32_t validDate(uint32_t yy, uint32_t mm, uint32_t dd) {
  if (mm < 1 || mm > 12 || dd < 1 || dd > 31) {
    return 0;
  }
  return yy * 10000 + mm * 100 + dd;
}

// Expiry as YYMMDD: tag 5F24, or the YYMM after the 'D' separator in the
// track 2 data (57, or 9F6B on Mastercard), valid until the end of that month.
uint32_t findExpiry(const uint8_t* p, int len) {
  int n;
  const uint8_t* v = findTag(p, len, 0x5F24, n);
  if (v && n == 3) {
    return validDate(bcd(v[0]), bcd(v[1]), bcd(v[2]));
  }
  for (uint32_t tag : {0x57u, 0x9F6Bu}) {
    v = findTag(p, len, tag, n);
    if (!v) {
      continue;
    }
    auto nibble = [&](int i) { return (i & 1) ? v[i / 2] & 0x0F : v[i / 2] >> 4; };
    for (int i = 0; i + 4 < n * 2; i++) {
      if (nibble(i) == 0x0D) {
        return validDate(nibble(i + 1) * 10 + nibble(i + 2), nibble(i + 3) * 10 + nibble(i + 4), 31);
      }
    }
  }
  return 0;
}

// What a terminal would fill in for a PDOL entry. Amount 0: nothing is paid.
void terminalValue(uint32_t tag, uint8_t* out, int len) {
  memset(out, 0, len);
  uint32_t today = firmwareDate();
  uint8_t date[3] = {
    (uint8_t)((today / 10000 / 10) << 4 | (today / 10000 % 10)),
    (uint8_t)((today / 100 % 100 / 10) << 4 | (today / 100 % 10)),
    (uint8_t)((today % 100 / 10) << 4 | (today % 10)),
  };
  uint8_t un[4];
  esp_fill_random(un, sizeof(un));
  const uint8_t ttq[] = {0x36, 0x00, 0x40, 0x00};  // qVSDC, contact EMV, online PIN, signature, CDCVM
  const uint8_t nl[] = {0x05, 0x28};
  const uint8_t eur[] = {0x09, 0x78};
  const uint8_t caps[] = {0xE0, 0xF8, 0xC8};
  const uint8_t type[] = {0x22};
  const uint8_t* value = nullptr;
  int valueLen = 0;
  switch (tag) {
    case 0x9F66: value = ttq; valueLen = sizeof(ttq); break;     // terminal transaction qualifiers
    case 0x9F1A: value = nl; valueLen = sizeof(nl); break;       // terminal country
    case 0x5F2A: value = eur; valueLen = sizeof(eur); break;     // currency
    case 0x9A: value = date; valueLen = sizeof(date); break;     // transaction date
    case 0x9F37: value = un; valueLen = sizeof(un); break;       // unpredictable number
    case 0x9F33: value = caps; valueLen = sizeof(caps); break;   // terminal capabilities
    case 0x9F35: value = type; valueLen = sizeof(type); break;   // terminal type
    default: break;                                              // amounts, TVR, ...: zero
  }
  if (value) {
    memcpy(out, value, min(len, valueLen));
  }
}

}  // namespace

uint32_t firmwareDate() {
  // __DATE__ is "Mmm dd yyyy"; without an RTC this is the closest thing to today.
  static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char* d = __DATE__;
  uint32_t month = 1;
  for (int i = 0; i < 12; i++) {
    if (memcmp(months + i * 3, d, 3) == 0) {
      month = i + 1;
    }
  }
  return (atoi(d + 7) % 100) * 10000 + month * 100 + atoi(d + 4);
}

// Sends an APDU to the card. Returns the response length (data + SW1 SW2), or -1.
int CardReader::transceive(const uint8_t* apdu, uint8_t len, uint8_t* out, int maxLen) {
  uint8_t cmd[2 + 112];
  if (len > sizeof(cmd) - 2) {
    return -1;
  }
  cmd[0] = CMD_IN_DATA_EXCHANGE;
  cmd[1] = 0x01;  // target 1
  memcpy(cmd + 2, apdu, len);
  uint8_t resp[MAX_READ];
  int n = command(cmd, len + 2, resp, sizeof(resp) - 10, 1000);
  if (n < 1 || (resp[0] & 0x3F) != 0) {
    Serial.printf("EMV: no answer to %02X %02X (%s %02X)\n", apdu[0], apdu[1],
                  n < 1 ? "n" : "status", n < 1 ? n : resp[0]);
    memset(resp, 0, sizeof(resp));
    return -1;
  }
  int r = min(n - 1, maxLen);
  memcpy(out, resp + 1, r);
  memset(resp, 0, sizeof(resp));
  if (r >= 2 && out[r - 2] == 0x61) {  // more data waiting: GET RESPONSE
    const uint8_t get[] = {0x00, 0xC0, 0x00, 0x00, out[r - 1]};
    return transceive(get, sizeof(get), out, maxLen);
  }
  return r;
}

// --- MIFARE Classic (OV-chipkaart) --------------------------------------------
// Authenticates a block, then reads it. Only publicly standardised keys are
// tried (factory default, the MAD directory key, generic published defaults):
// enough for readable metadata, not the protected travel sectors.

bool CardReader::mifareAuth(uint8_t block, uint8_t keyType, const uint8_t* key) {
  uint8_t cmd[2 + 2 + 6 + 4];  // command, target, keyType, block, key, UID
  cmd[0] = CMD_IN_DATA_EXCHANGE;
  cmd[1] = 0x01;             // target 1
  cmd[2] = keyType;          // 0x60 key A, 0x61 key B
  cmd[3] = block;
  memcpy(cmd + 4, key, 6);
  memcpy(cmd + 10, lastUid_, 4);  // 4-byte UID / NUID
  uint8_t resp[8];
  int n = command(cmd, sizeof(cmd), resp, sizeof(resp), 200);
  return n >= 1 && (resp[0] & 0x3F) == 0;
}

int CardReader::mifareRead(uint8_t block, uint8_t* out16) {
  const uint8_t cmd[] = {CMD_IN_DATA_EXCHANGE, 0x01, 0x30, block};
  uint8_t resp[20];
  int n = command(cmd, sizeof(cmd), resp, sizeof(resp), 200);
  if (n < 17 || (resp[0] & 0x3F) != 0) {
    return -1;
  }
  memcpy(out16, resp + 1, 16);
  return 16;
}

namespace {

bool isLeap(int y) {
  return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

// A 14-bit day count from 1997-01-01, as used in the OV-chipkaart, to YYMMDD.
uint32_t ovDateToYmd(uint32_t days) {
  int y = 1997;
  while (days >= (uint32_t)(isLeap(y) ? 366 : 365)) {
    days -= isLeap(y) ? 366 : 365;
    y++;
  }
  static const int mlen[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int m = 1;
  while (true) {
    int dim = mlen[m - 1] + (m == 2 && isLeap(y) ? 1 : 0);
    if (days < (uint32_t)dim) {
      break;
    }
    days -= dim;
    m++;
  }
  return (y % 100) * 10000 + m * 100 + (days + 1);
}

}  // namespace

// Reads the OV-chipkaart validity date, the way NXP TagInfo does: sector 0 is
// readable with the all-zero key (public metadata only, no travel log), and
// block 1 holds a fixed header and a 14-bit expiry day count from 1997-01-01.
// Returns the expiry as YYMMDD, or 0 if the card isn't a readable OV-chipkaart.
// Re-selects the card after a failed auth (which halts it), so a read can be
// retried. Updates the stored UID. Returns true if a card answered.
bool CardReader::selectOnce() {
  setRetries(0x01);
  const uint8_t list[] = {CMD_IN_LIST_PASSIVE, 0x01, 0x00};
  uint8_t resp[32];
  int n = command(list, sizeof(list), resp, sizeof(resp), 300);
  if (n < 2 || resp[0] < 1) {
    return false;
  }
  if (n >= 6 && n >= 6 + resp[5]) {
    lastUidLen_ = min<uint8_t>(resp[5], sizeof(lastUid_));
    memcpy(lastUid_, resp + 6, lastUidLen_);
  }
  return true;
}

uint32_t CardReader::readOvExpiry() {
  static const uint8_t ZERO[6] = {0, 0, 0, 0, 0, 0};
  static const uint8_t HEADER[11] = {0x84, 0x00, 0x00, 0x00, 0x06, 0x03, 0xA0, 0x00, 0x13, 0xAE, 0xE4};

  // Only block 1 (header + expiry) is required. A failed auth halts the card,
  // so re-select and retry; a brief tap can otherwise miss on the first try.
  uint8_t b1[16];
  bool ok = false;
  for (int attempt = 0; attempt < 5 && !ok; attempt++) {
    if (attempt > 0 && !selectOnce()) {
      continue;
    }
    ok = mifareAuth(1, 0x60, ZERO) && mifareRead(1, b1) >= 0;
  }
  if (!ok) {
    Serial.println("OV: could not read sector 0 (card moved?)");
    return EXPIRY_UNREADABLE;  // transient: ask for another tap, don't assume valid
  }
  if (memcmp(b1, HEADER, sizeof(HEADER)) != 0) {
    Serial.println("OV: sector 0 readable but not the expected layout");
    return 0;
  }
  uint32_t days = ((uint32_t)(b1[11] & 0x03) << 12) | ((uint32_t)b1[12] << 4) | (b1[13] >> 4);
  uint32_t ymd = ovDateToYmd(days);
  // Block 2 gives the card type, for the log only: don't fail the expiry on it.
  uint8_t b2[16];
  const char* typeName = "unknown";
  if (mifareRead(2, b2) >= 0) {
    uint8_t type = b2[2] & 0x0F;  // 0 = anonymous, 2 = personal
    typeName = type == 0 ? "anonymous" : type == 2 ? "personal" : "unknown";
  }
  Serial.printf("OV: %s card, valid until %02lu-%02lu-20%02lu\n", typeName,
                (unsigned long)(ymd % 100), (unsigned long)(ymd / 100 % 100), (unsigned long)(ymd / 10000));
  return ymd;
}

int CardReader::selectPpse(uint8_t* fci, int maxLen, int& fciLen) {
  // SELECT "2PAY.SYS.DDF01": the contactless payment directory.
  const uint8_t apdu[] = {
    0x00, 0xA4, 0x04, 0x00, 0x0E,
    '2', 'P', 'A', 'Y', '.', 'S', 'Y', 'S', '.', 'D', 'D', 'F', '0', '1',
    0x00,
  };
  int n = transceive(apdu, sizeof(apdu), fci, maxLen);
  if (n < 0) {
    return -1;  // no answer or RF error: card moved away
  }
  if (!swOk(fci, n)) {
    return 0;
  }
  fciLen = n - 2;
  return 1;
}

uint32_t CardReader::readExpiry(const uint8_t* ppse, int ppseLen) {
  uint8_t r[MAX_READ];
  uint8_t afl[64];
  int aflLen = 0;
  uint32_t expiry = 0;

  // SELECT the first payment application listed in the directory.
  int aidLen;
  const uint8_t* aid = findTag(ppse, ppseLen, 0x4F, aidLen);
  if (!aid || aidLen < 5 || aidLen > 16) {
    Serial.println("EMV: no application in the payment directory");
    return 0;
  }
  uint8_t select[6 + 16] = {0x00, 0xA4, 0x04, 0x00, (uint8_t)aidLen};
  memcpy(select + 5, aid, aidLen);
  select[5 + aidLen] = 0x00;
  int n = transceive(select, 6 + aidLen, r, sizeof(r));
  if (!swOk(r, n)) {
    Serial.println("EMV: application select failed");
    return 0;
  }

  // GET PROCESSING OPTIONS, with the terminal data the card asks for (PDOL).
  uint8_t gpo[8 + 100] = {0x80, 0xA8, 0x00, 0x00};
  int dataLen = 0;
  int pdolLen = 0;
  const uint8_t* pdol = findTag(r, n - 2, 0x9F38, pdolLen);
  for (int i = 0; pdol && i < pdolLen;) {
    uint32_t tag;
    int used = readTag(pdol + i, pdolLen - i, tag);
    if (used == 0 || i + used >= pdolLen) {
      break;
    }
    i += used;
    int len = pdol[i++];
    if (dataLen + len > 100) {
      break;
    }
    terminalValue(tag, gpo + 7 + dataLen, len);
    dataLen += len;
  }
  gpo[4] = dataLen + 2;
  gpo[5] = 0x83;
  gpo[6] = dataLen;
  gpo[7 + dataLen] = 0x00;
  n = transceive(gpo, 8 + dataLen, r, sizeof(r));
  if (swOk(r, n)) {
    expiry = findExpiry(r, n - 2);
    // The AFL lists the records to read: tag 94 in format 2 (77), or after
    // the 2-byte AIP in format 1 (80).
    int len;
    const uint8_t* v = findTag(r, n - 2, 0x94, len);
    if (!v) {
      v = findTag(r, n - 2, 0x80, len);
      if (v && len > 2) {
        v += 2;
        len -= 2;
      } else {
        v = nullptr;
      }
    }
    if (v && len <= (int)sizeof(afl)) {
      memcpy(afl, v, len);
      aflLen = len;
    }
  } else {
    Serial.printf("EMV: processing options refused (SW %02X%02X)\n", n >= 2 ? r[n - 2] : 0, n >= 2 ? r[n - 1] : 0);
  }
  memset(r, 0, sizeof(r));

  // READ RECORD until the expiry date turns up.
  auto readRecord = [&](uint8_t sfi, uint8_t rec) {
    const uint8_t apdu[] = {0x00, 0xB2, rec, (uint8_t)(sfi << 3 | 0x04), 0x00};
    int len = transceive(apdu, sizeof(apdu), r, sizeof(r));
    uint32_t found = swOk(r, len) ? findExpiry(r, len - 2) : 0;
    memset(r, 0, sizeof(r));
    return found;
  };
  for (int i = 0; !expiry && i + 3 < aflLen; i += 4) {
    for (uint8_t rec = afl[i + 1]; !expiry && rec <= afl[i + 2] && rec != 0; rec++) {
      expiry = readRecord(afl[i] >> 3, rec);
    }
  }
  if (!expiry && aflLen == 0) {
    // No AFL: try the usual places.
    for (uint8_t sfi = 1; !expiry && sfi <= 2; sfi++) {
      for (uint8_t rec = 1; !expiry && rec <= 3; rec++) {
        expiry = readRecord(sfi, rec);
      }
    }
  }
  if (!expiry) {
    Serial.println("EMV: no expiry date found");
  }
  return expiry;
}

// --- PN532 I2C framing -----------------------------------------------------------

bool CardReader::setRetries(uint8_t passiveRetries) {
  // RFConfiguration item 5: MxRtyATR, MxRtyPSL, MxRtyPassiveActivation (0xFF = forever)
  const uint8_t cfg[] = {CMD_RF_CONFIG, 0x05, 0xFF, 0x01, passiveRetries};
  uint8_t resp[4];
  return command(cfg, sizeof(cfg), resp, sizeof(resp), 100) >= 0;
}

bool CardReader::startWaiting() {
  commandPending_ = false;
  if (!setRetries(0xFF)) {
    return false;
  }
  const uint8_t list[] = {CMD_IN_LIST_PASSIVE, 0x01, 0x00};
  if (!writeCommand(list, sizeof(list)) || !waitReady(20) || !readAck()) {
    return false;
  }
  commandPending_ = true;
  return true;
}

bool CardReader::writeCommand(const uint8_t* data, uint8_t len) {
  uint8_t frame[128];
  if (len > sizeof(frame) - 8) {
    return false;
  }
  uint8_t frameLen = len + 1;  // + TFI
  uint8_t sum = TFI_HOST;
  int n = 0;
  frame[n++] = 0x00;
  frame[n++] = 0x00;
  frame[n++] = 0xFF;
  frame[n++] = frameLen;
  frame[n++] = (uint8_t)(~frameLen + 1);
  frame[n++] = TFI_HOST;
  for (uint8_t i = 0; i < len; i++) {
    frame[n++] = data[i];
    sum += data[i];
  }
  frame[n++] = (uint8_t)(~sum + 1);
  frame[n++] = 0x00;
  return bus.write(PN532_ADDR, frame, n);
}

bool CardReader::isReady() {
  uint8_t status;
  if (!bus.read(PN532_ADDR, &status, 1)) {
    return false;
  }
  return status & 0x01;
}

bool CardReader::waitReady(uint32_t timeoutMs) {
  uint32_t start = millis();
  while (!isReady()) {
    if (millis() - start >= timeoutMs) {
      return false;
    }
    delay(1);
  }
  return true;
}

bool CardReader::readAck() {
  static const uint8_t ACK[] = {0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00};
  uint8_t buf[7];
  if (!bus.read(PN532_ADDR, buf, sizeof(buf))) {
    return false;
  }
  return memcmp(buf + 1, ACK, sizeof(ACK)) == 0;  // skip the status byte
}

// Reads a response frame for `cmd` into `out`. Returns the payload length, or -1.
int CardReader::readResponse(uint8_t cmd, uint8_t* out, int maxLen) {
  uint8_t buf[MAX_READ];
  int want = min(maxLen + 10, MAX_READ);
  if (!bus.read(PN532_ADDR, buf, want)) {
    return -1;
  }
  int n = want;
  if (n < 8 || !(buf[0] & 0x01)) {
    return -1;
  }

  // Skip status byte and preamble, find the 00 FF start code.
  int i = 1;
  while (i < n - 1 && !(buf[i] == 0x00 && buf[i + 1] == 0xFF)) {
    i++;
  }
  i += 2;
  if (i + 4 > n) {
    return -1;
  }
  uint8_t len = buf[i];
  uint8_t lcs = buf[i + 1];
  if ((uint8_t)(len + lcs) != 0 || len < 2) {
    return -1;  // bad length checksum, or an error frame
  }
  if (buf[i + 2] != TFI_PN532 || buf[i + 3] != cmd + 1) {
    return -1;
  }
  int dataLen = len - 2;
  if (i + 4 + dataLen + 1 > n || dataLen > maxLen) {
    return -1;
  }
  uint8_t sum = 0;
  for (int k = 0; k < len + 1; k++) {  // TFI, cmd, data, DCS
    sum += buf[i + 2 + k];
  }
  if (sum != 0) {
    return -1;
  }
  memcpy(out, buf + i + 4, dataLen);
  return dataLen;
}

int CardReader::command(const uint8_t* data, uint8_t len, uint8_t* out, int maxLen, uint32_t timeoutMs) {
  if (!writeCommand(data, len) || !waitReady(20) || !readAck()) {
    return -1;
  }
  if (!waitReady(timeoutMs)) {
    return -1;
  }
  return readResponse(data[0], out, maxLen);
}
