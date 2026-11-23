#include "nfc.h"

#include <Wire.h>

namespace {

constexpr uint8_t PN532_ADDR = 0x24;
constexpr uint8_t TFI_HOST = 0xD4;
constexpr uint8_t TFI_PN532 = 0xD5;

constexpr uint8_t CMD_GET_FIRMWARE = 0x02;
constexpr uint8_t CMD_SAM_CONFIG = 0x14;
constexpr uint8_t CMD_RF_CONFIG = 0x32;
constexpr uint8_t CMD_IN_DATA_EXCHANGE = 0x40;
constexpr uint8_t CMD_IN_LIST_PASSIVE = 0x4A;

constexpr uint32_t REMOVAL_POLL_MS = 250;
constexpr uint8_t REMOVAL_EMPTY_POLLS = 2;

// ESP32 Arduino's Wire buffer is 128 bytes.
constexpr int MAX_READ = 128;

}  // namespace

bool CardReader::begin(int sda, int scl) {
  Wire.begin(sda, scl, 100000);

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
    bool got = classify(resp, n, tap);
    // Don't report the same card again until it has left the field.
    state_ = State::Removing;
    emptyPolls_ = 0;
    nextRemovalCheck_ = now + REMOVAL_POLL_MS;
    setRetries(0x01);
    return got;
  }

  // Removing: poll briefly until the card has been gone for a couple of checks.
  if ((int32_t)(now - nextRemovalCheck_) < 0) {
    return false;
  }
  nextRemovalCheck_ = now + REMOVAL_POLL_MS;
  const uint8_t list[] = {CMD_IN_LIST_PASSIVE, 0x01, 0x00};
  uint8_t resp[64];
  int n = command(list, sizeof(list), resp, sizeof(resp), 300);
  if (n >= 1 && resp[0] > 0) {
    emptyPolls_ = 0;
  } else {
    emptyPolls_++;
  }
  if (emptyPolls_ >= REMOVAL_EMPTY_POLLS) {
    state_ = State::Waiting;
    startWaiting();
  }
  return false;
}

// --- Card classification -------------------------------------------------------

bool CardReader::classify(const uint8_t* resp, int len, CardTap& tap) {
  // InListPassiveTarget (106 kbps type A): NbTg, Tg, ATQA[2], SAK, UIDlen, UID..., [ATS]
  if (len < 6 || len < 6 + resp[5]) {
    tap = {};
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
    int ppse = selectPpse();
    if (ppse > 0) {
      tap.kind = CardKind::Payment;
    } else if (ppse < 0) {
      tap.kind = CardKind::ReadError;
    } else if (tap.sak & 0x08) {
      tap.kind = CardKind::OvChipkaart;  // MIFARE Plus/Classic-compatible
    } else {
      tap.kind = CardKind::Unsupported;
    }
  } else if (tap.sak & 0x08) {
    tap.kind = CardKind::OvChipkaart;
  } else {
    tap.kind = CardKind::Unsupported;
  }
  return true;
}

int CardReader::selectPpse() {
  // SELECT "2PAY.SYS.DDF01" — only checks that a payment application exists.
  const uint8_t cmd[] = {
    CMD_IN_DATA_EXCHANGE, 0x01,
    0x00, 0xA4, 0x04, 0x00, 0x0E,
    '2', 'P', 'A', 'Y', '.', 'S', 'Y', 'S', '.', 'D', 'D', 'F', '0', '1',
    0x00,
  };
  uint8_t resp[MAX_READ];
  int n = command(cmd, sizeof(cmd), resp, sizeof(resp) - 16, 600);
  if (n < 1 || (resp[0] & 0x3F) != 0) {
    return -1;  // no answer or RF error: card moved away
  }
  if (n < 3) {
    return 0;
  }
  uint8_t sw1 = resp[n - 2];
  uint8_t sw2 = resp[n - 1];
  return (sw1 == 0x90 && sw2 == 0x00) || sw1 == 0x61 ? 1 : 0;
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
  uint8_t frameLen = len + 1;  // + TFI
  uint8_t sum = TFI_HOST;
  Wire.beginTransmission(PN532_ADDR);
  Wire.write(0x00);
  Wire.write(0x00);
  Wire.write(0xFF);
  Wire.write(frameLen);
  Wire.write((uint8_t)(~frameLen + 1));
  Wire.write(TFI_HOST);
  for (uint8_t i = 0; i < len; i++) {
    Wire.write(data[i]);
    sum += data[i];
  }
  Wire.write((uint8_t)(~sum + 1));
  Wire.write(0x00);
  return Wire.endTransmission() == 0;
}

bool CardReader::isReady() {
  if (Wire.requestFrom(PN532_ADDR, (uint8_t)1) != 1) {
    return false;
  }
  return Wire.read() & 0x01;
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
  if (Wire.requestFrom(PN532_ADDR, (uint8_t)7) != 7) {
    return false;
  }
  Wire.read();  // status byte
  for (uint8_t b : ACK) {
    if (Wire.read() != b) {
      return false;
    }
  }
  return true;
}

// Reads a response frame for `cmd` into `out`. Returns the payload length, or -1.
int CardReader::readResponse(uint8_t cmd, uint8_t* out, int maxLen) {
  uint8_t buf[MAX_READ];
  int want = min(maxLen + 10, MAX_READ);
  int n = Wire.requestFrom(PN532_ADDR, (uint8_t)want);
  for (int i = 0; i < n; i++) {
    buf[i] = Wire.read();
  }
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
