// Zero-dependency crisp 5x7 pixel font & 128x12 top HUD renderer (v9.0).
// Renders directly in pre-swapped big-endian RGB565 into an isolated 3 KB internal DMA buffer.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "../core/event_bus.h"

namespace PetHud {

constexpr uint16_t kHudWidth = 128;
constexpr uint16_t kHudHeight = 12;
constexpr size_t kHudBytes = static_cast<size_t>(kHudWidth) * kHudHeight * sizeof(uint16_t);

constexpr uint16_t rgb565LE(uint8_t r, uint8_t g, uint8_t b) {
  return static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

constexpr uint16_t swap16(uint16_t v) {
  return static_cast<uint16_t>((v >> 8) | (v << 8));
}

constexpr uint16_t rgb565BE(uint8_t r, uint8_t g, uint8_t b) {
  return swap16(rgb565LE(r, g, b));
}

constexpr uint16_t kColBlack   = rgb565BE(0x00, 0x00, 0x00);
constexpr uint16_t kColNormal  = rgb565BE(0xB8, 0xB8, 0xC0);
constexpr uint16_t kColLow     = rgb565BE(0xC8, 0xAD, 0x88);
constexpr uint16_t kColCrit    = rgb565BE(0xD4, 0x8C, 0x92);
constexpr uint16_t kColOk      = rgb565BE(0x88, 0xC8, 0x98);
constexpr uint16_t kColCyan    = rgb565BE(0x70, 0xC8, 0xE8);
constexpr uint16_t kColBusy    = rgb565BE(0xE8, 0xBC, 0x68);
constexpr uint16_t kColDim     = rgb565BE(0x48, 0x50, 0x5E);
constexpr uint16_t kColBarBg   = rgb565BE(0x18, 0x1C, 0x24);

// Standard 5x7 ASCII bitmap font (32..126, 95 glyphs x 5 bytes = 475 bytes in Flash).
// Each byte encodes one 7-pixel vertical column, bit 0 = top row.
inline constexpr uint8_t kFont5x7[95][5] = {
  {0x00,0x00,0x00,0x00,0x00}, // ' '
  {0x00,0x00,0x5F,0x00,0x00}, // '!'
  {0x00,0x07,0x00,0x07,0x00}, // '"'
  {0x14,0x7F,0x14,0x7F,0x14}, // '#'
  {0x24,0x2A,0x7F,0x2A,0x12}, // '$'
  {0x23,0x13,0x08,0x64,0x62}, // '%'
  {0x36,0x49,0x55,0x22,0x50}, // '&'
  {0x00,0x05,0x03,0x00,0x00}, // '''
  {0x00,0x1C,0x22,0x41,0x00}, // '('
  {0x00,0x41,0x22,0x1C,0x00}, // ')'
  {0x14,0x08,0x3E,0x08,0x14}, // '*'
  {0x08,0x08,0x3E,0x08,0x08}, // '+'
  {0x00,0x50,0x30,0x00,0x00}, // ','
  {0x08,0x08,0x08,0x08,0x08}, // '-'
  {0x00,0x60,0x60,0x00,0x00}, // '.'
  {0x20,0x10,0x08,0x04,0x02}, // '/'
  {0x3E,0x51,0x49,0x45,0x3E}, // '0'
  {0x00,0x42,0x7F,0x40,0x00}, // '1'
  {0x42,0x61,0x51,0x49,0x46}, // '2'
  {0x21,0x41,0x45,0x4B,0x31}, // '3'
  {0x18,0x14,0x12,0x7F,0x10}, // '4'
  {0x27,0x45,0x45,0x45,0x39}, // '5'
  {0x3C,0x4A,0x49,0x49,0x30}, // '6'
  {0x01,0x71,0x09,0x05,0x03}, // '7'
  {0x36,0x49,0x49,0x49,0x36}, // '8'
  {0x06,0x49,0x49,0x29,0x1E}, // '9'
  {0x00,0x36,0x36,0x00,0x00}, // ':'
  {0x00,0x56,0x36,0x00,0x00}, // ';'
  {0x08,0x14,0x22,0x41,0x00}, // '<'
  {0x14,0x14,0x14,0x14,0x14}, // '='
  {0x00,0x41,0x22,0x14,0x08}, // '>'
  {0x02,0x01,0x51,0x09,0x06}, // '?'
  {0x32,0x49,0x79,0x41,0x3E}, // '@'
  {0x7E,0x11,0x11,0x11,0x7E}, // 'A'
  {0x7F,0x49,0x49,0x49,0x36}, // 'B'
  {0x3E,0x41,0x41,0x41,0x22}, // 'C'
  {0x7F,0x41,0x41,0x22,0x1C}, // 'D'
  {0x7F,0x49,0x49,0x49,0x41}, // 'E'
  {0x7F,0x09,0x09,0x09,0x01}, // 'F'
  {0x3E,0x41,0x49,0x49,0x7A}, // 'G'
  {0x7F,0x08,0x08,0x08,0x7F}, // 'H'
  {0x00,0x41,0x7F,0x41,0x00}, // 'I'
  {0x20,0x40,0x41,0x3F,0x01}, // 'J'
  {0x7F,0x08,0x14,0x22,0x41}, // 'K'
  {0x7F,0x40,0x40,0x40,0x40}, // 'L'
  {0x7F,0x02,0x0C,0x02,0x7F}, // 'M'
  {0x7F,0x04,0x08,0x10,0x7F}, // 'N'
  {0x3E,0x41,0x41,0x41,0x3E}, // 'O'
  {0x7F,0x09,0x09,0x09,0x06}, // 'P'
  {0x3E,0x41,0x51,0x21,0x5E}, // 'Q'
  {0x7F,0x09,0x19,0x29,0x46}, // 'R'
  {0x46,0x49,0x49,0x49,0x31}, // 'S'
  {0x01,0x01,0x7F,0x01,0x01}, // 'T'
  {0x3F,0x40,0x40,0x40,0x3F}, // 'U'
  {0x1F,0x20,0x40,0x20,0x1F}, // 'V'
  {0x3F,0x40,0x38,0x40,0x3F}, // 'W'
  {0x63,0x14,0x08,0x14,0x63}, // 'X'
  {0x07,0x08,0x70,0x08,0x07}, // 'Y'
  {0x61,0x51,0x49,0x45,0x43}, // 'Z'
  {0x00,0x7F,0x41,0x41,0x00}, // '['
  {0x02,0x04,0x08,0x10,0x20}, // '\'
  {0x00,0x41,0x41,0x7F,0x00}, // ']'
  {0x04,0x02,0x01,0x02,0x04}, // '^'
  {0x40,0x40,0x40,0x40,0x40}, // '_'
  {0x00,0x01,0x02,0x04,0x00}, // '`'
  {0x20,0x54,0x54,0x54,0x78}, // 'a'
  {0x7F,0x48,0x44,0x44,0x38}, // 'b'
  {0x38,0x44,0x44,0x44,0x20}, // 'c'
  {0x38,0x44,0x44,0x48,0x7F}, // 'd'
  {0x38,0x54,0x54,0x54,0x18}, // 'e'
  {0x08,0x7E,0x09,0x01,0x02}, // 'f'
  {0x0C,0x52,0x52,0x52,0x3E}, // 'g'
  {0x7F,0x08,0x04,0x04,0x78}, // 'h'
  {0x00,0x44,0x7D,0x40,0x00}, // 'i'
  {0x20,0x40,0x44,0x3D,0x00}, // 'j'
  {0x7F,0x10,0x28,0x44,0x00}, // 'k'
  {0x00,0x41,0x7F,0x40,0x00}, // 'l'
  {0x7C,0x04,0x18,0x04,0x78}, // 'm'
  {0x7C,0x08,0x04,0x04,0x78}, // 'n'
  {0x38,0x44,0x44,0x44,0x38}, // 'o'
  {0x7C,0x14,0x14,0x14,0x08}, // 'p'
  {0x08,0x14,0x14,0x18,0x7C}, // 'q'
  {0x7C,0x08,0x04,0x04,0x08}, // 'r'
  {0x48,0x54,0x54,0x54,0x20}, // 's'
  {0x04,0x3F,0x44,0x40,0x20}, // 't'
  {0x3C,0x40,0x40,0x20,0x7C}, // 'u'
  {0x1C,0x20,0x40,0x20,0x1C}, // 'v'
  {0x3C,0x40,0x30,0x40,0x3C}, // 'w'
  {0x44,0x28,0x10,0x28,0x44}, // 'x'
  {0x0C,0x50,0x50,0x50,0x3C}, // 'y'
  {0x44,0x64,0x54,0x4C,0x44}, // 'z'
  {0x00,0x08,0x36,0x41,0x00}, // '{'
  {0x00,0x00,0x7F,0x00,0x00}, // '|'
  {0x00,0x41,0x36,0x08,0x00}, // '}'
  {0x10,0x08,0x08,0x10,0x08}, // '~'
};

inline void drawRectBE(uint16_t* dst, int dstW, int dstH,
                       int x, int y, int w, int h, uint16_t colBE) {
  int x0 = x < 0 ? 0 : x;
  int y0 = y < 0 ? 0 : y;
  int x1 = (x + w > dstW) ? dstW : (x + w);
  int y1 = (y + h > dstH) ? dstH : (y + h);
  for (int row = y0; row < y1; row++) {
    uint16_t* line = dst + row * dstW;
    for (int col = x0; col < x1; col++) line[col] = colBE;
  }
}

inline int drawTextBE(uint16_t* dst, int dstW, int dstH,
                      int x, int y, const char* s, uint16_t colBE) {
  if (!s) return x;
  while (*s) {
    unsigned char ch = static_cast<unsigned char>(*s++);
    if (ch < 32u || ch > 126u) ch = '?';
    const uint8_t* glyph = kFont5x7[ch - 32u];
    for (int col = 0; col < 5; col++) {
      int px = x + col;
      if (px < 0 || px >= dstW) continue;
      uint8_t bits = glyph[col];
      for (int row = 0; row < 7; row++) {
        if (bits & (1u << row)) {
          int py = y + row;
          if (py >= 0 && py < dstH) dst[py * dstW + px] = colBE;
        }
      }
    }
    x += 6;
  }
  return x;
}

inline void drawCenteredTextBE(uint16_t* dst, int dstW, int dstH,
                               int y, const char* s, uint16_t colBE) {
  int len = s ? static_cast<int>(strlen(s)) : 0;
  int x = (dstW - len * 6) / 2;
  if (x < 0) x = 0;
  drawTextBE(dst, dstW, dstH, x, y, s, colBE);
}

inline void drawWifiBarsBE(uint16_t* dst, int x, int y, bool up, int8_t rssi) {
  int level = 0;
  uint16_t activeCol = kColDim;
  if (up) {
    if (rssi == 0 || rssi >= -62) { level = 3; activeCol = kColOk; }
    else if (rssi >= -76) { level = 2; activeCol = kColOk; }
    else { level = 1; activeCol = kColLow; }
  }
  drawRectBE(dst, kHudWidth, kHudHeight, x + 0, y + 5, 2, 2, level >= 1 ? activeCol : kColDim);
  drawRectBE(dst, kHudWidth, kHudHeight, x + 3, y + 3, 2, 4, level >= 2 ? activeCol : kColDim);
  drawRectBE(dst, kHudWidth, kHudHeight, x + 6, y + 1, 2, 6, level >= 3 ? activeCol : kColDim);
}

// Render full 128x12 top status HUD directly into internal-DRAM hudBufBE.
inline void render(uint16_t* hudBufBE, float balance, const PetBus::BridgeHudStatus& br,
                   uint32_t animPhase) {
  memset(hudBufBE, 0, kHudBytes);

  const bool isPrinting = br.printingBusy || br.state == PetBus::BridgeNetState::PRINTING;
  if (isPrinting) {
    // Active print mode: "PRN 820K" + sleek progress/spool bar on right.
    char leftBuf[16];
    if (br.rateKBps >= 1000u) {
      snprintf(leftBuf, sizeof(leftBuf), "PRN %.1fM", br.rateKBps / 1000.0f);
    } else if (br.rateKBps > 0u) {
      snprintf(leftBuf, sizeof(leftBuf), "PRN %uK", static_cast<unsigned>(br.rateKBps));
    } else {
      snprintf(leftBuf, sizeof(leftBuf), "PRN...");
    }
    drawTextBE(hudBufBE, kHudWidth, kHudHeight, 2, 2, leftBuf, kColBusy);

    const int barX = 56, barY = 3, barW = 46, barH = 6;
    drawRectBE(hudBufBE, kHudWidth, kHudHeight, barX, barY, barW, barH, kColDim);
    drawRectBE(hudBufBE, kHudWidth, kHudHeight, barX + 1, barY + 1, barW - 2, barH - 2, kColBarBg);

    uint8_t pct = (br.progressPct <= 100u) ? br.progressPct : br.spoolPct;
    const int innerW = barW - 2;
    if (pct > 0u) {
      int fillW = (static_cast<int>(pct) * innerW + 50) / 100;
      if (fillW < 2) fillW = 2;
      if (fillW > innerW) fillW = innerW;
      uint16_t fillCol = (pct >= 85u) ? kColBusy : kColCyan;
      drawRectBE(hudBufBE, kHudWidth, kHudHeight, barX + 1, barY + 1, fillW, barH - 2, fillCol);
    } else {
      // Cut-through streaming indicator pulse when spool buffer stays near 0%.
      int segW = 12;
      int pos = static_cast<int>((animPhase * 4u) % static_cast<uint32_t>(innerW - segW + 1));
      drawRectBE(hudBufBE, kHudWidth, kHudHeight, barX + 1 + pos, barY + 1, segW, barH - 2, kColOk);
    }

    char pctBuf[8];
    if (br.progressPct <= 100u) snprintf(pctBuf, sizeof(pctBuf), "%u%%", pct);
    else if (br.spoolPct > 0u) snprintf(pctBuf, sizeof(pctBuf), "S%u", br.spoolPct);
    else snprintf(pctBuf, sizeof(pctBuf), "RUN");
    drawTextBE(hudBufBE, kHudWidth, kHudHeight, 105, 2, pctBuf, kColCyan);
    return;
  }

  if (balance >= 0.0f) {
    // Balance + compact right-side WiFi/USB/Printer badges.
    uint16_t bCol = kColNormal;
    if (balance < 3.0f) bCol = kColCrit;
    else if (balance < 10.0f) bCol = kColLow;
    char balBuf[12];
    if (balance >= 1000.0f) snprintf(balBuf, sizeof(balBuf), "%.0f", balance);
    else snprintf(balBuf, sizeof(balBuf), "%.1f", balance);
    drawTextBE(hudBufBE, kHudWidth, kHudHeight, 3, 2, balBuf, bCol);

    drawWifiBarsBE(hudBufBE, 66, 2, br.wifiUp, br.wifiRssi);
    drawTextBE(hudBufBE, kHudWidth, kHudHeight, 78, 2, "USB", br.usbNcmUp ? kColCyan : kColDim);

    const char* prnTag = "OFF";
    uint16_t prnCol = kColDim;
    if (br.state == PetBus::BridgeNetState::PRINTER_ERROR) { prnTag = "ERR"; prnCol = kColCrit; }
    else if (br.printerOnline) { prnTag = "PRN"; prnCol = kColOk; }
    else if (br.wifiUp) { prnTag = "SCN"; prnCol = kColLow; }
    drawTextBE(hudBufBE, kHudWidth, kHudHeight, 104, 2, prnTag, prnCol);
  } else {
    // Offline/no-balance layout: spacious full-bar Bridge telemetry.
    drawWifiBarsBE(hudBufBE, 3, 2, br.wifiUp, br.wifiRssi);

    const char* label = "WIFI..";
    uint16_t lblCol = kColLow;
    if (br.state == PetBus::BridgeNetState::PRINTER_ERROR) {
      label = "PRN ERR";
      lblCol = kColCrit;
    } else if (br.printerOnline) {
      label = "PRN OK";
      lblCol = kColOk;
    } else if (br.wifiUp) {
      label = "SCAN..";
      lblCol = kColNormal;
    }
    drawTextBE(hudBufBE, kHudWidth, kHudHeight, 14, 2, label, lblCol);

    drawTextBE(hudBufBE, kHudWidth, kHudHeight, 72, 2, "USB", br.usbNcmUp ? kColCyan : kColDim);
    char jobBuf[10];
    snprintf(jobBuf, sizeof(jobBuf), "J:%lu", static_cast<unsigned long>(br.jobsCompleted % 1000u));
    drawTextBE(hudBufBE, kHudWidth, kHudHeight, 96, 2, jobBuf,
               br.jobsCompleted > 0u ? kColNormal : kColDim);
  }
}

}  // namespace PetHud
