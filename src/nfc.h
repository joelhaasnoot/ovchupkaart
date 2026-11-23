#pragma once

#include <Arduino.h>

// Minimal PN532 driver over (bit-banged) I2C, without IRQ or reset lines (the CYD only has
// two spare GPIOs on CN1). Card detection is asynchronous: the PN532 is told
// to wait for a card indefinitely and the main loop polls its status byte, so
// the touch screen stays responsive.

enum class CardKind {
  OvChipkaart,  // MIFARE Classic family (SAK bit 0x08)
  Payment,      // ISO-DEP card/phone that answers the EMV PPSE select
  NsTicket,     // MIFARE Ultralight / NTAG (SAK 0x00): NS single-use chip ticket
  Unsupported,  // anything else (Ultralight, ID cards, transit cards, ...)
  ReadError,    // card left the field mid-read
};

// readOvExpiry()/CardTap.expiry: the card was there but sector 0 wouldn't read.
constexpr uint32_t EXPIRY_UNREADABLE = 0xFFFFFFFF;

struct CardTap {
  CardKind kind;
  uint8_t uid[10];
  uint8_t uidLen;
  bool randomUid;  // 4-byte UID starting 0x08: changes every tap (phones, many bank cards)
  uint16_t atqa;
  uint8_t sak;
  uint32_t expiry;  // payment cards: YYMMDD expiry date if it could be read, else 0
};

// The firmware's build date as YYMMDD: the only "today" without an RTC.
uint32_t firmwareDate();

class CardReader {
 public:
  // Returns false if no PN532 answers on the bus.
  bool begin(int sda, int scl);

  // Call every loop. Returns true once per new card in the field.
  bool poll(CardTap& tap);

  bool present() const { return ok_; }
  uint32_t firmware() const { return firmware_; }
  uint32_t maxClockStretchUs() const;  // longest time the PN532 has held SCL low

 private:
  enum class State { Waiting, Removing };

  bool writeCommand(const uint8_t* data, uint8_t len);
  bool isReady();
  bool waitReady(uint32_t timeoutMs);
  bool readAck();
  int readResponse(uint8_t cmd, uint8_t* out, int maxLen);
  int command(const uint8_t* data, uint8_t len, uint8_t* out, int maxLen, uint32_t timeoutMs);

  bool setRetries(uint8_t passiveRetries);
  bool startWaiting();
  void resetField();
  bool isLastCard(const uint8_t* uid, uint8_t len) const;
  bool classify(const uint8_t* resp, int len, CardTap& tap);
  int transceive(const uint8_t* apdu, uint8_t len, uint8_t* out, int maxLen);
  int selectPpse(uint8_t* fci, int maxLen, int& fciLen);  // 1 = payment, 0 = not, -1 = read error
  uint32_t readExpiry(const uint8_t* ppse, int ppseLen);
  bool mifareAuth(uint8_t block, uint8_t keyType, const uint8_t* key);
  int mifareRead(uint8_t block, uint8_t* out16);
  bool selectOnce();        // re-select the card after a halting auth failure
  uint32_t readOvExpiry();  // OV-chipkaart validity date as YYMMDD, or 0

  bool ok_ = false;
  uint32_t firmware_ = 0;
  State state_ = State::Waiting;
  bool commandPending_ = false;
  uint32_t nextRemovalCheck_ = 0;
  uint8_t emptyPolls_ = 0;
  uint8_t lastUid_[10] = {};
  uint8_t lastUidLen_ = 0;
  uint32_t lastSeen_ = 0;  // millis() when the last card was last in the field
};
