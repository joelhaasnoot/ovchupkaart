#pragma once

#include <TFT_eSPI.h>

// Visual family of a validator response, as described in the driver leaflet:
// white + green tick, yellow + warning triangle, red + cross.
enum class Tone { Success, Warning, Error };

enum class IdleStyle { Blue, Black };

struct Response {
  Tone tone;
  const char* title;     // big bold text next to the icon
  const char* subtitle;  // smaller bold text under the title (may be nullptr)
  const char* lines[4];  // extra lines lower on the screen ("" = small gap, nullptr = end)
  uint8_t beeps;         // 1 = check-in/OK, 2 = check-uit, 3 = fout
  bool showFare;         // draw "Rit" / "Saldo" amounts (OV-chipkaart check-uit)
};

// Indices into RESPONSES, in table order.
enum ResponseId : int {
  R_IN_BETAALPAS,
  R_UIT_BETAALPAS,
  R_OK_CREDITCARD,
  R_PROBEER_OPNIEUW,
  R_NIET_GESCHIKT,
  R_OK_TICKET,
  R_BARCODE_ONGELDIG,
  R_IN_OV,
  R_UIT_OV,
  R_AL_INGECHECKT,
  R_AL_UITGECHECKT,
  R_SALDO_TE_LAAG,
  R_GEBLOKKEERD,
  R_VERLOPEN,
  R_WELKOM_NS,
  R_COUNT,
};

extern const Response RESPONSES[];
extern const size_t RESPONSE_COUNT;

void uiBegin(TFT_eSPI& tft);
void uiDrawIdle(IdleStyle style, const char* stop, const char* clock);
// `extra` is an optional line drawn under the response's own lines (copied).
void uiDrawResponse(const Response& r, const char* clock, int fareCents, int balanceCents,
                    const char* extra = nullptr);
void uiUpdateClock(const char* clock);
