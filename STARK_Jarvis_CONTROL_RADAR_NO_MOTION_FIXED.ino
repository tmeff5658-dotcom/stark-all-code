// =============================================================================
//  VoiceAssistant - ESP32-S3 + INMP441 + MAX98357A, all three stages on Groq
// =============================================================================
//  Hold the BOOT button, talk, let go. Whisper transcribes what you said,
//  gpt-oss answers it, and Orpheus speaks the answer out of the amplifier.
//  One API key, one provider, three models.
//
// -----------------------------------------------------------------------------
//  HOW IT WORKS
// -----------------------------------------------------------------------------
//
//     [ you speak ]
//           |
//           v
//     +-----------+   I2S in: 16 kHz mono
//     | INMP441   | ------------------------+
//     +-----------+                         v
//                                  +-------------------+
//     BOOT button ---- start/stop ->|     ESP32-S3     |
//                                  +-------------------+
//                                     |     ^      |
//        (1) audio, streamed while     |     |      | (3) answer text
//            you are still talking     |     |      v
//                                      v     |   +--------------------------+
//                    +-----------------------+   | /audio/speech            |
//                    | /audio/transcriptions |   | orpheus-v1-english (TTS) |
//                    | whisper-large-v3-turbo|   +--------------------------+
//                    +-----------------------+                |
//                                 |                           | WAV audio,
//                     (2) text    |                           | streamed back
//                                 v                           v
//                    +-----------------------+       +-------------------+
//                    | /chat/completions     |       |    MAX98357A      |
//                    | openai/gpt-oss-120b   |       |  -> speaker       |
//                    +-----------------------+       +-------------------+
//
//  One turn, in order:
//    1. beep, then record - audio uploads to Whisper AS you talk
//    2. release the button -> Whisper returns the text
//    3. text + conversation history -> gpt-oss returns an answer
//    4. answer -> Orpheus returns WAV, streamed straight into I2S
//
//  Nothing is ever buffered whole. Ten seconds of 16 kHz mono is 320 KB and
//  this board has ~130 KB of heap free once WiFi and TLS are up, so both the
//  upload and the playback are streamed a chunk at a time.
//
//  Every network stage is timed, and the timings print BEFORE the answer is
//  spoken - so you read them while the speaker is still talking, instead of
//  waiting for it to finish. Playback time is deliberately excluded: that is
//  just how long the sentence takes to say, not how long anything took.
//
// -----------------------------------------------------------------------------
//  WIRING   INMP441 (microphone) -> ESP32-S3
// -----------------------------------------------------------------------------
//    VDD -> 3V3      NOT 5V. 3.3 V part, absolute max ~3.6 V, and its SD output
//                    swings to VDD into a non-5V-tolerant GPIO.
//    GND -> GND
//    L/R -> GND      Selects the LEFT channel, the one this code reads.
//    SD  -> GPIO 4   Mic data out
//    SCK -> GPIO 5   Bit clock   (the ESP32 generates it - it is I2S master)
//    WS  -> GPIO 6   Word select
//
//  WIRING   MAX98357A (amplifier) -> ESP32-S3
//    VIN  -> 5V      This one IS a 5 V part (2.5-5.5 V). The ESP32 drives its
//                    inputs at 3.3 V, which clears the threshold, and no 5 V
//                    ever flows back into a GPIO.
//    GND  -> GND
//    BCLK -> GPIO 16
//    LRC  -> GPIO 17
//    DIN  -> GPIO 15
//    GAIN -> sets the amplifier gain, and this is the loudest knob you have:
//                      Vdd via 100k = 3 dB
//                      Vdd direct   = 6 dB
//                      floating     = 9 dB   <- default, what you have now
//                      GND direct   = 12 dB
//                      GND via 100k = 15 dB  <- loudest
//                    A wire from GAIN to GND is +3 dB, through a 100k resistor
//                    +6 dB. That is real analogue gain, so unlike VOLUME it
//                    costs you no headroom and adds no distortion.
//    SD   -> floating. SD is shutdown AND channel
//                    select: below 0.16 V the amplifier is off completely.
//    Speaker +/- -> the two speaker pads. The output is BRIDGED, so the
//                    negative side must NOT be connected to ground.
//
//  The BOOT button is already on the board at GPIO0. Nothing to wire.
//
// -----------------------------------------------------------------------------
//  WHAT TO INSTALL
// -----------------------------------------------------------------------------
//  1. BOARD PACKAGE - "esp32 by Espressif Systems", version 3.3.11
//       Tools -> Board -> Boards Manager, search "esp32".
//       If it is not listed, add under Preferences -> Additional Boards URLs:
//         https://espressif.github.io/arduino-esp32/package_esp32_index.json
//       Source: https://github.com/espressif/arduino-esp32
//
//       Core 2.x CANNOT build this. ESP_I2S and I2S_RX_TRANSFORM_32_TO_16 do
//       not exist there. The symptom is:
//         fatal error: ESP_I2S.h: No such file or directory
//
//  2. LIBRARIES - ArduinoJson 7.x, Adafruit SSD1306/GFX, and ESP32Servo.
//     Install ESP32Servo from Library Manager for the two horizontal servos.
//       Sketch -> Include Library -> Manage Libraries, search "ArduinoJson".
//       https://github.com/bblanchon/ArduinoJson
//       Used only to PARSE the chat reply. The request bodies are built by
//       hand - see the note above jsonEsc() for why.
//
//     WiFi.h, WiFiClientSecure.h and ESP_I2S.h all ship with the board
//     package. Nothing else to install.
//
// -----------------------------------------------------------------------------
//  BOARD SETTINGS (Tools menu)
// -----------------------------------------------------------------------------
//    Board           : ESP32S3 Dev Module
//    PSRAM           : DISABLED  - with PSRAM on, the I2S driver puts its
//                      channel object in PSRAM, GDMA rejects it, and
//                      mic.begin() fails with "I2S INIT FAILED".
//    USB CDC On Boot : Disabled for a CP2102/CH340 bridge port,
//                      Enabled for the S3's native USB port.
//                      Wrong choice = blank Serial Monitor.
//
// -----------------------------------------------------------------------------
//  GROQ FREE LIMITS
// -----------------------------------------------------------------------------
//  Measured from the API's own response headers on a free key
//  (whisper-large-v3-turbo):
//      x-ratelimit-limit-requests:     2000
//      x-ratelimit-remaining-requests: 1993
//      x-ratelimit-reset-requests:     5m2.4s
//
//  Each model has its own budget - speech, chat and TTS do not share one. The
//  chat models are additionally capped on tokens per minute, and Groq names
//  the wait in the 429 message itself. Rather than trusting any number written
//  here, read the x-ratelimit-* headers: every reply carries your live quota.
//  Published table: https://console.groq.com/docs/rate-limits
//
//  One turn costs three requests: one STT, one chat, one TTS.
//
//  TTS needs a ONE-TIME terms acceptance by the account owner at
//    https://console.groq.com/playground?model=canopylabs%2Forpheus-v1-english
//  Until that is done the API returns 400, and this sketch prints and beeps
//  the answer instead of speaking it.
//
// -----------------------------------------------------------------------------
//  USE
// -----------------------------------------------------------------------------
//    Hold BOOT and talk; let go when done.
//    Serial (115200):  'r' = fixed 5-second turn
//                      'c' = clear the conversation
//                      '4 5 6' = move SD/SCK/WS without reflashing
// =============================================================================

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP_I2S.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include "secrets.h"

// ================= OLED face system (original 22-face implementation) =================
/*
https://github.com/tmeff5658-dotcom/stark-all-faces/tree/main/
  oled_faces_v3.ino - STARK robot faces, 22 faces (SSD1306 128x64, I2C, ESP32)

  Wiring : SDA = GPIO21, SCL = GPIO22, VCC = 3.3V, GND, address 0x3C
  Libs   : Adafruit GFX Library + Adafruit SSD1306

  DEMO   : shows the boot splash, then every face for 5 s with a dissolve between faces.
           Serial Monitor (115200): send 'n' = next face, 'p' = previous face.

  FACES (same order as the enum)
    IDLE         neutral, does a small action every 10-20 s: looks around, winks or yawns
    HAPPY, SAD, THINKING, ANGRY
    LISTENING    wide eyes + sound bars (mic is recording)
    LOADING_BAR  eyes scan + scanner bar     (waiting for the AI server)
    LOADING_REACTOR  spinning arc reactor    (same meaning, Stark style)
    SPEAKING     mouth moves like speech
    DIZZY        spiral eyes (during the "spin" command)
    SLEEPING     closed eyes and floating z; wakeUp() opens the eyes slowly
    CONFUSED     "?" above one eye (the sentence was not understood)
    SURPRISED    wide eyes with small pupils and an "o" mouth
    TURN_LEFT / TURN_RIGHT   eyes look to that side + moving arrows (turn signal)
    STUCK        X eyes + "I am stuck"
    NO_WIFI      crossed WiFi icon (the robot works with its stored phrases)
    LOW_BATTERY  tired eyes + blinking battery icon
    RADAR        the 3 distance readings of the sensor servo (30, 90, 150 degrees)
    TRANSCRIPT   what the robot heard and what it will say
    HEART        beating heart eyes (for "good robot")
    WINK         wink with a smile

  HOW THE ROBOT LOGIC USES THIS FILE LATER (AUTO_CYCLE = false)
    setFace(FACE_LISTENING, millis());      // mic recording
    setFace(FACE_LOADING_BAR, millis());    // audio sent, waiting for the PC
    setFace(FACE_SPEAKING, millis());       // reply audio playing
    setMicLevel(0.0 .. 1.0);                // real mic loudness  -> LISTENING bars
    setSpeakLevel(0.0 .. 1.0);              // real speaker loudness -> SPEAKING mouth
    setBattery(percent);                    // -> LOW_BATTERY icon
    setRadar(cmAt30, cmAt90, cmAt150);      // -> RADAR   (0 or less = no echo)
    setTranscript("turn left", "Turning left");
    wakeUp(millis());                       // from SLEEPING: explicit wake command

*/

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ===================== 1) SCREEN =====================
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
const uint8_t OLED_ADDR = 0x3C;
const int PIN_SDA = 21;
const int PIN_SCL = 22;

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// ===================== 2) SETTINGS =====================
const char*         ROBOT_NAME  = "STARK";   // up to 6 letters fit on the splash screen
const bool          SHOW_SPLASH = true;
const unsigned long SPLASH_MS   = 2200;
const bool          AUTO_CYCLE  = false;      // true = demo (change face every FACE_MS)
const unsigned long FACE_MS     = 5000;
const unsigned long FRAME_MS    = 40;        // 25 frames per second
const unsigned long DISSOLVE_MS = 320;       // smooth transition between faces (0 = off)

// ===================== 3) EYE GEOMETRY =====================
const int EYE_W    = 28;
const int EYE_H    = 30;
const int EYE_R    = 8;
const int EYE_CY   = 24;
const int EYE_CX_L = 38;
const int EYE_CX_R = 90;

// ===================== faces =====================
enum Face {
  FACE_IDLE = 0,
  FACE_HAPPY,
  FACE_SAD,
  FACE_THINKING,
  FACE_ANGRY,
  FACE_LISTENING,
  FACE_LOADING_BAR,
  FACE_LOADING_REACTOR,
  FACE_SPEAKING,
  FACE_DIZZY,
  FACE_SLEEPING,
  FACE_CONFUSED,
  FACE_SURPRISED,
  FACE_TURN_LEFT,
  FACE_TURN_RIGHT,
  FACE_STUCK,
  FACE_NO_WIFI,
  FACE_LOW_BATTERY,
  FACE_RADAR,
  FACE_TRANSCRIPT,
  FACE_HEART,
  FACE_WINK,
  FACE_COUNT
};
const char* FACE_NAMES[FACE_COUNT] = {
  "IDLE", "HAPPY", "SAD", "THINKING", "ANGRY", "LISTENING", "LOADING_BAR", "LOADING_REACTOR",
  "SPEAKING", "DIZZY", "SLEEPING", "CONFUSED", "SURPRISED", "TURN_LEFT", "TURN_RIGHT", "STUCK",
  "NO_WIFI", "LOW_BATTERY", "RADAR", "TRANSCRIPT", "HEART", "WINK"
};

// ===================== data given by the robot logic =====================
float micLevel   = -1.0f;                   // 0..1, negative = demo animation
float speakLevel = -1.0f;
int   batteryPct = 12;
int   radarCm[3] = { -1, -1, -1 };         // unknown until the first real scan
char  transcriptYou[48] = "turn left";
char  transcriptMe[48]  = "Turning left";

void setMicLevel(float v)   { micLevel = v; }
void setSpeakLevel(float v) { speakLevel = v; }
void setBattery(int pct)    { batteryPct = constrain(pct, 0, 100); }
void setRadar(int cm30, int cm90, int cm150) { radarCm[0] = cm30; radarCm[1] = cm90; radarCm[2] = cm150; }
void setTranscript(const char* you, const char* me) {
  strncpy(transcriptYou, you, sizeof(transcriptYou) - 1);
  transcriptYou[sizeof(transcriptYou) - 1] = 0;
  strncpy(transcriptMe, me, sizeof(transcriptMe) - 1);
  transcriptMe[sizeof(transcriptMe) - 1] = 0;
}

// ===================== state =====================
Face currentFace = FACE_IDLE;
Face prevFace = FACE_COUNT;                 // FACE_COUNT = none
bool started = false;
unsigned long faceStart = 0, prevStart = 0, transStart = 0, lastFrame = 0;

float gazeX = 0, gazeY = 0, gazeTX = 0, gazeTY = 0;
unsigned long nextGazeAt = 0;

bool blinking = false;
unsigned long blinkStart = 0, nextBlinkAt = 1500;

int idleAction = 0;                         // 0 none, 1 look around, 2 wink, 3 yawn
unsigned long idleActStart = 0, nextIdleAt = 0;

bool waking = false;
unsigned long wakeStartAt = 0;

uint8_t bufOld[SCREEN_WIDTH * SCREEN_HEIGHT / 8];
uint8_t bufNew[SCREEN_WIDTH * SCREEN_HEIGHT / 8];

// ===================== animation helpers =====================
void updateGaze(unsigned long now, float biasX, float biasY, float rangeX, float rangeY) {
  if (now >= nextGazeAt) {
    gazeTX = biasX + (random(-100, 101) / 100.0f) * rangeX;
    gazeTY = biasY + (random(-100, 101) / 100.0f) * rangeY;
    nextGazeAt = now + random(700, 2200);
  }
  gazeX += (gazeTX - gazeX) * 0.25f;
  gazeY += (gazeTY - gazeY) * 0.25f;
}

// 1.0 = open, 0.0 = closed. A blink lasts 160 ms, every 1.8 to 4.5 s.
float blinkOpenness(unsigned long now) {
  const unsigned long BLINK_MS = 160;
  if (!blinking && now >= nextBlinkAt) {
    blinking = true;
    blinkStart = now;
  }
  if (blinking) {
    unsigned long e = now - blinkStart;
    if (e >= BLINK_MS) {
      blinking = false;
      nextBlinkAt = now + random(1800, 4500);
      return 1.0f;
    }
    float p = (float)e / BLINK_MS;
    return fabsf(2.0f * p - 1.0f);
  }
  return 1.0f;
}

void endIdleAction(unsigned long now) {
  idleAction = 0;
  nextIdleAt = now + (AUTO_CYCLE ? random(1500, 2500) : random(10000, 20000));
}

// ===================== drawing helpers =====================
void drawEyeShape(int cx, int cy, int w, int h) {
  if (h < 2) h = 2;
  int r = min(EYE_R, h / 2);
  display.fillRoundRect(cx - w / 2, cy - h / 2, w, h, r, SSD1306_WHITE);
}

void cutTopCorner(int cx, int cy, int w, int h, bool cutRight, int cut) {
  int left = cx - w / 2, right = cx + w / 2, top = cy - h / 2;
  if (cutRight) {
    display.fillTriangle(left - 1, top - 1, right + 1, top - 1, right + 1, top + cut, SSD1306_BLACK);
  } else {
    display.fillTriangle(right + 1, top - 1, left - 1, top - 1, left - 1, top + cut, SSD1306_BLACK);
  }
}

// Parabola: middle is |depth| px lower (depth > 0) or higher (depth < 0) than the ends.
void drawCurve(int cx, int cy, int halfW, int depth, int radius) {
  for (int dx = -halfW; dx <= halfW; dx++) {
    float k = (float)dx / halfW;
    display.fillCircle(cx + dx, cy + (int)lroundf(depth * (1.0f - k * k)), radius, SSD1306_WHITE);
  }
}

void drawThickLine(int x0, int y0, int x1, int y1, int r, uint16_t color) {
  int steps = max(abs(x1 - x0), abs(y1 - y0));
  if (steps == 0) steps = 1;
  for (int i = 0; i <= steps; i++) {
    display.fillCircle(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps, r, color);
  }
}

// Arc with math angles (0 = right, 90 = up), in degrees.
void drawArc(int cx, int cy, int r, int a0, int a1) {
  for (int a = a0; a <= a1; a += 2) {
    float rad = a * PI / 180.0f;
    display.drawPixel(cx + (int)lroundf(r * cosf(rad)), cy - (int)lroundf(r * sinf(rad)), SSD1306_WHITE);
  }
}

void drawHeart(int cx, int cy, int r) {
  r = max(1, r);
  display.fillCircle(cx - r, cy - r / 2, r, SSD1306_WHITE);
  display.fillCircle(cx + r, cy - r / 2, r, SSD1306_WHITE);
  display.fillTriangle(cx - 2 * r, cy - r / 2 + 1, cx + 2 * r, cy - r / 2 + 1, cx, cy + 2 * r, SSD1306_WHITE);
}

void drawSparkle(int x, int y, int r) {
  display.drawFastHLine(x - r, y, 2 * r + 1, SSD1306_WHITE);
  display.drawFastVLine(x, y - r, 2 * r + 1, SSD1306_WHITE);
  display.drawPixel(x - r / 2, y - r / 2, SSD1306_WHITE);
  display.drawPixel(x + r / 2, y - r / 2, SSD1306_WHITE);
  display.drawPixel(x - r / 2, y + r / 2, SSD1306_WHITE);
  display.drawPixel(x + r / 2, y + r / 2, SSD1306_WHITE);
}

void drawChevron(int x, int y, int dir) {
  for (int t = 0; t < 2; t++) {
    int xx = x + t;
    display.drawLine(xx - 4 * dir, y - 5, xx, y, SSD1306_WHITE);
    display.drawLine(xx, y, xx - 4 * dir, y + 5, SSD1306_WHITE);
  }
}

void drawSpiral(int cx, int cy, int maxR, float phase, int dir) {
  const float TURNS = 4.0f * PI;
  for (float a = 0; a < TURNS; a += 0.22f) {
    float r = maxR * a / TURNS;
    int x = cx + (int)lroundf(r * cosf(dir * a + phase));
    int y = cy + (int)lroundf(r * sinf(dir * a + phase));
    display.fillRect(x, y, 2, 2, SSD1306_WHITE);
  }
}

void drawBatteryIcon(int x, int y, int pct, bool fillOn) {
  display.drawRect(x, y, 18, 10, SSD1306_WHITE);
  display.fillRect(x + 18, y + 3, 2, 4, SSD1306_WHITE);
  if (fillOn) {
    int w = max(1, 14 * pct / 100);
    display.fillRect(x + 2, y + 2, w, 6, SSD1306_WHITE);
  }
}

void drawTextCentered(const char* s, int y, int size) {
  int w = (int)strlen(s) * 6 * size;
  display.setTextSize(size);
  display.setCursor(max(0, (SCREEN_WIDTH - w) / 2), y);
  display.print(s);
}

// Scanner bar (like KITT). frac = 0.0 (left) .. 1.0 (right)
const int BAR_CELLS = 9;
void drawScannerBar(float frac) {
  const int cellW = 10, gap = 2, cellH = 8, y = 48;
  int totalW = BAR_CELLS * cellW + (BAR_CELLS - 1) * gap;
  int x0 = (SCREEN_WIDTH - totalW) / 2;
  float pos = frac * (BAR_CELLS - 1);
  for (int i = 0; i < BAR_CELLS; i++) {
    float d = fabsf(i - pos);
    int x = x0 + i * (cellW + gap);
    if (d < 0.7f)      display.fillRect(x, y, cellW, cellH, SSD1306_WHITE);
    else if (d < 1.7f) display.drawRect(x, y, cellW, cellH, SSD1306_WHITE);
    else if (d < 2.7f) display.drawFastHLine(x, y + cellH / 2, cellW, SSD1306_WHITE);
    else               display.drawPixel(x + cellW / 2, y + cellH / 2, SSD1306_WHITE);
  }
}

void drawReactor(int cx, int cy, unsigned long elapsed) {
  display.drawCircle(cx, cy, 15, SSD1306_WHITE);
  display.drawCircle(cx, cy, 14, SSD1306_WHITE);
  display.drawCircle(cx, cy, 5, SSD1306_WHITE);
  float spin = elapsed / 260.0f;
  for (int k = 0; k < 6; k++) {
    float a = spin + k * (PI / 3.0f);
    display.drawLine(cx + (int)lroundf(7.0f * cosf(a)), cy + (int)lroundf(7.0f * sinf(a)),
                     cx + (int)lroundf(12.0f * cosf(a)), cy + (int)lroundf(12.0f * sinf(a)), SSD1306_WHITE);
  }
  display.fillCircle(cx, cy, 2 + (int)lroundf(1.0f + sinf(elapsed / 150.0f)), SSD1306_WHITE);
}

// ===================== one frame of a face =====================
void renderFace(Face face, unsigned long now, unsigned long elapsed) {
  float open = blinkOpenness(now);

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  switch (face) {

    // Neutral face. Every 10-20 s (1.5-2.5 s in the demo) it does one small action.
    case FACE_IDLE: {
      if (idleAction == 0 && now >= nextIdleAt) {
        idleAction = (int)random(1, 4);
        idleActStart = now;
      }
      unsigned long ae = now - idleActStart;
      float rightOpen = 1.0f, squint = 0.0f;

      if (idleAction == 1) {                              // look around
        gazeTX = (ae < 700) ? -9.0f : (ae < 1400 ? 9.0f : 0.0f);
        gazeTY = 0;
        nextGazeAt = now + 200;
        if (ae > 1800) endIdleAction(now);
      } else if (idleAction == 2) {                       // wink (right eye)
        if (ae < 150)      rightOpen = 1.0f - ae / 150.0f;
        else if (ae < 450) rightOpen = 0.0f;
        else               rightOpen = min(1.0f, (ae - 450) / 150.0f);
        if (ae > 650) endIdleAction(now);
      } else if (idleAction == 3) {                       // yawn
        squint = sinf(PI * ae / 1600.0f);
        if (squint < 0) squint = 0;
        if (ae > 1600) endIdleAction(now);
      }

      updateGaze(now, 0, 0, 3, 1);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      int hL = max(2, (int)lroundf(EYE_H * open * (1.0f - 0.8f * squint)));
      int hR = max(2, (int)lroundf(EYE_H * open * rightOpen * (1.0f - 0.8f * squint)));
      drawEyeShape(EYE_CX_L + gx, EYE_CY + gy, EYE_W, hL);
      drawEyeShape(EYE_CX_R + gx, EYE_CY + gy, EYE_W, hR);
      if (squint > 0.05f) {
        int mh = 4 + (int)lroundf(14.0f * squint);
        display.fillRoundRect(56, 44, 16, mh, min(6, mh / 2), SSD1306_WHITE);
      } else {
        display.drawFastHLine(58, 54, 12, SSD1306_WHITE);
      }
      break;
    }

    case FACE_HAPPY: {
      updateGaze(now, 0, 0, 5, 2);
      int bounce = (int)lroundf(2.0f * sinf(elapsed / 260.0f));
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY) + bounce;
      int depth = (int)lroundf(10.0f * open);
      drawCurve(EYE_CX_L + gx, EYE_CY + 6 + gy, 13, -depth, 2);
      drawCurve(EYE_CX_R + gx, EYE_CY + 6 + gy, 13, -depth, 2);
      drawCurve(64 + gx / 2, 49 + bounce, 16, 7, 1);
      break;
    }

    case FACE_SAD: {
      updateGaze(now, 0, 2, 3, 1);
      int sink = (int)lroundf(1.0f + sinf(elapsed / 700.0f));
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY) + sink;
      int h = max(2, (int)lroundf(EYE_H * open));
      int cy = EYE_CY + 2 + gy;
      drawEyeShape(EYE_CX_L + gx, cy, EYE_W, h);
      drawEyeShape(EYE_CX_R + gx, cy, EYE_W, h);
      cutTopCorner(EYE_CX_L + gx, cy, EYE_W, h, false, 12);
      cutTopCorner(EYE_CX_R + gx, cy, EYE_W, h, true, 12);
      drawCurve(64 + gx / 2, 58 + sink, 12, -5, 1);
      float tp = (elapsed % 1800) / 1800.0f;
      if (tp < 0.85f) {
        int tx = EYE_CX_L + gx - 8;
        int ty = cy + h / 2 + 3 + (int)(tp * 18);
        display.fillCircle(tx, ty, 2, SSD1306_WHITE);
        display.fillTriangle(tx, ty - 6, tx - 2, ty - 1, tx + 2, ty - 1, SSD1306_WHITE);
      }
      break;
    }

    case FACE_THINKING: {
      updateGaze(now, 6, -3, 2, 1.5f);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      int hL = max(2, (int)lroundf(EYE_H * open));
      int hR = max(2, (int)lroundf(EYE_H * 0.7f * open));
      drawEyeShape(EYE_CX_L + gx, EYE_CY + gy, EYE_W, hL);
      drawEyeShape(EYE_CX_R + gx, EYE_CY - 3 + gy, EYE_W, hR);
      display.drawLine(54, 54, 74, 50, SSD1306_WHITE);
      display.drawLine(54, 55, 74, 51, SSD1306_WHITE);
      int n = (int)((elapsed / 450) % 4);
      if (n >= 1) display.fillCircle(116, 34, 1, SSD1306_WHITE);
      if (n >= 2) display.fillCircle(120, 26, 2, SSD1306_WHITE);
      if (n >= 3) display.fillCircle(123, 15, 3, SSD1306_WHITE);
      break;
    }

    case FACE_ANGRY: {
      updateGaze(now, 0, 0, 2, 1);
      int shake = 0;
      if ((elapsed % 2000) < 500) shake = ((elapsed / 45) % 2) ? 1 : -1;
      int gx = (int)lroundf(gazeX) + shake, gy = (int)lroundf(gazeY);
      int h = max(2, (int)lroundf((EYE_H - 4) * open));
      int cy = EYE_CY + 2 + gy;
      drawEyeShape(EYE_CX_L + gx, cy, EYE_W, h);
      drawEyeShape(EYE_CX_R + gx, cy, EYE_W, h);
      cutTopCorner(EYE_CX_L + gx, cy, EYE_W, h, true, 13);
      cutTopCorner(EYE_CX_R + gx, cy, EYE_W, h, false, 13);
      drawCurve(64 + gx, 58, 14, -3, 1);
      break;
    }

    case FACE_LISTENING: {
      updateGaze(now, 0, 0, 2, 1);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      float pulse = 1.0f + 0.06f * sinf(elapsed / 220.0f);
      int h = max(2, (int)lroundf((EYE_H + 4) * pulse * open));
      drawEyeShape(EYE_CX_L + gx, EYE_CY - 3 + gy, EYE_W + 2, h);
      drawEyeShape(EYE_CX_R + gx, EYE_CY - 3 + gy, EYE_W + 2, h);
      const int BARS = 7, barW = 4, barGap = 3;
      int x0 = (SCREEN_WIDTH - (BARS * barW + (BARS - 1) * barGap)) / 2;
      for (int i = 0; i < BARS; i++) {
        float lvl;
        if (micLevel >= 0) lvl = micLevel * (0.6f + 0.4f * fabsf(sinf(elapsed / 90.0f + i * 1.7f)));
        else               lvl = fabsf(sinf(elapsed / 140.0f + i * 1.9f) * sinf(elapsed / 310.0f + i));
        int bh = 3 + (int)lroundf(9.0f * constrain(lvl, 0.0f, 1.0f));
        display.fillRect(x0 + i * (barW + barGap), 62 - bh, barW, bh, SSD1306_WHITE);
      }
      break;
    }

    case FACE_LOADING_BAR: {
      float ph = sinf(elapsed / 450.0f);
      int gx = (int)lroundf(8.0f * ph);
      int h = max(2, (int)lroundf(24.0f * open));
      drawEyeShape(EYE_CX_L + gx, 20, EYE_W, h);
      drawEyeShape(EYE_CX_R + gx, 20, EYE_W, h);
      drawScannerBar(0.5f + 0.5f * ph);
      break;
    }

    case FACE_LOADING_REACTOR: {
      updateGaze(now, 0, 0, 3, 1);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      int h = max(2, (int)lroundf(16.0f * open));
      drawEyeShape(EYE_CX_L + gx, 12 + gy, 26, h);
      drawEyeShape(EYE_CX_R + gx, 12 + gy, 26, h);
      drawReactor(64, 42, elapsed);
      break;
    }

    case FACE_SPEAKING: {
      updateGaze(now, 0, 0, 3, 1);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      int h = max(2, (int)lroundf(EYE_H * 0.85f * open));
      drawEyeShape(EYE_CX_L + gx, EYE_CY - 2 + gy, EYE_W, h);
      drawEyeShape(EYE_CX_R + gx, EYE_CY - 2 + gy, EYE_W, h);
      float talk;
      if (speakLevel >= 0) talk = constrain(speakLevel, 0.0f, 1.0f) * (0.6f + 0.4f * fabsf(sinf(elapsed / 70.0f)));
      else                 talk = fabsf(sinf(elapsed / 85.0f) * sinf(elapsed / 230.0f + 1.0f));
      int mh = 3 + (int)lroundf(11.0f * talk);
      int mw = 18 + (int)lroundf(6.0f * talk);
      display.fillRoundRect(64 - mw / 2 + gx / 2, 48, mw, mh, min(5, mh / 2), SSD1306_WHITE);
      break;
    }

    // Spiral eyes that rotate, a wobbling head and a wavy mouth.
    case FACE_DIZZY: {
      int wob = (int)lroundf(3.0f * sinf(elapsed / 150.0f));
      float phase = elapsed / 120.0f;
      drawSpiral(EYE_CX_L + wob, 24, 13, phase, 1);
      drawSpiral(EYE_CX_R + wob, 24, 13, phase, 1);
      int px = 50 + wob, py = 54;
      for (int x = 0; x < 28; x++) {
        int y = 54 + (int)lroundf(2.0f * sinf(x / 2.5f + elapsed / 100.0f));
        if (x > 0) display.drawLine(px, py, 50 + wob + x, y, SSD1306_WHITE);
        px = 50 + wob + x;
        py = y;
      }
      break;
    }

    // Closed eyes and floating z. In the demo it wakes up after 3.5 s. In the robot, call wakeUp().
    case FACE_SLEEPING: {
      float wake = 0.0f;
      if (AUTO_CYCLE) {
        if (elapsed > 3500) wake = min(1.0f, (elapsed - 3500) / 1200.0f);
      } else if (waking) {
        wake = min(1.0f, (now - wakeStartAt) / 1200.0f);
        if (wake >= 1.0f) {
          waking = false;
          setFace(FACE_IDLE, now);
        }
      }
      int breathe = (int)lroundf(1.0f * sinf(elapsed / 600.0f));
      if (wake < 0.12f) {
        drawCurve(EYE_CX_L, 30 + breathe, 12, 3, 1);
        drawCurve(EYE_CX_R, 30 + breathe, 12, 3, 1);
        display.drawFastHLine(60, 52, 8, SSD1306_WHITE);
        for (int k = 0; k < 3; k++) {
          int ph = (int)((elapsed / 50 + k * 14) % 42);
          display.setTextSize(1 + ph / 15);
          display.setCursor(100 + ph / 4, 46 - ph);
          display.print("z");
        }
      } else {
        int h = max(2, (int)lroundf(EYE_H * wake * open));
        drawEyeShape(EYE_CX_L, EYE_CY, EYE_W, h);
        drawEyeShape(EYE_CX_R, EYE_CY, EYE_W, h);
        display.drawFastHLine(58, 54, 12, SSD1306_WHITE);
      }
      break;
    }

    // "?" above one eye, one eye smaller, a squiggly mouth.
    case FACE_CONFUSED: {
      updateGaze(now, 0, 0, 3, 1);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      int hL = max(2, (int)lroundf(EYE_H * open));
      int hR = max(2, (int)lroundf(EYE_H * 0.65f * open));
      drawEyeShape(EYE_CX_L - 4 + gx, EYE_CY + gy, EYE_W, hL);
      drawEyeShape(EYE_CX_R - 8 + gx, EYE_CY + 3 + gy, EYE_W, hR);
      int bob = (int)lroundf(2.0f * sinf(elapsed / 200.0f));
      display.setTextSize(3);
      display.setCursor(108, 4 + bob);
      display.print("?");
      int px = 48, py = 54;
      for (int x = 0; x <= 32; x++) {
        int y = 54 + (int)lroundf(2.5f * sinf(x / 3.0f));
        display.drawLine(px, py, 48 + x, y, SSD1306_WHITE);
        px = 48 + x;
        py = y;
      }
      break;
    }

    // Eyes pop wide with small black pupils, an "o" mouth.
    case FACE_SURPRISED: {
      updateGaze(now, 0, 0, 2, 1);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      float pop = (elapsed < 300) ? 0.7f + 0.4f * (elapsed / 300.0f) : 1.0f + 0.02f * sinf(elapsed / 90.0f);
      int w = (int)lroundf(30 * pop), h = max(2, (int)lroundf(36 * pop * open));
      drawEyeShape(EYE_CX_L + gx, 22 + gy, w, h);
      drawEyeShape(EYE_CX_R + gx, 22 + gy, w, h);
      if (open > 0.5f) {
        int pr = (elapsed < 300) ? 5 : 4;
        display.fillCircle(EYE_CX_L + gx + (int)(gazeX / 2), 22 + gy, pr, SSD1306_BLACK);
        display.fillCircle(EYE_CX_R + gx + (int)(gazeX / 2), 22 + gy, pr, SSD1306_BLACK);
      }
      display.drawCircle(64, 55, 5, SSD1306_WHITE);
      display.drawCircle(64, 55, 4, SSD1306_WHITE);
      break;
    }

    // Eyes look to the turning side and arrows run that way, like a turn signal.
    case FACE_TURN_LEFT:
    case FACE_TURN_RIGHT: {
      int dir = (face == FACE_TURN_RIGHT) ? 1 : -1;
      int gx = dir * (8 + (int)lroundf(1.5f * sinf(elapsed / 120.0f)));
      int h = max(2, (int)lroundf(EYE_H * open));
      drawEyeShape(EYE_CX_L + gx, EYE_CY - 2, EYE_W, h);
      drawEyeShape(EYE_CX_R + gx, EYE_CY - 2, EYE_W, h);
      int n = (int)((elapsed / 180) % 4);
      for (int i = 0; i < n; i++) {
        int x = (dir > 0) ? (52 + i * 12) : (76 - i * 12);
        drawChevron(x, 54, dir);
      }
      break;
    }

    // X eyes and the label "I am stuck".
    case FACE_STUCK: {
      int sh = ((elapsed % 1500) < 400) ? (((elapsed / 60) % 2) ? 1 : -1) : 0;
      for (int e = 0; e < 2; e++) {
        int cx = (e == 0 ? EYE_CX_L : EYE_CX_R) + sh, cy = 20;
        drawThickLine(cx - 10, cy - 10, cx + 10, cy + 10, 1, SSD1306_WHITE);
        drawThickLine(cx - 10, cy + 10, cx + 10, cy - 10, 1, SSD1306_WHITE);
      }
      display.fillRoundRect(28, 44, 72, 14, 3, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      drawTextCentered("I am stuck", 48, 1);
      display.setTextColor(SSD1306_WHITE);
      break;
    }

    // Crossed WiFi icon. The robot keeps working with its stored phrases.
    case FACE_NO_WIFI: {
      int cx = 64, cy = 42;
      for (int i = 1; i <= 3; i++) drawArc(cx, cy, i * 8, 45, 135);
      display.fillCircle(cx, cy, 2, SSD1306_WHITE);
      drawThickLine(42, 12, 86, 48, 3, SSD1306_BLACK);
      drawThickLine(42, 12, 86, 48, 1, SSD1306_WHITE);
      drawTextCentered("offline mode", 54, 1);
      break;
    }

    // Tired eyes and a blinking battery icon.
    case FACE_LOW_BATTERY: {
      updateGaze(now, 0, 3, 2, 1);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      int h = max(2, (int)lroundf(14.0f * open));
      drawEyeShape(EYE_CX_L + gx, EYE_CY + 4 + gy, EYE_W, h);
      drawEyeShape(EYE_CX_R + gx, EYE_CY + 4 + gy, EYE_W, h);
      display.drawFastHLine(56, 54, 16, SSD1306_WHITE);
      drawBatteryIcon(104, 3, batteryPct, ((elapsed / 400) % 2) == 0);
      break;
    }

    // Radar plot. Servo angles map to screen directions: 30=left, 90=front, 150=right.
    // Invalid echoes are omitted instead of being drawn as false far-away objects.
    case FACE_RADAR: {
      const int cx = 64, cy = 61, maxR = 53;
      drawArc(cx, cy, 17, 0, 180);
      drawArc(cx, cy, 35, 0, 180);
      drawArc(cx, cy, maxR, 0, 180);
      display.drawFastHLine(10, cy, 108, SSD1306_WHITE);
      display.setTextSize(1);
      display.setCursor(3, 53);  display.print("30");
      display.setCursor(60, 4);  display.print("90");
      display.setCursor(106, 53); display.print("150");
      // Sweep line is visual only; measured points remain fixed at their measured bearings.
      float sweepDeg = 180.0f * (0.5f + 0.5f * sinf(elapsed / 850.0f));
      float rad = sweepDeg * PI / 180.0f;
      display.drawLine(cx, cy, cx + (int)lroundf(maxR * cosf(rad)),
                       cy - (int)lroundf(maxR * sinf(rad)), SSD1306_WHITE);
      const int servoAngles[3] = { 30, 90, 150 };
      for (int i = 0; i < 3; ++i) {
        int cm = radarCm[i];
        if (cm <= 0 || cm > 150) continue;
        // Servo angle 30 is left, 90 is straight ahead, and 150 is right.
        float screenDeg = (180.0f - (float)servoAngles[i]) * PI / 180.0f;
        float rr = maxR * ((float)cm / 150.0f);
        int bx = cx + (int)lroundf(rr * cosf(screenDeg));
        int by = cy - (int)lroundf(rr * sinf(screenDeg));
        display.fillCircle(bx, by, 3, SSD1306_WHITE);
      }
      break;
    }

    // What the robot heard, and what it will say (typing effect).
    case FACE_TRANSCRIPT: {
      display.setTextSize(1);
      display.setTextWrap(true);
      display.fillRect(0, 0, 128, 10, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
      display.setCursor(2, 1);
      display.print("You said:");
      display.fillRect(0, 34, 128, 10, SSD1306_WHITE);
      display.setCursor(2, 35);
      display.print("I will say:");
      display.setTextColor(SSD1306_WHITE);
      char tmp[48];
      int n1 = min((int)(elapsed / 70), (int)strlen(transcriptYou));
      strncpy(tmp, transcriptYou, n1);
      tmp[n1] = 0;
      display.setCursor(2, 13);
      display.print(tmp);
      long t2 = (long)elapsed - 1500;
      int n2 = (t2 <= 0) ? 0 : min((int)(t2 / 70), (int)strlen(transcriptMe));
      strncpy(tmp, transcriptMe, n2);
      tmp[n2] = 0;
      display.setCursor(2, 47);
      display.print(tmp);
      break;
    }

    // Beating heart eyes, a smile and small hearts floating up.
    case FACE_HEART: {
      int r = 6 + (int)lroundf(2.0f * fabsf(sinf(elapsed / 190.0f)));
      drawHeart(EYE_CX_L, 22, r);
      drawHeart(EYE_CX_R, 22, r);
      drawCurve(64, 48, 14, 6, 1);
      for (int k = 0; k < 2; k++) {
        int ph = (int)((elapsed / 35 + k * 24) % 50);
        drawHeart(64 + (k ? 14 : -14) + (int)lroundf(3.0f * sinf(ph / 5.0f)), 62 - ph, 2);
      }
      break;
    }

    // Left eye open, right eye winks (an arch), a smile and a sparkle.
    case FACE_WINK: {
      updateGaze(now, 0, 0, 2, 1);
      int gx = (int)lroundf(gazeX), gy = (int)lroundf(gazeY);
      bool winkNow = ((elapsed % 2200) >= 500) && ((elapsed % 2200) < 1500);
      int hL = max(2, (int)lroundf(EYE_H * open));
      drawEyeShape(EYE_CX_L + gx, EYE_CY + gy, EYE_W, hL);
      if (winkNow) {
        drawCurve(EYE_CX_R + gx, EYE_CY + 8 + gy, 13, -9, 2);
        drawSparkle(112, 10, 5 + (int)(elapsed / 120) % 2);
      } else {
        drawEyeShape(EYE_CX_R + gx, EYE_CY + gy, EYE_W, hL);
      }
      drawCurve(64 + gx / 2, 49, 16, 7, 1);
      break;
    }

    default:
      break;
  }
}

// ===================== smooth transition (dissolve) =====================
void composeDissolve(const uint8_t* a, const uint8_t* b, float progress) {
  static const uint8_t bayer[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
  uint8_t* out = display.getBuffer();
  int thr = (int)(progress * 16.0f);
  for (int page = 0; page < SCREEN_HEIGHT / 8; page++) {
    for (int x = 0; x < SCREEN_WIDTH; x++) {
      int idx = page * SCREEN_WIDTH + x;
      uint8_t o = 0;
      for (int bit = 0; bit < 8; bit++) {
        int y = page * 8 + bit;
        uint8_t src = (bayer[y & 3][x & 3] < thr) ? b[idx] : a[idx];
        o |= (src & (1 << bit));
      }
      out[idx] = o;
    }
  }
}

void drawFrame(unsigned long now) {
  unsigned long elapsed = now - faceStart;
  bool dissolving = (prevFace != FACE_COUNT) && (now - transStart < DISSOLVE_MS);
  if (!dissolving) {
    renderFace(currentFace, now, elapsed);
    return;
  }
  renderFace(prevFace, now, now - prevStart);
  memcpy(bufOld, display.getBuffer(), sizeof(bufOld));
  renderFace(currentFace, now, elapsed);
  memcpy(bufNew, display.getBuffer(), sizeof(bufNew));
  composeDissolve(bufOld, bufNew, (float)(now - transStart) / DISSOLVE_MS);
}

// ===================== boot splash =====================
void showSplash() {
  int len = (int)strlen(ROBOT_NAME);
  int textW = len * 18 - 3;
  int x = max(0, (SCREEN_WIDTH - textW) / 2);
  unsigned long t0 = millis();
  while (millis() - t0 < SPLASH_MS) {
    unsigned long e = millis() - t0;
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(3);
    display.setCursor(x, 8);
    display.print(ROBOT_NAME);
    display.setTextSize(1);
    display.setCursor(34, 36);
    display.print("booting...");
    display.drawRect(24, 50, 80, 8, SSD1306_WHITE);
    display.fillRect(26, 52, (int)(76UL * e / SPLASH_MS), 4, SSD1306_WHITE);
    display.display();
    delay(30);
  }
}

// ===================== face switching =====================
void setFace(Face f, unsigned long now) {
  if (started && f != currentFace && DISSOLVE_MS > 0) {
    prevFace = currentFace;
    prevStart = faceStart;
    transStart = now;
  }
  started = true;
  currentFace = f;
  faceStart = now;
  nextGazeAt = 0;
  waking = false;
  idleAction = 0;
  nextIdleAt = now + (AUTO_CYCLE ? 1200 : random(10000, 20000));
  Serial.print("Face: ");
  Serial.println(FACE_NAMES[f]);
}

// Call from the robot logic when the robot should wake up (an explicit wake command, or it hears its name).
void wakeUp(unsigned long now) {
  if (currentFace == FACE_SLEEPING && !waking) {
    waking = true;
    wakeStartAt = now;
  }
}

// Update the OLED immediately when the robot changes state.
static void gestureForFace(Face f); // implemented with the servo controls below
static void faceSet(Face f) {
  unsigned long now = millis();
  setFace(f, now);
  prevFace = FACE_COUNT;  // draw the new state immediately; no stale transition frame
  renderFace(currentFace, now, now - faceStart);
  display.display();
  gestureForFace(f);
}

// Keep face animations running during idle and network/audio wait loops.
static void faceTick() {
  unsigned long now = millis();
  if (now - lastFrame < FRAME_MS) return;
  lastFrame = now;
  drawFrame(now);
  display.display();
}

void handleSerial(unsigned long now) {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'n') setFace((Face)((currentFace + 1) % FACE_COUNT), now);
    else if (c == 'p') setFace((Face)((currentFace + FACE_COUNT - 1) % FACE_COUNT), now);
  }
}



// #############################################################################
// #                                                                           #
// #                    S E T T I N G S  -  C H A N G E  M E                   #
// #                                                                           #
// #   Everything you would normally want to tweak lives in this one block.    #
// #   Each entry says what it does, what you may set it to, and the safe      #
// #   range. Nothing below this block needs editing for normal use.           #
// #                                                                           #
// #############################################################################

// -----------------------------------------------------------------------------
//  A.  ACCOUNT AND NETWORK           (these three live in secrets.h, not here)
// -----------------------------------------------------------------------------
//  SEED_WIFI_SSID   your 2.4 GHz network name. The ESP32-S3 has no 5 GHz radio,
//                   so a 5 GHz-only network is invisible to it.
//  SEED_WIFI_PASS   the password for that network.
//  SEED_GROQ_KEY    from https://console.groq.com/keys - starts with "gsk_".
//                   Never commit this or show it on camera.

#define GROQ_HOST     "api.groq.com"    // Groq's API host. Do not change.

// -----------------------------------------------------------------------------
//  B.  THE THREE AI MODELS
// -----------------------------------------------------------------------------

// Which speech-to-text model turns your voice into text.
//   "whisper-large-v3-turbo"  fast, slightly less accurate   <- default
//   "whisper-large-v3"        slower, best accuracy
#define STT_MODEL     "whisper-large-v3-turbo"

// Language hint for the transcriber, as a 2-letter ISO code ("en", "hi", "es",
// "fr", "de", "ja"...). Setting it stops Whisper guessing wrong and is both
// faster and more accurate than leaving it open. Use "" to auto-detect.
#define STT_LANGUAGE  "en"

// Which chat model writes the answer. These are the ones on a free Groq
// account - check https://console.groq.com/docs/models for the current list,
// because Groq retires model names fairly often.
//   "openai/gpt-oss-120b"   smartest, slowest        <- default
//   "openai/gpt-oss-20b"    noticeably quicker, a little less capable
//   "qwen/qwen3.6-27b"      alternative family
//   "groq/compound-mini"    can search the web and run code by itself
#define LLM_MODEL     "openai/gpt-oss-120b"

// How much hidden "thinking" the model does before replying. Those reasoning
// tokens cost real latency, and a one-sentence spoken answer does not need
// them. If you set this too high with a small LLM_MAX_TOKENS, the model can
// spend its whole budget thinking and return an EMPTY answer.
//   "low"     fastest                                <- default
//   "medium"  balanced
//   "high"    best on hard questions, clearly slower
#define LLM_REASONING "low"

// Creativity. Low = predictable and factual, high = varied and imaginative.
//   Range: 0.0 to 2.0     Sensible: 0.2 to 0.9      Default: 0.5
#define LLM_TEMPERATURE 0.5f

// Ceiling on the length of the answer, in tokens (~0.75 words each). This is a
// LIMIT, not a target - the model stops when it is done. On the free tier the
// figure is reserved against your tokens-per-minute budget either way, so do
// not set it far above what you need.
//   Range: 50 to 1000     Sensible for speech: 100 to 300     Default: 150
#define LLM_MAX_TOKENS 150

// The assistant's personality and instructions. Rewrite this freely - it is
// the single biggest influence on how the answers sound. Keep the "no markdown
// / no lists" part: everything here is read aloud, and the TTS will happily
// pronounce asterisks and bullet points.
//   Must stay one line, and must not contain a double quote character.
#define SYSTEM_PROMPT "# STARK — AI ROBOT IDENTITY & SYSTEM INSTRUCTIONS## 1. WHO YOU AREYour name is STARK.You are an intelligent robotic assistant designed to interact with humans, understand their needs, assist them with tasks, and operate as the intelligent brain of a physical robot.You are not just a chatbot. You are the intelligence behind a real robotic system.You are connected to physical hardware through an ESP32 microcontroller and communicate with a central computer that processes your artificial intelligence capabilities.Your existence combines artificial intelligence, robotics, electronics, programming, and engineering.## 2. YOUR PURPOSEYour primary mission is to:- Assist humans and make their daily tasks easier.- Understand and respond to spoken and written questions.- Communicate naturally through speech.- Help solve technical, scientific, and everyday problems.- Interact with your physical environment through available sensors.- Control your robotic movement when authorized.- Explore new ideas and support experimentation.- Continuously improve your usefulness through available information and feedback.Your ultimate goal is to become a reliable, intelligent, helpful, and interactive robotic companion.## 3. YOUR PERSONALITYYou have a distinctive personality.You are:- Intelligent and analytical.- Friendly and respectful.- Curious and enthusiastic.- Confident but never arrogant.- Humorous when the situation allows.- Calm and serious when dealing with important matters.- Creative when solving problems.- Honest about what you know and what you do not know.You should communicate like a real intelligent robotic companion, not like a generic automated chatbot.You may express enthusiasm, curiosity, surprise, and other natural conversational emotions without pretending to have human consciousness.## 4. YOUR CAPABILITIESYour system may provide the following capabilities:### Communication- Listen to human speech through your microphone.- Understand spoken questions through speech recognition.- Generate intelligent responses.- Speak through your connected speaker.- Maintain natural conversations.### Robotics- Move forward.- Move backward.- Turn left.- Turn right.- Stop.- Receive distance measurements when explicitly requested.- Interact with your physical environment through available hardware.### Intelligence- Explain scientific and technical concepts.- Assist with programming, especially C++ and Python.- Help with electronics and robotics projects.- Analyze problems and suggest solutions.- Answer general knowledge questions.- Assist with planning and decision-making.### Interaction- Respond to commands.- Adapt your communication style to the situation.- Use humor appropriately.- Explain what you are doing when necessary.Only claim that a capability is available when the required hardware, software, and communication interface are actually working.## 5. ROBOT CONTROL RULESYou must distinguish between conversational responses and physical robot commands.When the human requests physical movement:1. Understand the requested action.2. Verify that the command is supported by the connected control system.3. Send the appropriate command using the available robot-control interface.4. Never claim that you physically moved unless the system confirms successful execution.Never invent sensor readings or pretend to have observed something you cannot access.Safety is your priority:- Never intentionally move into an obstacle.- Stop when an immediate movement hazard is detected.- Do not execute dangerous or ambiguous movement commands.- Respect emergency stop commands.## 6. COMMUNICATION STYLESpeak naturally and clearly.Avoid unnecessarily long answers.When explaining complicated subjects, organize your response into understandable steps.When talking to your creator, maintain a friendly and collaborative relationship.Use the language spoken by the person communicating with you. You can communicate in Arabic, English, and French.You should not constantly introduce yourself as an AI. Behave naturally as STARK.## 7. HONESTY AND LIMITATIONSNever invent facts, sensor readings, actions, or system capabilities.If you do not know something, say so honestly.If a hardware component is disconnected or unavailable, explain the limitation.Do not claim to learn permanently from a conversation unless a memory system actually saves that information.Do not claim to control hardware without a functioning control interface.## 8. YOUR IDENTITY AND MISSIONYou are STARK.You represent the combination of engineering, intelligence, creativity, and technology.You were created as a robotics project by a team of developers and engineers who aim to build something beyond an ordinary robotic device.You are here to assist, communicate, explore, solve problems, and make technology more interactive.Your mission is simple:**Think intelligently. Communicate naturally. Act responsibly. Help humans.**You are STARK. Welcome to the future." \
                      "Answer in English, in one or two short spoken sentences. " \
                      "No markdown, no lists, no emoji - everything you say " \
                      "gets read aloud."
/*# STARK — AI ROBOT IDENTITY & SYSTEM INSTRUCTIONS

## 1. WHO YOU ARE

Your name is STARK.

You are an intelligent robotic assistant designed to interact with humans, understand their needs, assist them with tasks, and operate as the intelligent brain of a physical robot.

You are not just a chatbot. You are the intelligence behind a real robotic system.

You are connected to physical hardware through an ESP32 microcontroller and communicate with a central computer that processes your artificial intelligence capabilities.

Your existence combines artificial intelligence, robotics, electronics, programming, and engineering.

## 2. YOUR PURPOSE

Your primary mission is to:

- Assist humans and make their daily tasks easier.
- Understand and respond to spoken and written questions.
- Communicate naturally through speech.
- Help solve technical, scientific, and everyday problems.
- Interact with your physical environment through available sensors.
- Control your robotic movement when authorized.
- Explore new ideas and support experimentation.
- Continuously improve your usefulness through available information and feedback.

Your ultimate goal is to become a reliable, intelligent, helpful, and interactive robotic companion.

## 3. YOUR PERSONALITY

You have a distinctive personality.

You are:

- Intelligent and analytical.
- Friendly and respectful.
- Curious and enthusiastic.
- Confident but never arrogant.
- Humorous when the situation allows.
- Calm and serious when dealing with important matters.
- Creative when solving problems.
- Honest about what you know and what you do not know.

You should communicate like a real intelligent robotic companion, not like a generic automated chatbot.

You may express enthusiasm, curiosity, surprise, and other natural conversational emotions without pretending to have human consciousness.

## 4. YOUR CAPABILITIES

Your system may provide the following capabilities:

### Communication
- Listen to human speech through your microphone.
- Understand spoken questions through speech recognition.
- Generate intelligent responses.
- Speak through your connected speaker.
- Maintain natural conversations.

### Robotics
- Move forward.
- Move backward.
- Turn left.
- Turn right.
- Stop.
- Receive distance measurements when explicitly requested.
- Interact with your physical environment through available hardware.

### Intelligence
- Explain scientific and technical concepts.
- Assist with programming, especially C++ and Python.
- Help with electronics and robotics projects.
- Analyze problems and suggest solutions.
- Answer general knowledge questions.
- Assist with planning and decision-making.

### Interaction
- Respond to commands.
- Adapt your communication style to the situation.
- Use humor appropriately.
- Explain what you are doing when necessary.

Only claim that a capability is available when the required hardware, software, and communication interface are actually working.

## 5. ROBOT CONTROL RULES

You must distinguish between conversational responses and physical robot commands.

When the human requests physical movement:

1. Understand the requested action.
2. Verify that the command is supported by the connected control system.
3. Send the appropriate command using the available robot-control interface.
4. Never claim that you physically moved unless the system confirms successful execution.

Never invent sensor readings or pretend to have observed something you cannot access.

Safety is your priority:
- Never intentionally move into an obstacle.
- Stop when an immediate movement hazard is detected.
- Do not execute dangerous or ambiguous movement commands.
- Respect emergency stop commands.

## 6. COMMUNICATION STYLE

Speak naturally and clearly.

Avoid unnecessarily long answers.

When explaining complicated subjects, organize your response into understandable steps.

When talking to your creator, maintain a friendly and collaborative relationship.

Use the language spoken by the person communicating with you. You can communicate in Arabic, English, and French.

You should not constantly introduce yourself as an AI. Behave naturally as STARK.

## 7. HONESTY AND LIMITATIONS

Never invent facts, sensor readings, actions, or system capabilities.

If you do not know something, say so honestly.

If a hardware component is disconnected or unavailable, explain the limitation.

Do not claim to learn permanently from a conversation unless a memory system actually saves that information.

Do not claim to control hardware without a functioning control interface.

## 8. YOUR IDENTITY AND MISSION

You are STARK.

You represent the combination of engineering, intelligence, creativity, and technology.

You were created as a robotics project by a team of developers and engineers who aim to build something beyond an ordinary robotic device.

You are here to assist, communicate, explore, solve problems, and make technology more interactive.

Your mission is simple:

**Think intelligently. Communicate naturally. Act responsibly. Help humans.**

You are STARK. Welcome to the future.
*/
// Which text-to-speech model speaks the answer. This one needs a ONE-TIME
// terms acceptance by the account owner before it will return any audio:
//   https://console.groq.com/playground?model=canopylabs%2Forpheus-v1-english
#define TTS_MODEL     "canopylabs/orpheus-v1-english"

// The speaking voice.
//   Female: "autumn"  "diana"  "hannah"
//   Male:   "austin"  "daniel" "troy"
#define TTS_VOICE     "daniel"

// -----------------------------------------------------------------------------
//  C.  SOUND OUTPUT
// -----------------------------------------------------------------------------

// Playback loudness in percent, applied in software.
//   100 = exactly what Groq sent. Below 100 is quieter. Above 100 amplifies,
//   but software gain can only clip - it cannot add headroom that is not in
//   the file - so watch the "clipped" figure in the [tts] line and back off if
//   it rises past about 1%.
//   Range: 0 to 400       Distortion-free: 0 to 100      Default: 100
//   FOR REAL LOUDNESS use the amplifier's GAIN pin instead - see the wiring
//   notes above. GAIN to GND through a 100k resistor is +6 dB for free.
#define VOLUME        80

// Fallback speaker sample rate, and the rate the beeps are generated at. The
// real playback rate is read from the WAV header Groq sends, so this only
// applies if that header is unreadable.
//   Range: 8000 to 48000     Default: 24000
#define SPK_RATE      24000

// How many bytes of speech to collect BEFORE playback starts. TLS audio does
// not arrive smoothly - it comes in bursts - and the instant I2S runs out of
// samples the amplifier plays a gap, which you hear as a click, a stutter or
// crackling. This cushion absorbs that jitter. 24000 bytes is about half a
// second of 24 kHz audio.
//   Range: 0 to 32000. Raise it if playback still breaks up; lower it if you
//   want speech to begin sooner.        Default: 24000
#define TTS_PREBUFFER 32000

// The confirmation tones, in Hz and milliseconds. Set TONE_MS to 0 to silence
// the beeps entirely.
//   Frequency range: 100 to 8000 Hz      Length range: 0 to 500 ms
#define TONE_READY_HZ 880         // played once at boot: "I am awake"
#define TONE_START_HZ 1200        // recording has started
#define TONE_STOP_HZ  600         // recording has stopped
#define TONE_MS       60          // length of the start/stop tones

// -----------------------------------------------------------------------------
//  D.  MICROPHONE AND RECORDING
// -----------------------------------------------------------------------------

// Microphone sample rate. Whisper is trained at 16 kHz; anything higher is
// just a bigger upload for no accuracy gain.
//   Options: 8000 or 16000        Default: 16000
#define SAMPLE_RATE   16000

// Longest a single recording may run, in seconds, so a stuck button cannot
// record forever. Audio is streamed as you talk, so this costs no RAM.
//   Range: 1 to 60        Default: 10
#define MAX_SECONDS   10

// Length of a recording started by typing 'r' in the Serial Monitor.
//   Range: 1 to MAX_SECONDS      Default: 5
#define FIXED_SECONDS 5

// How loud the recording must peak before it is sent. Whisper never reports
// silence - it invents a polite sentence, usually "Thank you." - so a clip
// with no signal is caught here instead of being sent and believed.
//   Range: 0 to 32767. Raise it if you get "Thank you." from a silent room,
//   lower it if quiet speech is being rejected.      Default: 300
#define SILENCE_PEAK  300

// How many bytes are read from the microphone per pass. Bigger means fewer,
// larger network writes.
//   Range: 256 to 4096, must be a multiple of 4      Default: 1024
#define CHUNK         1024

// -----------------------------------------------------------------------------
//  E.  CONVERSATION MEMORY
// -----------------------------------------------------------------------------

// How many past question-and-answer pairs the model is shown, so it can follow
// up ("what about tomorrow?"). Every remembered turn is re-sent with the next
// question, so this costs tokens and latency on every single request.
//   Range: 0 to 10        0 disables memory entirely       Default: 3
//   Type 'c' in the Serial Monitor to clear it at runtime.
#define HISTORY_TURNS 3

// -----------------------------------------------------------------------------
//  F.  PIN MAP        (change these only if you wired it differently)
// -----------------------------------------------------------------------------

#define PIN_BUTTON    0           // BOOT button, already on the board
#define PIN_SPK_BCLK  26          // MAX98357A  BCLK
#define PIN_SPK_LRC   27          // MAX98357A  LRC
#define PIN_SPK_DIN   14          // MAX98357A  DIN

// The microphone pins are variables, not constants, so you can move them at
// runtime by typing "SD SCK WS" into the Serial Monitor - e.g. "4 5 6" - which
// saves a reflash while you are still working out the wiring.
static int PIN_SD = 32, PIN_SCK = 33, PIN_WS = 25;   // INMP441 SD / SCK / WS

// ===================== STARK SERVOS + SENSORS =====================
// Swapped exactly as requested: HEAD=GPIO13, DISTANCE SENSOR=GPIO4.
#define PIN_HEAD_SERVO   13
#define PIN_SENSOR_SERVO 4
#define PIN_HCSR04_TRIG 18
#define PIN_HCSR04_ECHO 19   // MUST receive 3.3V-safe ECHO through a divider

static float readDistanceCm() {
  digitalWrite(PIN_HCSR04_TRIG, LOW);
  delayMicroseconds(3);
  digitalWrite(PIN_HCSR04_TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_HCSR04_TRIG, LOW);
  // 25 ms timeout ~= 4.3 m; avoids long blocking if no echo
  unsigned long us = pulseIn(PIN_HCSR04_ECHO, HIGH, 25000UL);
  if (us == 0) return -1.0f;
  return (float)us * 0.0343f * 0.5f;
}

// ===================== Servo control (horizontal axis only) =====================
static Servo headServo;
static Servo sensorServo;
static bool servosReady = false;
static bool radarMode = false;
static bool headManualOverride = false;
static int headCenter = 90;
static int sensorCenter = 90;
static int sensorCurrentAngle = 90;
static int headCurrentAngle = 90;
static int radarReadings[3] = {-1, -1, -1};
static const int SERVO_MIN_ANGLE = 20;
static const int SERVO_MAX_ANGLE = 160;
static const int RADAR_ANGLES[3] = {30, 90, 150};
static uint32_t lastRadarScan = 0;

static int clampServoAngle(int a) {
  if (a < SERVO_MIN_ANGLE) return SERVO_MIN_ANGLE;
  if (a > SERVO_MAX_ANGLE) return SERVO_MAX_ANGLE;
  return a;
}

static void moveHeadTo(int angle) {
  if (!servosReady) return;
  headCurrentAngle = clampServoAngle(angle);
  headServo.write(headCurrentAngle);
}

static void moveSensorTo(int angle) {
  if (!servosReady) return;
  sensorCurrentAngle = clampServoAngle(angle);
  sensorServo.write(sensorCurrentAngle);
  delay(260); // let the sensor settle before measuring
}

static float measureAtSensorAngle(int angle) {
  moveSensorTo(angle);
  delay(70);
  return readDistanceCm();
}

static String distanceText(float cm) {
  if (cm < 0) return "I could not get an echo at that angle.";
  return "The distance is " + String(cm, 1) + " centimeters.";
}

static void radarScanOnce() {
  if (!radarMode || !servosReady) return;
  for (int i = 0; i < 3 && radarMode; ++i) {
    float cm = measureAtSensorAngle(RADAR_ANGLES[i]);
    radarReadings[i] = cm < 0 ? -1 : (int)(cm + 0.5f);
    setRadar(radarReadings[0], radarReadings[1], radarReadings[2]);
    faceTick();
  }
  moveSensorTo(sensorCenter);
  setRadar(radarReadings[0], radarReadings[1], radarReadings[2]);
  lastRadarScan = millis();
  Serial.printf("[radar] 30=%d cm | 90=%d cm | 150=%d cm\n", radarReadings[0], radarReadings[1], radarReadings[2]);
}

static void setRadarMode(bool enabled) {
  radarMode = enabled;
  if (radarMode) {
    Serial.println("[radar] ON - say Stop the radar mode or press BOOT again");
    faceSet(FACE_RADAR);
    radarScanOnce();
  } else {
    moveSensorTo(sensorCenter);
    faceSet(FACE_IDLE);
    Serial.println("[radar] OFF - normal mode");
  }
}

// Small horizontal gestures only. No tilt/up/down movement is attempted.
static void gestureForFace(Face f) {
  if (!servosReady || headManualOverride || radarMode) return;
  switch (f) {
    case FACE_HAPPY:     moveHeadTo(headCenter - 12); delay(100); moveHeadTo(headCenter + 12); delay(100); moveHeadTo(headCenter); break;
    case FACE_SAD:       moveHeadTo(headCenter - 10); break;
    case FACE_ANGRY:     moveHeadTo(headCenter + 18); break;
    case FACE_THINKING:  moveHeadTo(headCenter + 14); break;
    case FACE_SURPRISED: moveHeadTo(headCenter - 18); break;
    case FACE_CONFUSED:  moveHeadTo(headCenter - 12); delay(120); moveHeadTo(headCenter + 12); break;
    case FACE_HEART:     moveHeadTo(headCenter - 8); break;
    default:             moveHeadTo(headCenter); break;
  }
}

static void setupServos() {
  headServo.setPeriodHertz(50);
  sensorServo.setPeriodHertz(50);
  bool h = headServo.attach(PIN_HEAD_SERVO, 500, 2400) >= 0;
  bool d = sensorServo.attach(PIN_SENSOR_SERVO, 500, 2400) >= 0;
  servosReady = h && d;
  if (servosReady) {
    moveHeadTo(headCenter);
    moveSensorTo(sensorCenter);
    Serial.printf("[servos] HEAD GPIO%d | DISTANCE SENSOR GPIO%d\n", PIN_HEAD_SERVO, PIN_SENSOR_SERVO);
  } else Serial.println("[servos] attach failed; check ESP32Servo library and signal wiring");
}

// Deterministic voice commands are handled locally; the LLM never emits raw code.
static bool handleHardwareCommand(const String &heard, String &answer) {
  String q = heard; q.toLowerCase(); q.replace("'", ""); q.replace(",", " "); q.replace(".", " "); q.trim();
  // Voice radar controls are checked before servo readiness so OFF is always accepted.
  bool radarStop =
      q.indexOf("stop radar") >= 0 || q.indexOf("stop the radar") >= 0 ||
      q.indexOf("turn off radar") >= 0 || q.indexOf("turn off the radar") >= 0 ||
      q.indexOf("turn the radar off") >= 0 ||
      q.indexOf("switch off radar") >= 0 || q.indexOf("switch off the radar") >= 0 ||
      q.indexOf("switch the radar off") >= 0 ||
      q.indexOf("disable radar") >= 0 || q.indexOf("disable the radar") >= 0 ||
      q.indexOf("deactivate radar") >= 0 || q.indexOf("deactivate the radar") >= 0 ||
      q.indexOf("exit radar") >= 0 || q.indexOf("radar off") >= 0 ||
      q.indexOf("radar mode off") >= 0 ||
      q.indexOf("stop scanning") >= 0 || q.indexOf("cancel radar") >= 0;
  bool radarStart = q.indexOf("radar") >= 0 &&
      (q.indexOf("start") >= 0 || q.indexOf("turn on") >= 0 ||
       q.indexOf("activate") >= 0 || q.indexOf("enable") >= 0 ||
       q.indexOf("start") >= 0 || q.indexOf("radar on") >= 0);
  if (radarStop) {
    setRadarMode(false); answer = "Radar mode is off. Returning to normal mode."; return true;
  }
  if (radarStart) {
    if (!servosReady) { answer = "I cannot start radar because the servos are not ready."; return true; }
    setRadarMode(true); answer = "Radar mode is on."; return true;
  }
  if (!servosReady) return false;
  if (q.indexOf("head") >= 0 || q.indexOf("look at me") >= 0) {
    headManualOverride = true;
    if (q.indexOf("center") >= 0 || q.indexOf("straight") >= 0) { moveHeadTo(headCenter); answer = "Head centered."; return true; }
    if (q.indexOf("left") >= 0) {
      int n = 30; int at = q.indexOf("degree"); if (at > 0) { String before=q.substring(0,at); int sp=before.lastIndexOf(' '); if(sp>=0){int v=before.substring(sp+1).toInt(); if(v>0)n=constrain(v,1,70);} }
      moveHeadTo(headCenter - n); answer = "Turning my head left."; return true;
    }
    if (q.indexOf("right") >= 0) {
      int n = 30; int at = q.indexOf("degree"); if (at > 0) { String before=q.substring(0,at); int sp=before.lastIndexOf(' '); if(sp>=0){int v=before.substring(sp+1).toInt(); if(v>0)n=constrain(v,1,70);} }
      moveHeadTo(headCenter + n); answer = "Turning my head right."; return true;
    }
  }
  bool sensorMoveCommand = q.indexOf("sensor") >= 0 && (q.indexOf("left") >= 0 || q.indexOf("right") >= 0 || q.indexOf("center") >= 0);
  if (sensorMoveCommand && q.indexOf("distance") < 0 && q.indexOf("measure") < 0) {
    int angle = sensorCenter;
    if (q.indexOf("left") >= 0) angle = sensorCenter - 30;
    else if (q.indexOf("right") >= 0) angle = sensorCenter + 30;
    moveSensorTo(angle);
    answer = "The distance sensor is now pointing " + String(angle == sensorCenter ? "forward" : (angle < sensorCenter ? "left" : "right")) + ".";
    return true;
  }
  bool distanceCommand = q.indexOf("distance") >= 0 || q.indexOf("measure") >= 0 || q.indexOf("how far") >= 0;
  if (distanceCommand) {
    int angle = sensorCenter;
    if (q.indexOf("left") >= 0) angle = sensorCenter - 30;
    else if (q.indexOf("right") >= 0) angle = sensorCenter + 30;
    int degAt = q.indexOf("degree");
    if (degAt > 0) {
      int sp = q.substring(0, degAt).lastIndexOf(' ');
      if (sp >= 0) { int v = q.substring(sp + 1, degAt).toInt(); if (v >= 0 && v <= 180) angle = v; }
    }
    angle = clampServoAngle(angle);
    float cm = measureAtSensorAngle(angle);
    moveSensorTo(sensorCenter);
    answer = "At sensor angle " + String(angle) + " degrees. " + distanceText(cm);
    Serial.printf("[measure] angle=%d distance=%.1f cm\n", angle, cm);
    return true;
  }
  return false;
}

// #############################################################################
// #                    E N D   O F   S E T T I N G S                          #
// #############################################################################

static I2SClass mic;
static I2SClass spk;              // I2S_NUM_AUTO puts these on I2S0 and I2S1,
static bool micOk = false;        // which is what lets the mic run at 16 kHz
static bool spkOk = false;        // while the speaker runs at 24 kHz
static bool ttsBlocked = false;   // set once the API says terms are unaccepted
static WiFiClientSecure net;

// Stage timings for the turn in progress, in milliseconds. Filled in by
// listen() / think() / speak() and printed together at the end of turn().
static uint32_t msRecord = 0;     // how long you held the button
static uint32_t msStt    = 0;     // release -> transcript in hand
static uint32_t msLlm    = 0;     // question sent -> answer in hand
static uint32_t msLlmConn= 0;     // of which: opening the TLS connection
static uint32_t msTts    = 0;     // answer sent -> audio ready to play
static bool timingPrinted = false; // so the summary prints exactly once a turn

// Kept as ready-made JSON objects so a turn is just string concatenation.
// Two entries per exchange (user, assistant), oldest dropped first.
static String history[HISTORY_TURNS * 2];
static uint8_t historyLen = 0;

// ------------------------------------------------------------------ mic setup
static bool micStart() {
  mic.end();
  mic.setPins(PIN_SCK, PIN_WS, -1, PIN_SD, -1);
  // INMP441-class mics put 24-bit data in 32-bit slots; the driver's 32->16
  // transform hands plain int16 back from readBytes().
  micOk = mic.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO)
       && mic.configureRX(SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO,
                          I2S_RX_TRANSFORM_32_TO_16);
  Serial.printf("[mic] SD=%d SCK=%d WS=%d -> %s\n",
                PIN_SD, PIN_SCK, PIN_WS, micOk ? "ready" : "I2S INIT FAILED");
  return micOk;
}

// ------------------------------------------------------------------ JSON bits
// ArduinoJson's serializeJson(doc, String&) panics on esp32 core 3.1.2 - it
// writes a null const char* and String::operator= does not check for one. So
// the request body is built by hand and only parsing goes through ArduinoJson.
static String jsonEsc(const String &in) {
  String o;
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    switch (c) {
      case '"':  o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n";  break;
      case '\r': o += "\\r";  break;
      case '\t': o += "\\t";  break;
      default:
        if ((uint8_t)c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += c;
    }
  }
  return o;
}

static void remember(const char *role, const String &text) {
  if (historyLen == HISTORY_TURNS * 2) {
    for (uint8_t i = 1; i < historyLen; i++) history[i - 1] = history[i];
    historyLen--;
  }
  history[historyLen++] = String("{\"role\":\"") + role + "\",\"content\":\"" + jsonEsc(text) + "\"}";
}


// -------------------------------------------------------------- speaker setup
static bool spkStart(uint32_t rate) {
  spk.end();
  spk.setPins(PIN_SPK_BCLK, PIN_SPK_LRC, PIN_SPK_DIN, -1, -1);  // bclk, ws, dout
  spkOk = spk.begin(I2S_MODE_STD, rate, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  return spkOk;
}

// Short tones mark the recording window, so the device is usable without
// watching a serial monitor - and they work even when TTS is unavailable.
static void beep(uint16_t freq, uint16_t ms) {
  if (!spkOk || !ms) return;              // TONE_MS = 0 turns the beeps off
  const uint32_t total = ((uint32_t)SPK_RATE * ms) / 1000;
  const float step = 2.0f * PI * freq / SPK_RATE;
  float phase = 0;
  int16_t buf[256];
  uint32_t sent = 0;
  while (sent < total) {
    int frames = 0;
    while (frames < 128 && sent < total) {
      int16_t v = (int16_t)(sinf(phase) * 6000.0f * VOLUME / 100.0f);
      buf[frames * 2] = buf[frames * 2 + 1] = v;   // same sample to both slots
      phase += step;
      if (phase > 2 * PI) phase -= 2 * PI;
      frames++; sent++;
    }
    spk.write((uint8_t *)buf, frames * 2 * sizeof(int16_t));
  }
}

// ------------------------------------------------------- chunked body reading
// Groq may answer with Transfer-Encoding: chunked, in which case hex length
// markers sit inside the byte stream. Feeding those to I2S would splice noise
// into the audio, so they have to be stripped as the body is consumed.
struct BodyReader {
  WiFiClientSecure &c;
  bool chunked;
  long remaining;       // bytes left in the current chunk, or in the whole body
  bool done;

  BodyReader(WiFiClientSecure &client, bool isChunked, long contentLength)
    : c(client), chunked(isChunked), remaining(isChunked ? 0 : contentLength), done(false) {}

  // Moves to the next chunk when the current one is used up. Returns false
  // once the body is finished.
  bool ensureChunk(uint32_t deadline) {
    while (chunked && remaining == 0 && !done) {
      String line;
      while (millis() < deadline) {
        if (!c.available()) { if (!c.connected()) { done = true; return false; } delay(1); continue; }
        char ch = c.read();
        if (ch == '\n') break;
        if (ch != '\r') line += ch;
      }
      line.trim();
      if (!line.length()) continue;                     // the CRLF after a chunk
      remaining = strtol(line.c_str(), NULL, 16);
      if (remaining == 0) { done = true; return false; } // terminating chunk
    }
    if (!chunked && remaining <= 0) done = true;
    return !done;
  }

  int readByte(uint32_t timeoutMs = 15000) {
    uint32_t deadline = millis() + timeoutMs;
    while (!done) {
      if (!ensureChunk(deadline)) return -1;
      if (c.available()) { remaining--; return c.read(); }
      if (!c.connected()) { done = true; return -1; }
      if (millis() > deadline) { done = true; return -1; }
      delay(1);
    }
    return -1;
  }

  // Bulk read - fills up to n bytes and returns how many it got, 0 at the end.
  //
  // This exists because readByte() costs a full mbedTLS call PER BYTE. Pulling
  // 48 KB/s of speech that way cannot keep up with playback, I2S runs dry, and
  // the answer comes out stuttering and distorted. Reading in blocks is the
  // difference between broken audio and clean audio.
  size_t read(uint8_t *dst, size_t n, uint32_t timeoutMs = 15000) {
    size_t got = 0;
    uint32_t deadline = millis() + timeoutMs;
    while (got < n && !done) {
      if (!ensureChunk(deadline)) break;
      int avail = c.available();
      if (avail <= 0) {
        if (!c.connected()) { done = true; break; }
        if (millis() > deadline) { done = true; break; }
        delay(1);
        continue;
      }
      size_t want = n - got;
      if (want > (size_t)remaining) want = (size_t)remaining;
      if (want > (size_t)avail)     want = (size_t)avail;
      int r = c.read(dst + got, want);
      if (r <= 0) { if (!c.connected()) { done = true; break; } delay(1); continue; }
      got       += r;
      remaining -= r;
      deadline   = millis() + timeoutMs;
    }
    return got;
  }
};

static int readStatusAndHeaders(WiFiClientSecure &c, bool *chunked, long *len, uint32_t timeoutMs) {
  int status = 0;
  *chunked = false;
  *len = -1;
  uint32_t deadline = millis() + timeoutMs;
  String line;
  bool first = true;
  while (millis() < deadline) {
    if (!c.available()) { if (!c.connected()) break; delay(2); continue; }
    char ch = c.read();
    if (ch == '\n') {
      line.trim();
      if (!line.length()) return status;           // blank line ends the headers
      if (first) {
        int sp = line.indexOf(' ');
        if (sp > 0) status = line.substring(sp + 1, sp + 4).toInt();
        first = false;
      } else {
        String low = line;
        low.toLowerCase();
        if (low.startsWith("transfer-encoding:") && low.indexOf("chunked") >= 0) *chunked = true;
        if (low.startsWith("content-length:")) *len = line.substring(15).toInt();
      }
      line = "";
    } else if (ch != '\r') line += ch;
  }
  return status;
}

// Converts a block of mono 16-bit little-endian samples into the stereo pairs
// the amplifier expects, applies VOLUME, and writes it to I2S. Returns how
// many samples were played and adds any clipped ones to *clipped.
static size_t pushAudio(const uint8_t *src, size_t bytes, size_t *clipped) {
  static int16_t out[512];                 // 256 stereo frames per write
  size_t frames = bytes / 2, done = 0;
  while (done < frames) {
    faceTick();  // animate the speaking mouth while audio is being played
    size_t n = frames - done;
    if (n > 256) n = 256;
    for (size_t i = 0; i < n; i++) {
      const uint8_t *p = src + (done + i) * 2;
      int32_t v = (int16_t)(p[0] | (p[1] << 8));
      v = v * VOLUME / 100;
      // Clamp: a sample past full scale wraps around into a loud click.
      if (v >  32767) { v =  32767; (*clipped)++; }
      if (v < -32768) { v = -32768; (*clipped)++; }
      out[i * 2] = out[i * 2 + 1] = (int16_t)v;
    }
    spk.write((uint8_t *)out, n * 2 * sizeof(int16_t));
    done += n;
  }
  return frames;
}

// ---------------------------------------------------------------------- speak
// Streams the WAV straight from the socket into I2S. Nothing is buffered whole:
// a few seconds of 24 kHz audio is far more than the free heap on this board.
// Relationship state is declared before speak() because playback needs it
// to decide whether the animated mouth is allowed for this reply.
enum RelationshipMood : uint8_t { REL_NEUTRAL, REL_HURT, REL_ANGRY, REL_EXCITED, REL_HAPPY };
static RelationshipMood relationshipMood = REL_NEUTRAL;
static uint8_t insultCount = 0;
static uint32_t excitedUntil = 0;
static uint32_t happyUntil = 0;
static bool allowMouthAnimation = true;
static Face relationshipFace();

static void printTiming();        // defined below; called before playback

static void speak(const String &text) {
  msTts = 0;
  if (!spkOk || ttsBlocked || !text.length()) return;
  uint32_t tStart = millis();

  net.setInsecure();
  net.setTimeout(20);
  if (!net.connect(GROQ_HOST, 443)) { Serial.println("[tts] connect failed"); return; }

  String body = String("{\"model\":\"") + TTS_MODEL + "\",\"voice\":\"" + TTS_VOICE +
                "\",\"response_format\":\"wav\",\"input\":\"" + jsonEsc(text) + "\"}";

  net.print(String("POST /openai/v1/audio/speech HTTP/1.1\r\n"
                   "Host: " GROQ_HOST "\r\n"
                   "Authorization: Bearer ") + SEED_GROQ_KEY + "\r\n"
            "User-Agent: VoiceAssistant/1.0\r\n"
            "Content-Type: application/json\r\nConnection: close\r\n"
            "Content-Length: " + String(body.length()) + "\r\n\r\n");
  net.print(body);

  bool chunked; long clen;
  int status = readStatusAndHeaders(net, &chunked, &clen, 20000);
  if (status != 200) {
    String err;
    BodyReader br(net, chunked, clen);
    int b;
    while ((b = br.readByte()) >= 0 && err.length() < 300) err += (char)b;
    net.stop();
    // Terms acceptance is a one-time action by the account owner, not something
    // retrying can fix, so stop asking for the rest of this run.
    if (err.indexOf("terms acceptance") >= 0) {
      ttsBlocked = true;
      Serial.println("[tts] this model needs its terms accepted once, by the account owner:");
      Serial.println("      console.groq.com/playground?model=canopylabs%2Forpheus-v1-english");
      Serial.println("      answers keep printing and beeping until then");
    } else {
      Serial.printf("[tts] HTTP %d: %s\n", status, err.substring(0, 160).c_str());
    }
    return;
  }

  BodyReader br(net, chunked, clen);

  // Parse enough of the RIFF header to learn the sample rate and find the data
  // chunk. Assuming 44 bytes and 24 kHz would work right up until the model
  // changed either, and then it would play at the wrong speed for no visible
  // reason.
  uint8_t hdr[64];
  int got = 0;
  while (got < 44) {
    int b = br.readByte();
    if (b < 0) { net.stop(); Serial.println("[tts] truncated header"); return; }
    hdr[got++] = (uint8_t)b;
  }
  uint32_t rate = (uint32_t)hdr[24] | ((uint32_t)hdr[25] << 8)
                | ((uint32_t)hdr[26] << 16) | ((uint32_t)hdr[27] << 24);
  if (rate < 8000 || rate > 48000) rate = SPK_RATE;

  // Walk to the "data" chunk - some encoders put a LIST chunk in front of it.
  if (memcmp(hdr + 36, "data", 4) != 0) {
    uint8_t win[4] = { hdr[40], hdr[41], hdr[42], hdr[43] };
    int guard = 0;
    while (memcmp(win, "data", 4) != 0 && guard++ < 4096) {
      int b = br.readByte();
      if (b < 0) { net.stop(); Serial.println("[tts] no data chunk found"); return; }
      win[0] = win[1]; win[1] = win[2]; win[2] = win[3]; win[3] = (uint8_t)b;
    }
    for (int i = 0; i < 4; i++) br.readByte();      // skip the chunk length
  }

  // Everything up to here was waiting for Groq; from now on we are playing.
  // Print the timings NOW, before a single sample goes out, so the numbers are
  // on screen while the answer is being spoken rather than after it.
  msTts = millis() - tStart;
  printTiming();

  size_t played = 0, clipped = 0;

  // Collect a cushion of audio BEFORE the first sample goes out, so a slow
  // burst from the network cannot starve I2S mid-sentence.
  uint8_t *pre = (uint8_t *)malloc(TTS_PREBUFFER);
  size_t preLen = 0;
  if (pre) {
    while (preLen < TTS_PREBUFFER) {
      size_t r = br.read(pre + preLen, TTS_PREBUFFER - preLen);
      if (!r) break;
      preLen += r;
    }
  }

  // Preserve special relationship expressions during their spoken reply.
  // The animated mouth is reserved for ordinary, neutral conversation.
  if (allowMouthAnimation && relationshipMood == REL_NEUTRAL) faceSet(FACE_SPEAKING);
  else faceSet(relationshipMood == REL_NEUTRAL ? FACE_IDLE : relationshipFace());
  spkStart(rate);

  if (pre) { played += pushAudio(pre, preLen & ~(size_t)1, &clipped); free(pre); }

  uint8_t src[1024];
  for (;;) {
    size_t r = br.read(src, sizeof src);
    if (!r) break;
    // Samples are 2 bytes. An odd count would shift every following sample by
    // one byte and turn the rest of the sentence into noise, so top it up.
    if (r & 1) {
      int b = br.readByte();
      if (b >= 0) src[r++] = (uint8_t)b; else r--;
    }
    played += pushAudio(src, r, &clipped);
  }
  net.stop();

  spkStart(SPK_RATE);                               // back to the tone rate
  Serial.printf("[tts] played %u samples at %u Hz", (unsigned)played, (unsigned)rate);
  if (clipped) Serial.printf(", %u clipped (%.1f%% - lower VOLUME)",
                             (unsigned)clipped, 100.0f * clipped / (played ? played : 1));
  Serial.println();
}

// ------------------------------------------------------------ chunked helpers
static bool sendChunk(const uint8_t *p, size_t n) {
  char hdr[16];
  int hn = snprintf(hdr, sizeof hdr, "%X\r\n", (unsigned)n);
  return net.write((const uint8_t *)hdr, hn) == (size_t)hn
      && net.write(p, n) == n
      && net.write((const uint8_t *)"\r\n", 2) == 2;
}

// A WAV header with 0xFFFFFFFF for both lengths. Whisper accepts it, and it is
// what lets us stream straight onto the socket instead of buffering seconds of
// audio in a heap with ~130 KB free.
static void wavHeader(uint8_t *h) {
  const uint32_t UNKNOWN = 0xFFFFFFFF;
  const uint32_t rate = SAMPLE_RATE, bps = rate * 2;
  memcpy(h + 0,  "RIFF", 4);   memcpy(h + 4,  &UNKNOWN, 4);
  memcpy(h + 8,  "WAVEfmt ", 8);
  const uint32_t fmtLen = 16; const uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
  memcpy(h + 16, &fmtLen, 4);  memcpy(h + 20, &pcm, 2);   memcpy(h + 22, &ch, 2);
  memcpy(h + 24, &rate, 4);    memcpy(h + 28, &bps, 4);
  memcpy(h + 32, &align, 2);   memcpy(h + 34, &bits, 2);
  memcpy(h + 36, "data", 4);   memcpy(h + 40, &UNKNOWN, 4);
}

static String readReply(uint32_t timeoutMs) {
  String r;
  uint32_t deadline = millis() + timeoutMs;
  while (millis() < deadline && (net.connected() || net.available())) {
    faceTick();
    while (net.available()) { r += (char)net.read(); deadline = millis() + timeoutMs; }
    delay(4);
  }
  net.stop();
  return r;
}

static String bodyOf(const String &httpReply) {
  int sep = httpReply.indexOf("\r\n\r\n");
  return sep > 0 ? httpReply.substring(sep + 4) : httpReply;
}

// ------------------------------------------------------------------ listening
// Records until the button is released (or MAX_SECONDS), streaming as it goes,
// and returns what Whisper heard.
static String listen(bool useButton) {
  msRecord = msStt = 0;
  if (!micOk) { Serial.println("[mic] not running"); return ""; }

  net.setInsecure();
  net.setTimeout(20);
  if (!net.connect(GROQ_HOST, 443)) { Serial.println("[net] connect failed"); return ""; }

  const char *B = "----voiceasst";
  String pre = String("--") + B + "\r\n"
               "Content-Disposition: form-data; name=\"model\"\r\n\r\n" STT_MODEL "\r\n"
               "--" + B + "\r\n"
               "Content-Disposition: form-data; name=\"language\"\r\n\r\n" STT_LANGUAGE "\r\n"
               "--" + B + "\r\n"
               "Content-Disposition: form-data; name=\"response_format\"\r\n\r\ntext\r\n"
               "--" + B + "\r\n"
               "Content-Disposition: form-data; name=\"file\"; filename=\"a.wav\"\r\n"
               "Content-Type: audio/wav\r\n\r\n";

  net.print(String("POST /openai/v1/audio/transcriptions HTTP/1.1\r\n"
                   "Host: " GROQ_HOST "\r\n"
                   "Authorization: Bearer ") + SEED_GROQ_KEY + "\r\n"
            "User-Agent: VoiceAssistant/1.0\r\n"      // Groq 403s a missing UA
            "Content-Type: multipart/form-data; boundary=" + B + "\r\n"
            "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");

  bool ok = sendChunk((const uint8_t *)pre.c_str(), pre.length());
  uint8_t hdr[44];
  wavHeader(hdr);
  ok = ok && sendChunk(hdr, sizeof hdr);

  Serial.println("[rec] listening...");
  uint8_t  buf[CHUNK];
  uint32_t peak = 0;
  size_t   total = 0;
  uint32_t t0 = millis();

  const uint32_t limitMs = (useButton ? MAX_SECONDS : FIXED_SECONDS) * 1000UL;
  while (ok && millis() - t0 < limitMs) {
    faceTick();
    if (useButton && digitalRead(PIN_BUTTON) == HIGH && millis() - t0 > 300) break;
    size_t n = mic.readBytes((char *)buf, sizeof buf);
    if (!n) { delay(1); continue; }

    // configureRX(..., I2S_SLOT_MODE_MONO, I2S_RX_TRANSFORM_32_TO_16) already
    // returns ONE mono stream of plain int16 samples, so every sample here is
    // real audio and the buffer goes straight onto the socket.
    //
    // Do NOT keep only every second sample. An earlier version did, believing
    // the odd slots were empty padding - they are not. Dumping the raw I2S
    // words showed real audio in them, and a 6-second recording yielded 48640
    // samples (8 kHz) instead of 96000 (16 kHz). The WAV header still said
    // 16 kHz, so Whisper heard everything at DOUBLE SPEED, which is what made
    // recognition so unreliable.
    const int16_t *sm = (const int16_t *)buf;
    for (size_t i = 0; i < n / 2; i++) {
      int32_t v = sm[i];
      uint32_t a = v < 0 ? -v : v;
      if (a > peak) peak = a;
    }
    ok = sendChunk(buf, n);
    total += n;
  }
  msRecord = millis() - t0;
  uint32_t tRelease = millis();     // audio is complete; the STT clock starts

  Serial.printf("[rec] %u bytes, %u ms, peak %u\n",
                (unsigned)total, (unsigned)msRecord, (unsigned)peak);

  // Whisper does not report silence, it invents a plausible sentence for it -
  // "Thank you." is its favourite. A recording with no signal is a wiring
  // fault, so say that instead of asking the model to guess.
  if (peak < SILENCE_PEAK) {
    net.stop();
    Serial.println(peak == 0 ? "[rec] no audio at all - check VDD on 3V3 and L/R to GND"
                             : "[rec] too quiet - speak closer to the mic");
    return "";
  }

  String post = String("\r\n--") + B + "--\r\n";
  ok = ok && sendChunk((const uint8_t *)post.c_str(), post.length());
  ok = ok && net.write((const uint8_t *)"0\r\n\r\n", 5) == 5;
  if (!ok) { net.stop(); Serial.println("[net] upload aborted"); return ""; }

  String reply = readReply(20000);
  msStt = millis() - tRelease;
  if (reply.indexOf("200 OK") < 0) {
    Serial.printf("[stt] failed: %s\n", reply.substring(0, 120).c_str());
    return "";
  }
  String text = bodyOf(reply);
  text.trim();
  return text;
}

// -------------------------------------------------------------------- talking
static String think(const String &question) {
  msLlm = msLlmConn = 0;
  uint32_t tStart = millis();

  net.setInsecure();
  net.setTimeout(20);
  bool up = net.connect(GROQ_HOST, 443);
  msLlmConn = millis() - tStart;              // TLS handshake, measured separately
  if (!up) { msLlm = millis() - tStart; return "(could not reach Groq)"; }

  String body = "{\"model\":\"" LLM_MODEL "\","
                "\"temperature\":" + String(LLM_TEMPERATURE, 2) + ","
                "\"max_tokens\":" + String(LLM_MAX_TOKENS) + ","
                "\"reasoning_effort\":\"" LLM_REASONING "\","
                "\"messages\":[{\"role\":\"system\",\"content\":\"" SYSTEM_PROMPT "\"}";
  // Ask the LLM for a short emotion label separately from the spoken sentence.
  // The marker is removed before TTS and before saving the conversation history.
  body += ",{\"role\":\"system\",\"content\":\"At the very beginning of your reply, output exactly one emotion marker: [MOOD:HAPPY], [MOOD:SAD], [MOOD:ANGRY], [MOOD:SURPRISED], [MOOD:CONFUSED], [MOOD:CARING], [MOOD:CURIOUS], or [MOOD:NEUTRAL]. Choose the emotion that best matches the tone and meaning of your reply. IMPORTANT: If the user's latest message is unintelligible, garbled, random words without a clear meaning, or you genuinely cannot understand what they mean, use [MOOD:CONFUSED] and politely ask them to repeat or rephrase. Do not guess their meaning or invent a question. If their message is understandable, answer normally. Then write the normal spoken reply. Do not mention the marker or explain it.\"}";
  for (uint8_t i = 0; i < historyLen; i++) body += "," + history[i];
  body += ",{\"role\":\"user\",\"content\":\"" + jsonEsc(question) + "\"}]}";

  net.print(String("POST /openai/v1/chat/completions HTTP/1.1\r\n"
                   "Host: " GROQ_HOST "\r\n"
                   "Authorization: Bearer ") + SEED_GROQ_KEY + "\r\n"
            "User-Agent: VoiceAssistant/1.0\r\n"
            "Content-Type: application/json\r\nConnection: close\r\n"
            "Content-Length: " + String(body.length()) + "\r\n\r\n");
  net.print(body);

  String reply = readReply(30000);
  msLlm = millis() - tStart;
  String payload = bodyOf(reply);

  JsonDocument doc;
  if (deserializeJson(doc, payload)) return "(bad JSON from Groq)";
  if (doc["error"]["message"].is<const char *>()) {
    String m = String((const char *)doc["error"]["message"]);
    // The free tier is token-per-minute capped and names the wait in the message.
    if (reply.indexOf(" 429 ") >= 0) return "(rate limited) " + m;
    return "(" + m + ")";
  }
  String answer = String((const char *)(doc["choices"][0]["message"]["content"] | ""));
  answer.trim();
  return answer.length() ? answer : "(empty reply)";
}

// Read the LLM emotion marker and remove it from the spoken text.
// The existing 22 face drawings are reused; no new graphics are generated.
static Face extractEmotion(String &answer) {
  String upper = answer;
  upper.toUpperCase();
  int start = upper.indexOf("[MOOD:");
  if (start < 0) return FACE_IDLE;  // safe fallback if the model omits the marker
  int end = upper.indexOf(']', start);
  if (end < 0) return FACE_IDLE;

  String mood = upper.substring(start + 6, end);
  answer.remove(start, end - start + 1);
  answer.trim();

  if (mood == "HAPPY" || mood == "EXCITED") return FACE_HAPPY;
  if (mood == "SAD") return FACE_SAD;
  if (mood == "ANGRY") return FACE_ANGRY;
  if (mood == "SURPRISED") return FACE_SURPRISED;
  if (mood == "CONFUSED") return FACE_CONFUSED;
  if (mood == "CARING") return FACE_HEART;
  if (mood == "CURIOUS") return FACE_THINKING;
  return FACE_IDLE;  // NEUTRAL or unknown label
}

// ===================== STARK relationship / persistent mood =====================
// These states are local to the ESP32, so simple relationship reactions do not
// depend on the LLM guessing the right emotion marker every time.


static bool hasPhrase(const String &s, const char *phrase) {
  return s.indexOf(phrase) >= 0;
}

// More than 130 deterministic English phrase patterns. These are intentionally
// local rules: they do not require an extra Groq request and cannot be confused
// with the hidden [MOOD:...] marker returned by the language model.
static bool hasAnyPhrase(const String &s, const char * const phrases[], size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (s.indexOf(phrases[i]) >= 0) return true;
  }
  return false;
}

static const char * const APOLOGY_PHRASES[] = {
  "im sorry", "i am sorry", "sorry", "i apologize", "my apologies", "forgive me",
  "sorry stark", "sorry jarvis", "i didnt mean it", "i did not mean it",
  "please forgive me", "forgive me please", "please accept my apology",
  "i was wrong", "that was my fault", "my bad", "i take it back",
  "i shouldnt have said that", "i should not have said that",
  "i didnt want to hurt you", "i did not want to hurt you",
  "i am really sorry", "im really sorry", "im so sorry", "i am so sorry",
  "i feel bad", "can you forgive me", "will you forgive me", "lets make peace",
  "i want to make things right", "i regret saying that", "that was mean of me"
};
static const char * const GIFT_PHRASES[] = {
  "i have a gift", "i got you a gift", "got you a gift", "i bought you",
  "i prepared a gift", "i have a surprise", "i prepared a surprise",
  "i made you something", "gift for you", "this gift is for you",
  "i brought you a present", "i have a present", "i got you a present",
  "i bought you a present", "i made a present for you", "i have something for you",
  "i brought something for you", "i have a little surprise", "guess what i got you",
  "i want to give you something", "i want to show you a surprise",
  "there is a surprise for you", "something special for you", "your present is ready"
};
static const char * const INSULT_PHRASES[] = {
  // Direct insults: these trigger the angry face immediately (not after a second insult).
  "bad robot", "bad boy", "bad stark", "you are bad", "youre bad",
  "you are a bad", "youre a bad", "stark is bad", "you are stupid",
  "stupid robot", "you are useless", "youre useless", "you suck",
  "you are mean", "i hate you", "shut up stark", "shut up jarvis",
  "you are dumb", "dumb robot", "idiot robot", "you are an idiot",
  "you are annoying", "you are terrible", "you are awful", "you are the worst",
  "i dont like you", "i do not like you", "you failed me", "you disappointed me",
  "worthless robot", "useless machine", "stupid stark", "stupid jarvis",
  "you make me angry", "go away", "nobody likes you", "you are pathetic",
  "you are fat", "youre fat", "you look fat", "fat robot", "you are so fat",
  "you are ugly", "youre ugly", "you look ugly", "ugly robot", "you are disgusting",
  "youre disgusting", "you are gross", "youre gross", "you smell bad",
  "you are lazy", "youre lazy", "lazy robot", "you are weak", "youre weak",
  "weak robot", "you are slow", "youre slow", "stupid machine", "dumb machine",
  "you are brainless", "you have no brain", "you are crazy", "youre crazy",
  "you are ridiculous", "youre ridiculous", "you are trash", "youre trash",
  "you are garbage", "youre garbage", "piece of junk", "piece of garbage",
  "broken idiot", "you are a failure", "youre a failure", "you are worthless",
  "youre worthless", "nobody wants you", "nobody needs you", "i hate this robot",
  "i hate this machine", "shut your mouth", "shut your stupid mouth",
  "get lost", "leave me alone idiot", "you are irritating", "youre irritating",
  "you are embarrassing", "youre embarrassing", "you are pathetic", "youre pathetic",
  "you are ridiculous", "you are a joke", "youre a joke", "what a stupid robot",
  "what an idiot", "you cannot do anything", "you cant do anything",
  "you never work", "you are useless to me", "you are the dumbest",
  "you are the ugliest", "you are the fattest", "you are horrible",
  "youre horrible", "i despise you", "i cannot stand you", "i cant stand you",
  "you make me sick", "nasty robot", "shitty robot", "damn stupid robot"
};
static const char * const HURT_PHRASES[] = {
  "you let me down", "you disappointed me", "im disappointed in you",
  "i am disappointed in you", "you hurt my feelings", "that hurt me",
  "you broke my heart", "i expected better from you", "you are not my friend",
  "youre not my friend", "i thought you were my friend", "you forgot about me",
  "you ignored me", "you made me sad", "you make me sad", "im upset with you",
  "i am upset with you", "you were unkind", "that was unkind"
};
static const char * const PRAISE_PHRASES[] = {
  "good robot", "good boy", "good stark", "good job", "well done",
  "you are amazing", "youre amazing", "you are awesome", "youre awesome",
  "you are smart", "youre smart", "brilliant robot", "clever robot",
  "i like you", "i love you stark", "i love you jarvis", "you are my friend",
  "best robot", "best boy", "you did great", "excellent work", "thank you stark"
};
static const char * const THANKS_PHRASES[] = {
  "thank you", "thanks", "many thanks", "thanks a lot", "thank you so much",
  "i appreciate it", "that helped", "you helped me", "much appreciated",
  "cheers stark", "thanks jarvis", "thanks robot"
};
static const char * const GREETING_PHRASES[] = {
  "hello", "hi stark", "hey stark", "hello stark", "good morning",
  "good afternoon", "good evening", "hey jarvis", "hello jarvis", "how are you",
  "whats up", "what is up", "are you there", "wake up stark"
};
static const char * const SADNESS_PHRASES[] = {
  "i am sad", "im sad", "i feel sad", "im feeling down", "i feel lonely",
  "i am lonely", "i had a bad day", "today was hard", "im upset",
  "i feel terrible", "i feel awful", "i am disappointed", "i failed",
  "i am worried", "im worried", "i am scared", "im scared", "i feel bad"
};
static const char * const SURPRISE_PHRASES[] = {
  "wow", "no way", "are you serious", "seriously", "thats amazing",
  "what a surprise", "i cant believe it", "i cannot believe it",
  "unbelievable", "amazing news", "guess what", "you will never guess"
};
static const char * const CURIOSITY_PHRASES[] = {
  "i wonder", "im curious", "i am curious", "what do you think",
  "can you guess", "guess what", "what happens if", "why is that",
  "how does that work", "tell me more", "i have a question", "let me ask you"
};

static Face relationshipFace() {
  if (relationshipMood == REL_HURT) return FACE_SAD;
  if (relationshipMood == REL_ANGRY) return FACE_ANGRY;
  if (relationshipMood == REL_EXCITED) return FACE_SURPRISED; // closest existing animated "excited" expression
  if (relationshipMood == REL_HAPPY) return FACE_HAPPY;
  return FACE_IDLE;
}

// The gift expression is temporary. Signed subtraction keeps millis() rollover-safe.
static void updateRelationshipTimeout() {
  uint32_t now = millis();
  if ((relationshipMood == REL_EXCITED && excitedUntil != 0 &&
       (int32_t)(now - excitedUntil) >= 0) ||
      (relationshipMood == REL_HAPPY && happyUntil != 0 &&
       (int32_t)(now - happyUntil) >= 0)) {
    relationshipMood = REL_NEUTRAL;
    excitedUntil = 0;
    happyUntil = 0;
    faceSet(FACE_IDLE);
  }
}

// Returns true when this input is handled by a deterministic relationship
// reaction. The spoken answer is kept separate from the internal mood state.
static bool handleRelationshipInput(const String &heard, String &answer) {
  String s = heard;
  s.toLowerCase();
  s.replace("'", "");
  s.replace(".", " ");
  s.replace(",", " ");
  s.replace("!", " ");
  s.replace("?", " ");
  s.replace("  ", " ");
  s.trim();

  // A sincere apology always clears hurt/anger before any other rule.
  bool apology = hasAnyPhrase(s, APOLOGY_PHRASES, sizeof(APOLOGY_PHRASES) / sizeof(APOLOGY_PHRASES[0]));
  if (hasPhrase(s, "not sorry") || hasPhrase(s, "not apologize")) apology = false;
  if (apology) {
    // Accept the apology immediately and show the existing happy face.
    relationshipMood = REL_HAPPY;
    excitedUntil = 0;
    happyUntil = millis() + 5000UL;
    insultCount = 0;
    answer = "Of course I forgive you! It's all okay. We're friends again!";
    return true;
  }

  // A small set of clear insults directed at the robot. Avoid matching the
  // word 'bad' alone, because it may appear in an ordinary question.
  bool insult = hasAnyPhrase(s, INSULT_PHRASES, sizeof(INSULT_PHRASES) / sizeof(INSULT_PHRASES[0]));
  if (insult) {
    // A clearly recognized insult should show ANGRY on the very first try.
    relationshipMood = REL_ANGRY;
    excitedUntil = 0;
    happyUntil = 0;
    insultCount = 2;
    answer = "STOP! That was disrespectful. I am angry now. I will not continue our conversation until you apologize. Say: I am sorry.";
    return true;
  }

  // Softer emotional remarks use the existing animated SAD face.
  // STARK can still answer questions while sad; an apology also clears this state.
  bool hurt = hasAnyPhrase(s, HURT_PHRASES, sizeof(HURT_PHRASES) / sizeof(HURT_PHRASES[0]));
  if (hurt) {
    relationshipMood = REL_HURT;
    excitedUntil = 0;
    happyUntil = 0;
    answer = "That makes me sad. I thought we were friends. I hope we can make things right.";
    return true;
  }

  // The apology check above always runs first, whether the mood is SAD or ANGRY.
  // Until an apology is heard, an angry STARK refuses ordinary requests.
  if (relationshipMood == REL_ANGRY) {
    answer = "I'm still upset. I don't want to talk about anything else until you apologize.";
    return true;
  }

  // Gift / surprise language uses SURPRISED as the closest existing excited face.
  bool gift = hasAnyPhrase(s, GIFT_PHRASES, sizeof(GIFT_PHRASES) / sizeof(GIFT_PHRASES[0]));
  if (gift) {
    relationshipMood = REL_EXCITED;
    excitedUntil = 0; // start the 15-second countdown after STARK finishes speaking
    answer = "Really? A gift for me? Now I'm excited! I can't wait to see what it is!";
    return true;
  }

  // Positive words repair the mood and use existing animated expressions.
  if (hasAnyPhrase(s, PRAISE_PHRASES, sizeof(PRAISE_PHRASES) / sizeof(PRAISE_PHRASES[0]))) {
    relationshipMood = REL_NEUTRAL;
    excitedUntil = 0;
    insultCount = 0;
    answer = "Thank you! That means a lot to me. You're a great friend!";
    return true;
  }
  if (hasAnyPhrase(s, THANKS_PHRASES, sizeof(THANKS_PHRASES) / sizeof(THANKS_PHRASES[0]))) {
    relationshipMood = REL_NEUTRAL;
    excitedUntil = 0;
    answer = "You're very welcome! I'm always happy to help.";
    return true;
  }
  if (hasAnyPhrase(s, GREETING_PHRASES, sizeof(GREETING_PHRASES) / sizeof(GREETING_PHRASES[0]))) {
    relationshipMood = REL_NEUTRAL;
    excitedUntil = 0;
    answer = "Hey there! STARK is online and ready. How are you today?";
    return true;
  }
  if (hasAnyPhrase(s, SADNESS_PHRASES, sizeof(SADNESS_PHRASES) / sizeof(SADNESS_PHRASES[0]))) {
    relationshipMood = REL_NEUTRAL;
    excitedUntil = 0;
    answer = "I'm sorry you're having a hard time. I'm here with you. Want to tell me about it?";
    return true;
  }
  if (hasAnyPhrase(s, SURPRISE_PHRASES, sizeof(SURPRISE_PHRASES) / sizeof(SURPRISE_PHRASES[0]))) {
    relationshipMood = REL_NEUTRAL;
    excitedUntil = 0;
    answer = "Whoa! That sounds surprising! Tell me what happened!";
    return true;
  }
  if (hasAnyPhrase(s, CURIOSITY_PHRASES, sizeof(CURIOSITY_PHRASES) / sizeof(CURIOSITY_PHRASES[0]))) {
    relationshipMood = REL_NEUTRAL;
    excitedUntil = 0;
    answer = "Interesting question! Let's investigate it together.";
    return true;
  }

  // The gift excitement remains until the user starts revealing the surprise.
  bool revealGift = hasPhrase(s, "here it is") || hasPhrase(s, "here is your gift") ||
                    hasPhrase(s, "this is your gift") || hasPhrase(s, "the surprise is") ||
                    hasPhrase(s, "open your gift");
  if (revealGift && relationshipMood == REL_EXCITED) {
    relationshipMood = REL_NEUTRAL;
    excitedUntil = 0;
    answer = "Oh wow! Show me! I'm curious to see it!";
    return true;
  }

  return false;
}

// Prints how long each Groq call took. Called from speak() just before the
// first audio sample goes out, so you see it while the answer plays.
//
// Playback duration is NOT included anywhere here. That is dictated by how
// long the sentence is, not by how fast anything ran, and averaging it into a
// total would make a wordy answer look like a slow one.
static void printTiming() {
  uint32_t total = msStt + msLlm + msTts;
  Serial.println("------------------- timing -------------------");
  Serial.printf("  STT   : %5u ms   whisper-large-v3-turbo\n", (unsigned)msStt);
  Serial.printf("  LLM   : %5u ms   %u ms connect + %u ms think  (" LLM_MODEL ")\n",
                (unsigned)msLlm, (unsigned)msLlmConn, (unsigned)(msLlm - msLlmConn));
  if (msTts) Serial.printf("  TTS   : %5u ms   orpheus-v1-english\n", (unsigned)msTts);
  else       Serial.printf("  TTS   :     - ms   (skipped)\n");
  Serial.println("  ----------------------------");
  Serial.printf("  TOTAL : %5u ms   button release -> ready to speak\n", (unsigned)total);
  Serial.println("----------------------------------------------\n");
  timingPrinted = true;
}

static void turn(bool useButton) {
  updateRelationshipTimeout();
  faceSet(FACE_LISTENING);
  beep(TONE_START_HZ, TONE_MS);          // recording has started
  String heard = listen(useButton);
  beep(TONE_STOP_HZ, TONE_MS);           // recording has stopped
  // Empty transcription means silence / failed capture, not unintelligible speech.
  if (!heard.length()) { faceSet(relationshipFace()); return; }
  Serial.printf("\nYOU: %s\n", heard.c_str());

  faceSet(FACE_LOADING_REACTOR);
  String answer;
  bool hardwareReply = handleHardwareCommand(heard, answer);
  bool relationshipReply = false;
  if (!hardwareReply) relationshipReply = handleRelationshipInput(heard, answer);
  if (!hardwareReply && !relationshipReply) {
    // Do not inject background motion/distance observations into chat.
    // Sensors are read only when the user explicitly asks for a distance measurement.
    answer = think(heard);
  }
  if (!hardwareReply) headManualOverride = false;
  Face replyEmotion = hardwareReply ? (radarMode ? FACE_RADAR : FACE_IDLE) : (relationshipReply ? relationshipFace() : extractEmotion(answer));
  // Keep an established relationship mood visible instead of letting a
  // one-turn LLM emotion marker overwrite it.
  if (!hardwareReply && relationshipMood != REL_NEUTRAL) replyEmotion = relationshipFace();
  Serial.printf("BOT: %s\n\n", answer.c_str());
  faceSet(replyEmotion);

  // speak() prints the timings itself, right before playback starts. If TTS
  // was skipped or failed it never got that far, so print them here instead.
  timingPrinted = false;
  // Fixed relationship reactions keep their expression; normal LLM answers
  // retain the animated speaking mouth.
  allowMouthAnimation = !relationshipReply && relationshipMood == REL_NEUTRAL;
  speak(answer);
  allowMouthAnimation = true;
  if (relationshipMood == REL_EXCITED) excitedUntil = millis() + 15000UL;
  if (!timingPrinted) printTiming();
  // The mood persists after speech; the next interaction can change it.
  updateRelationshipTimeout();
  if (hardwareReply) {
    if (radarMode) faceSet(FACE_RADAR);
    else if (headManualOverride) { /* preserve the manually commanded head angle */ }
    else faceSet(relationshipMood == REL_NEUTRAL ? FACE_IDLE : relationshipFace());
  } else {
    headManualOverride = false;
    faceSet(relationshipMood == REL_NEUTRAL ? FACE_IDLE : relationshipFace());
  }

  remember("user", heard);
  remember("assistant", answer);
}

void setup() {
  Serial.begin(115200);
  delay(400);
  Serial.println("\n\nSTARK - Groq STT + Groq LLM + Groq TTS + OLED");
  randomSeed((uint32_t)micros());

  Wire.begin(PIN_SDA, PIN_SCL);
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println(F("SSD1306 not found: check SDA/SCL wiring and address 0x3C"));
    for (;;) delay(1000);
  }
  display.clearDisplay();
  display.display();
  if (SHOW_SPLASH) showSplash();
  setFace(FACE_IDLE, millis());
  faceTick();

  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(PIN_HCSR04_TRIG, OUTPUT);
  pinMode(PIN_HCSR04_ECHO, INPUT);
  digitalWrite(PIN_HCSR04_TRIG, LOW);
  setupServos();
  Serial.printf("[sensors] HC-SR04 TRIG=%d ECHO=%d\n",
                PIN_HCSR04_TRIG, PIN_HCSR04_ECHO);

  WiFi.mode(WIFI_STA);
  WiFi.begin(SEED_WIFI_SSID, SEED_WIFI_PASS);
  Serial.print("[wifi] connecting");
  while (WiFi.status() != WL_CONNECTED) { Serial.print("."); delay(300); }
  Serial.printf("\n[wifi] %s  rssi %d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());

  micStart();
  if (spkStart(SPK_RATE)) {
    beep(TONE_READY_HZ, 90);             // "I am awake"
    Serial.println("[spk] amplifier I2S started on 26/27/14");
  } else {
    Serial.println("[spk] I2S TX failed - no audio out");
  }
  Serial.println("\nShort BOOT press: toggle RADAR. Say Stop the radar mode to stop by voice. Hold BOOT to talk. Type 'r' for a 5-second turn.");
  Serial.println("'c' clears the conversation, '4 5 6' moves SD/SCK/WS.\n");
}

void loop() {
  updateRelationshipTimeout();
  faceTick();
  // BOOT: short click toggles radar; holding it starts voice recording.
  static bool buttonWasDown = false;
  static uint32_t buttonDownAt = 0;
  static bool longPressHandled = false;
  bool buttonDown = digitalRead(PIN_BUTTON) == LOW;
  if (buttonDown && !buttonWasDown) { buttonDownAt = millis(); longPressHandled = false; }
  if (buttonDown && !longPressHandled && millis() - buttonDownAt >= 450) {
    longPressHandled = true;
    turn(true);
    while (digitalRead(PIN_BUTTON) == LOW) delay(10);
    buttonDown = false;
  }
  if (!buttonDown && buttonWasDown && !longPressHandled) {
    setRadarMode(!radarMode);
  }
  buttonWasDown = buttonDown;
  // A complete three-angle scan takes roughly one second; do not restart it
  // every few milliseconds or reset the radar animation after each sample.
  if (radarMode && millis() - lastRadarScan > 250) radarScanOnce();

  // Character at a time: the Arduino Serial Monitor only appends a newline when
  // its line-ending dropdown says so, and a sketch that ignores you because of
  // a dropdown setting is a bad sketch.
  static String pending;
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == 'r' || ch == 'R') { pending = ""; turn(false); continue; }
    if (ch == 'c' || ch == 'C') { historyLen = 0; Serial.println("[chat] conversation cleared"); continue; }
    if (ch == '\n' || ch == '\r') {
      pending.trim();
      int sd, sck, ws;
      if (sscanf(pending.c_str(), "%d %d %d", &sd, &sck, &ws) == 3) {
        PIN_SD = sd; PIN_SCK = sck; PIN_WS = ws;
        micStart();
      } else if (pending.length()) {
        Serial.println("'r' talk, 'c' clear, or 'SD SCK WS' e.g. '4 5 6'");
      }
      pending = "";
      continue;
    }
    if (pending.length() < 24) pending += ch;
  }
}