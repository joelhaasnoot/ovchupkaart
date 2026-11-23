#include "screens.h"

#include <functional>

#include "fonts.h"

// ---------------------------------------------------------------------------
// Response catalogue — every screen from the leaflet
// ---------------------------------------------------------------------------
// Success screens show the subtitle tight under the title, next to the icon.
// Warning/error screens show it as body text under the icon, like the photos.

const Response RESPONSES[] = {
  // Betaalpas / creditcard / telefoon (OVpay)
  {Tone::Success, "IN", "Betaalpas", {}, 1, false},
  {Tone::Success, "UIT", "Betaalpas", {}, 2, false},
  {Tone::Success, "OK", "Creditcard", {}, 1, false},
  {Tone::Warning, "Probeer opnieuw", "Try again", {}, 3, false},
  {Tone::Error, "Betaal anders", "Kaart niet geschikt", {}, 3, false},

  // Barcode
  {Tone::Success, "OK", "Ticket", {"Toegang OK"}, 1, false},
  {Tone::Error, "Betaal anders", nullptr, {"Barcode niet geldig", "Access denied", "", "Barcode not valid"}, 3, false},

  // OV-chipkaart
  {Tone::Success, "IN", "OV-chipkaart", {"Reizen op saldo"}, 1, false},
  {Tone::Success, "UIT", "OV-chipkaart", {}, 2, true},
  {Tone::Warning, "U bent al ingecheckt", "You have already checked in", {}, 3, false},
  {Tone::Warning, "U bent al uitgecheckt", "You have already checked out", {}, 3, false},
  {Tone::Error, "Saldo te laag", "Insufficient balance", {}, 3, false},
  {Tone::Error, "Kaart geblokkeerd", "Card blocked", {}, 3, false},
  {Tone::Error, "Kaart verlopen", nullptr, {}, 3, false},  // date shown as a "Geldig tot" line

  // NS single-use chip ticket (MIFARE Ultralight)
  {Tone::Success, "Welkom bij NS", nullptr, {}, 1, false},
};

const size_t RESPONSE_COUNT = sizeof(RESPONSES) / sizeof(RESPONSES[0]);
static_assert(sizeof(RESPONSES) / sizeof(RESPONSES[0]) == R_COUNT, "ResponseId out of sync with RESPONSES");

// ---------------------------------------------------------------------------
// Layout constants (landscape 320x240)
// ---------------------------------------------------------------------------

namespace {

constexpr int W = 320;
constexpr int H = 240;
constexpr int MARGIN = 24;
constexpr int RULE_Y = 28;
constexpr int CLOCK_BASELINE = 21;
constexpr int ICON_CX = 42;
constexpr int ICON_CY = 64;
constexpr int ICON_R = 22;
constexpr float ICON_SCALE = ICON_R / 19.0f;
constexpr int TEXT_X = 80;
constexpr int TEXT_MAX_W = W - TEXT_X - 8;
constexpr int BODY_MAX_W = W - 2 * MARGIN;
constexpr int BODY_LINE_H = 22;

// Double buffering. A full-screen 16-bit buffer (150 KB) doesn't fit in the
// ESP32's largest free heap block (~110 KB), so the off-screen frame is two
// half-height sprites. The whole next screen is drawn into both, then both are
// pushed back to back. If the second half can't be allocated, it falls back
// to rendering and pushing one band at a time through a single sprite.
constexpr int BAND_H = 120;
constexpr int BAND_COUNT = H / BAND_H;

TFT_eSPI* tft = nullptr;
TFT_eSprite* bands[BAND_COUNT] = {};
const uint8_t* bandFont[BAND_COUNT] = {};
int bandsAllocated = 0;

TFT_eSprite* canvas = nullptr;  // band currently being drawn into
int currentBand = 0;
int bandY = 0;  // screen y of the band currently being rendered

uint16_t NAVY, GREEN, RED, PALE_YELLOW, IDLE_BLUE, GREY, PINK_RULE;

// The current screen, so it can be re-rendered when the clock ticks.
std::function<void()> currentPaint;
char currentClock[6] = "00:00";

struct Palette {
  uint16_t bg;
  uint16_t fg;
  uint16_t rule;
};

Palette paletteFor(Tone tone) {
  switch (tone) {
    case Tone::Success:
      return {TFT_WHITE, NAVY, NAVY};
    case Tone::Warning:
      return {PALE_YELLOW, NAVY, GREY};
    case Tone::Error:
    default:
      return {RED, TFT_WHITE, TFT_WHITE};
  }
}

// --- Drawing primitives in screen coordinates (offset into the band) --------

void fillRect(int x, int y, int w, int h, uint16_t c) {
  canvas->fillRect(x, y - bandY, w, h, c);
}

void hLine(int x, int y, int w, uint16_t c) {
  canvas->drawFastHLine(x, y - bandY, w, c);
}

void smoothCircle(int x, int y, int r, uint16_t c, uint16_t bg) {
  canvas->fillSmoothCircle(x, y - bandY, r, c, bg);
}

void wideLine(float ax, float ay, float bx, float by, float w, uint16_t c, uint16_t bg) {
  canvas->drawWideLine(ax, ay - bandY, bx, by - bandY, w, c, bg);
}

void triangle(int x0, int y0, int x1, int y1, int x2, int y2, uint16_t c) {
  canvas->fillTriangle(x0, y0 - bandY, x1, y1 - bandY, x2, y2 - bandY, c);
}

void text(const String& s, int x, int y) {
  canvas->drawString(s, x, y - bandY);
}

// Fonts are loaded per sprite object, so track what each band has loaded.
void useFont(const uint8_t* font) {
  const uint8_t*& loaded = bandFont[bandsAllocated == BAND_COUNT ? currentBand : 0];
  if (loaded == font) {
    return;
  }
  if (loaded) {
    canvas->unloadFont();
  }
  canvas->loadFont(font);
  loaded = font;
}

void selectBand(int band) {
  currentBand = band;
  bandY = band * BAND_H;
  canvas = bands[bandsAllocated == BAND_COUNT ? band : 0];
}

void render(std::function<void()> paint) {
  currentPaint = paint;
  if (bandsAllocated == 0) {
    return;
  }
  if (bandsAllocated == BAND_COUNT) {
    // Draw the complete frame off-screen first...
    uint32_t t0 = micros();
    for (int band = 0; band < BAND_COUNT; band++) {
      selectBand(band);
      paint();
    }
    // ...then send it to the panel in one go.
    uint32_t t1 = micros();
    for (int band = 0; band < BAND_COUNT; band++) {
      bands[band]->pushSprite(0, band * BAND_H);
    }
    uint32_t t2 = micros();
    Serial.printf("Frame: drawn off-screen in %lu ms, pushed in %lu ms\n",
                  (unsigned long)((t1 - t0) / 1000), (unsigned long)((t2 - t1) / 1000));
  } else {
    // Fallback: one shared band sprite, drawn and pushed band by band.
    for (int band = 0; band < BAND_COUNT; band++) {
      selectBand(band);
      paint();
      canvas->pushSprite(0, bandY);
    }
  }
}

void drawFrame(uint16_t bg, uint16_t fg, uint16_t rule) {
  canvas->fillSprite(bg);
  hLine(10, RULE_Y, W - 20, rule);
  useFont(FONT_CLOCK);
  canvas->setTextColor(fg, bg);
  canvas->setTextDatum(R_BASELINE);
  text(currentClock, W - 14, CLOCK_BASELINE);
}

// Word-wraps `s` in the current font. Returns the baseline of the last line.
int drawWrapped(const char* s, int x, int baseline, int maxW, int lineH) {
  canvas->setTextDatum(L_BASELINE);
  String line;
  int y = baseline;
  while (true) {
    const char* e = strchr(s, ' ');
    String word = e ? String(s).substring(0, e - s) : String(s);
    String candidate = line.length() ? line + " " + word : word;
    if (line.length() && canvas->textWidth(candidate) > maxW) {
      text(line, x, y);
      y += lineH;
      line = word;
    } else {
      line = candidate;
    }
    if (!e) {
      break;
    }
    s = e + 1;
  }
  if (line.length()) {
    text(line, x, y);
  }
  return y;
}

// --- Icons -----------------------------------------------------------------

void drawTick(int cx, int cy, float s, uint16_t color, uint16_t bg) {
  wideLine(cx - 8 * s, cy + 1 * s, cx - 2 * s, cy + 7 * s, 4 * s, color, bg);
  wideLine(cx - 2 * s, cy + 7 * s, cx + 9 * s, cy - 6 * s, 4 * s, color, bg);
}

void drawCross(int cx, int cy, float s, uint16_t color, uint16_t bg) {
  wideLine(cx - 6 * s, cy - 6 * s, cx + 6 * s, cy + 6 * s, 4 * s, color, bg);
  wideLine(cx + 6 * s, cy - 6 * s, cx - 6 * s, cy + 6 * s, 4 * s, color, bg);
}

void drawIcon(Tone tone, int cx, int cy, uint16_t bg) {
  switch (tone) {
    case Tone::Success:
      smoothCircle(cx, cy, ICON_R, GREEN, bg);
      drawTick(cx, cy, ICON_SCALE, TFT_WHITE, GREEN);
      break;
    case Tone::Warning:
      triangle(cx, cy - ICON_R, cx - ICON_R - 2, cy + ICON_R - 2, cx + ICON_R + 2, cy + ICON_R - 2, NAVY);
      wideLine(cx, cy - 7, cx, cy + 6, 5, bg, NAVY);
      smoothCircle(cx, cy + 13, 3, bg, NAVY);
      break;
    case Tone::Error:
      smoothCircle(cx, cy, ICON_R, TFT_WHITE, bg);
      drawCross(cx, cy, ICON_SCALE, RED, TFT_WHITE);
      break;
  }
}

// --- Screens -----------------------------------------------------------------

void paintIdle(IdleStyle style, const char* stop) {
  uint16_t bg = (style == IdleStyle::Blue) ? IDLE_BLUE : TFT_BLACK;
  drawFrame(bg, TFT_WHITE, TFT_WHITE);

  canvas->setTextColor(TFT_WHITE, bg);
  canvas->setTextDatum(L_BASELINE);
  useFont(FONT_TITLE);
  text("In-/uitchecken", MARGIN - 8, 62);
  useFont(FONT_BODY);
  drawWrapped(stop, MARGIN - 8, 86, W - 2 * MARGIN, BODY_LINE_H);

  if (style == IdleStyle::Black) {
    // White bar listing which media are accepted (here: not the betaalpas).
    const int barY = 172;
    fillRect(10, barY, W - 20, 58, TFT_WHITE);
    canvas->setTextColor(NAVY, TFT_WHITE);
    canvas->setTextDatum(L_BASELINE);
    drawTick(28, barY + 16, 0.75f, GREEN, TFT_WHITE);
    text("OV-chipkaart, Barcode", 46, barY + 22);
    drawCross(28, barY + 42, 0.75f, RED, TFT_WHITE);
    text("Betaalpas/creditcard", 46, barY + 48);
  }
}

void paintResponse(const Response& r, int fareCents, int balanceCents, const char* extra) {
  Palette p = paletteFor(r.tone);
  drawFrame(p.bg, p.fg, p.rule);
  drawIcon(r.tone, ICON_CX, ICON_CY, p.bg);

  canvas->setTextColor(p.fg, p.bg);
  canvas->setTextDatum(L_BASELINE);
  bool subBesideIcon = (r.tone == Tone::Success) && r.subtitle;

  // Title next to the icon; wraps onto a second line if needed.
  useFont(FONT_TITLE);
  int y;
  if (canvas->textWidth(r.title) <= TEXT_MAX_W) {
    y = subBesideIcon ? ICON_CY + 2 : ICON_CY + 9;
    text(r.title, TEXT_X, y);
  } else {
    y = drawWrapped(r.title, TEXT_X, ICON_CY - 4, TEXT_MAX_W, 26);
  }

  if (subBesideIcon) {
    useFont(FONT_SUB);
    y = drawWrapped(r.subtitle, TEXT_X, y + 20, TEXT_MAX_W, 20);
  }

  // Body text starts below the icon.
  useFont(FONT_BODY);
  int bodyY = max(ICON_CY + ICON_R + 28, y + 30);
  if (r.subtitle && !subBesideIcon) {
    bodyY = drawWrapped(r.subtitle, MARGIN, bodyY, BODY_MAX_W, BODY_LINE_H) + BODY_LINE_H + 4;
  }
  for (const char* line : r.lines) {
    if (!line) {
      break;
    }
    if (*line == '\0') {
      bodyY += 10;  // small gap, as between the Dutch and English barcode texts
      continue;
    }
    bodyY = drawWrapped(line, MARGIN, bodyY, BODY_MAX_W, BODY_LINE_H) + BODY_LINE_H + 4;
  }
  if (extra && *extra) {
    drawWrapped(extra, MARGIN, bodyY, BODY_MAX_W, BODY_LINE_H);
  }

  if (r.showFare) {
    // Bottom-aligned, like the real validator: Saldo sits on the last row.
    constexpr int FARE_ROW_H = 26;
    constexpr int FARE_LAST_BASELINE = H - 16;
    useFont(FONT_SUB);
    const int amounts[2] = {fareCents, balanceCents};
    const char* labels[2] = {"Rit", "Saldo"};
    for (int i = 0; i < 2; i++) {
      int rowY = FARE_LAST_BASELINE - (1 - i) * FARE_ROW_H;
      char buf[16];
      snprintf(buf, sizeof(buf), "%d,%02d", amounts[i] / 100, amounts[i] % 100);
      canvas->setTextDatum(L_BASELINE);
      text(labels[i], MARGIN, rowY);
      text("\xE2\x82\xAC", 110, rowY);  // €
      canvas->setTextDatum(R_BASELINE);
      text(buf, 196, rowY);
    }
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void uiBegin(TFT_eSPI& display) {
  tft = &display;
  NAVY = tft->color565(20, 30, 80);
  GREEN = tft->color565(60, 170, 90);
  RED = tft->color565(230, 55, 65);
  PALE_YELLOW = tft->color565(255, 246, 150);
  IDLE_BLUE = tft->color565(30, 70, 200);
  GREY = tft->color565(90, 100, 90);
  PINK_RULE = tft->color565(255, 190, 190);

  for (int band = 0; band < BAND_COUNT; band++) {
    TFT_eSprite* s = new TFT_eSprite(tft);
    s->setColorDepth(16);
    if (!s->createSprite(W, BAND_H)) {
      delete s;
      break;
    }
    bands[band] = s;
    bandsAllocated++;
  }
  if (bandsAllocated == 0) {
    Serial.println("ERROR: could not allocate a render band sprite");
  }
  Serial.printf("%s: %d x %dx%d sprite(s), free heap %u, largest block %u\n",
                bandsAllocated == BAND_COUNT ? "Double buffered" : "Band streaming",
                bandsAllocated, W, BAND_H, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

void uiUpdateClock(const char* clock) {
  strlcpy(currentClock, clock, sizeof(currentClock));
  if (currentPaint) {
    render(currentPaint);
  }
}

void uiDrawIdle(IdleStyle style, const char* stop, const char* clock) {
  strlcpy(currentClock, clock, sizeof(currentClock));
  render([style, stop]() { paintIdle(style, stop); });
}

void uiDrawResponse(const Response& r, const char* clock, int fareCents, int balanceCents,
                    const char* extra) {
  static char extraLine[40];  // outlives this call: the clock redraw repaints it
  strlcpy(currentClock, clock, sizeof(currentClock));
  strlcpy(extraLine, extra ? extra : "", sizeof(extraLine));
  const Response* rp = &r;
  render([rp, fareCents, balanceCents]() { paintResponse(*rp, fareCents, balanceCents, extraLine); });
}
