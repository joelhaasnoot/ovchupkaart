#pragma once

#include <Arduino.h>

// Minimal PN532 driver over I2C, without IRQ or reset lines (the CYD only has
// two spare GPIOs on CN1). Card detection is asynchronous: the PN532 is told
// to wait for a card indefinitely and the main loop polls its status byte, so
// the touch screen stays responsive.

enum class CardKind {
  OvChipkaart,  // MIFARE Classic family (SAK bit 0x08)
  Payment,      // ISO-DEP card/phone that answers the EMV PPSE select
  Unsupported,  // anything else (Ultralight, ID cards, transit cards, ...)
  ReadError,    // card left the field mid-read
};

struct CardTap {
  CardKind kind;
  uint8_t uid[10];
  uint8_t uidLen;
  bool randomUid;  // 4-byte UID starting 0x08: changes every tap (phones, many bank cards)
  uint16_t atqa;
  uint8_t sak;
};

class CardReader {
 public:
  // Returns false if no PN532 answers on the bus.
  bool begin(int sda, int scl);

  // Call every loop. Returns true once per new card in the field.
  bool poll(CardTap& tap);

  bool present() const { return ok_; }
  uint32_t firmware() const { return firmware_; }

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
  bool classify(const uint8_t* resp, int len, CardTap& tap);
  int selectPpse();  // 1 = payment card, 0 = not a payment card, -1 = read error

  bool ok_ = false;
  uint32_t firmware_ = 0;
  State state_ = State::Waiting;
  bool commandPending_ = false;
  uint32_t nextRemovalCheck_ = 0;
  uint8_t emptyPolls_ = 0;
};
