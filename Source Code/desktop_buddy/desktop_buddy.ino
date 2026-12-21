/*
  FRIDAY - ESP32 desktop buddy (talks to your Friday server on Azure)
  -------------------------------------------------------------------
  Say "Friday, what's the time?"  or say "Friday", wait for the beep, then ask.
  You can also hold the BOOT button while you talk (pressing BOOT while Friday
  is speaking also interrupts it).
  Press EN (reset) and Friday restarts, greets you and listens for your reply.

  Flow: INMP441 mic -> your server (speech to text, answer, voice via Groq)
        -> ESP32 DAC1 GPIO25 + DAC2 GPIO26 -> PAM8406 (L and R) -> two speakers

  Arduino IDE setup
    Boards Manager : "esp32" by Espressif Systems, version 3.x
    Board          : ESP32 Dev Module
    Upload Speed   : 115200 (more reliable)
    Library        : "Adafruit SSD1306" (accept the prompt to install Adafruit GFX + BusIO)
    secrets.h      : same folder as this file: Wi-Fi, server address, device token

  Wiring
    OLED SSD1306   VCC->3V3  GND->GND  SDA->GPIO21  SCL->GPIO22
    INMP441        VDD->3V3  GND->GND  L/R->GND  SCK->GPIO32  WS->GPIO33  SD->GPIO35
    PAM8406 input  L(in)->GPIO25  R(in)->GPIO26  G(in)->GND   +5V->VIN(5V)  GND->GND
    PAM8406 output L+/L- -> LEFT speaker     R+/R- -> RIGHT speaker
    LED            GPIO4 -> 220R -> LED long leg, short leg -> GND
    Button         on-board BOOT button (GPIO0), nothing to wire
*/

#include <WiFi.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ESP_I2S.h>
#include "secrets.h"   // WIFI_SSID, WIFI_PASS, SERVER_HOST, DEVICE_TOKEN

// ============================ EDIT THESE ============================
#define VOLUME      40                   // 0-100. Lower it if sound distorts or the ESP32 resets while talking
#define SPK_LEFT    1                    // 1 = use the left speaker  (DAC1, GPIO25)
#define SPK_RIGHT   1                    // 1 = use the right speaker (DAC2, GPIO26)
#define MIC_SHIFT   14                   // mic gain: 13 = louder, 15 = quieter. 12 was clipping badly
#define MIC_SLOT    I2S_STD_SLOT_LEFT    // L/R pin on GND = LEFT. If the mic reads silent, try I2S_STD_SLOT_RIGHT
#define MIC_RATE    16000                // Whisper understands 16 kHz far better than 8 kHz
#define PLAY_RATE   16000                // 16000 (clear) or 8000 (longer answers fit in memory)
#define VAD_RATIO   3.0f                 // speech = this many times louder than the room. Raise if noise wakes it
#define MIN_VOICE   40                   // quietest sound that counts as speech. Raise in noisy rooms, lower if it misses you
#define MIN_PEAK    25                   // a recording whose loudest moment is below this is treated as silence
#define SILENCE_MS  700                  // pause that ends a sentence
#define DEBUG_AUDIO 1                    // 1 = print mic levels in the Serial Monitor (115200) to help tuning
#define WAKE_WORD   0                    // 1 = always listening for "Friday" (costs a Gemini request per sound)
// ====================================================================

#define PIN_SDA      21
#define PIN_SCL      22
#define PIN_MIC_SCK  32
#define PIN_MIC_WS   33
#define PIN_MIC_SD   35
#define PIN_SPK_L    25   // DAC1 -> PAM8406 L input
#define PIN_SPK_R    26   // DAC2 -> PAM8406 R input
#define PIN_LED      4    // on = listening
#define PIN_BTN      0    // on-board BOOT button

#define SERVER_RATE  16000                      // the server always sends 16 kHz audio
#define DECIM        (SERVER_RATE / PLAY_RATE)  // 1 or 2: samples averaged into one
#define NET_TIMEOUT  20000
#define MIC_BLOCK    256    // samples per mic read
#define BLOCK_MS     (MIC_BLOCK * 1000 / MIC_RATE)
#define PRE_BLOCKS   (320 / BLOCK_MS)   // 320 ms kept from just before speech starts, so "Fri..." isn't cut off

// Declared before any function so Arduino's auto-generated prototypes can see it
enum Mood : uint8_t { M_IDLE, M_LISTEN, M_THINK, M_HAPPY, M_TEXT };

Adafruit_SSD1306 oled(128, 64, &Wire, -1);
I2SClass mic;
WiFiClient net;

// Audio buffer: many small blocks instead of one big malloc, because the ESP32 heap is fragmented.
// The same memory holds your recorded question, then Friday's spoken answer.
#define CHUNK       8192
#define MAX_CHUNKS  24
#define KEEP_FREE   (48 * 1024)   // memory left for Wi-Fi and everything else
uint8_t* chunk[MAX_CHUNKS];
int nChunks = 0;
size_t capacity() { return (size_t)nChunks * CHUNK; }
uint8_t& at(size_t i) { return chunk[i / CHUNK][i % CHUNK]; }

// ======================= screen (runs on its own core) =======================
volatile Mood mood = M_TEXT;
volatile int micLevel = 0;          // 0-100, live loudness while recording
volatile bool offline = false;      // server unreachable: shows "no server" under the eyes
char screenText[256] = "Waking up...";
volatile uint32_t textVersion = 1;
portMUX_TYPE textLock = portMUX_INITIALIZER_UNLOCKED;
uint32_t textUntil = 0;             // when the text gives way to the eyes again

void setText(const String& s, uint32_t ms = 15000) {
  portENTER_CRITICAL(&textLock);
  strncpy(screenText, s.c_str(), sizeof screenText - 1);
  screenText[sizeof screenText - 1] = 0;
  textVersion++;
  portEXIT_CRITICAL(&textLock);
  textUntil = millis() + ms;
  mood = M_TEXT;
}

void showText(const String& s) {   // word-wrapped, 21 chars x 8 lines
  oled.clearDisplay();
  oled.setCursor(0, 0);
  int line = 0, col = 0, i = 0, n = s.length();
  while (i < n && line < 8) {
    int j = s.indexOf(' ', i);
    if (j < 0) j = n;
    int len = j - i;
    if (col && col + 1 + len > 21) {
      if (++line >= 8) break;
      col = 0;
      oled.setCursor(0, line * 8);
    }
    if (col) { oled.print(' '); col++; }
    oled.print(s.substring(i, j));
    col += len;
    i = j + 1;
  }
  oled.display();
}

void centerText(const char* msg, int y) {
  int16_t x1, y1; uint16_t w, h;
  oled.getTextBounds(msg, 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((128 - w) / 2, y);
  oled.print(msg);
}

// One frame of the face. x/y = where the eyes look, lid = 0 (closed) .. 1 (open), lvl = mic loudness.
void drawEyes(Mood m, float x, float y, float lid, int lvl, uint32_t frame) {
  static const char* DOTS[] = {"Hmm", "Hmm.", "Hmm..", "Hmm..."};
  int w = 36, h = 28;
  if (m == M_LISTEN || lvl > 0) h = 30 + lvl / 6;   // eyes widen with your voice
  if (m == M_THINK) h = 16;                         // squint
  if (h > 44) h = 44;
  int eh = h * lid;
  if (eh < 2) eh = 2;

  oled.clearDisplay();
  for (int side = -1; side <= 1; side += 2) {
    int cx = 64 + side * 25 + (int)x, cy = 26 + (int)y;
    int top = cy - eh / 2;
    oled.fillRoundRect(cx - w / 2, top, w, eh, eh / 2 < 9 ? eh / 2 : 9, SSD1306_WHITE);
    if (m == M_HAPPY) {   // arched ^ ^ smiling eyes
      oled.fillRoundRect(cx - w / 2 + 6, top + eh / 3, w - 12, eh, 9, SSD1306_BLACK);
      oled.fillRect(cx - w / 2, top + eh - eh / 4, w, eh / 4 + 1, SSD1306_BLACK);
    } else if (eh > 10) { // the notch that gives the "U" look; it drifts with the gaze
      int nw = 6, nx = cx - nw / 2 + (int)x / 4;
      oled.fillRoundRect(nx, top - 3, nw, eh / 2 + 3, nw / 2, SSD1306_BLACK);
    }
  }
  if (m == M_LISTEN) oled.fillRect(14, 58, lvl, 3, SSD1306_WHITE);   // level bar
  else if (m == M_HAPPY) centerText("Yes?", 55);
  else if (m == M_THINK) centerText(DOTS[(frame / 8) % 4], 55);
  else if (offline) centerText("no server", 55);
  oled.display();
}

void eyesTask(void*) {
  Wire.begin(PIN_SDA, PIN_SCL);
  if (!oled.begin(SSD1306_SWITCHCAPVCC, 0x3C)) Serial.println("OLED not found (try address 0x3D)");
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);

  static const float LID[] = {1, 0.6f, 0.2f, 0, 0.2f, 0.6f, 1};   // eyelid openness through a blink
  float x = 0, y = 0, tx = 0, ty = 0;
  uint32_t nextLook = 0, nextBlink = 2000, shown = 0, frame = 0;
  int blink = 0;

  for (;;) {
    Mood m = mood;
    if (m == M_TEXT) {
      if (shown != textVersion) {
        char copy[sizeof screenText];
        portENTER_CRITICAL(&textLock);
        memcpy(copy, screenText, sizeof copy);
        shown = textVersion;
        portEXIT_CRITICAL(&textLock);
        showText(copy);
      }
      delay(40);
      continue;
    }
    shown = 0;
    uint32_t now = millis();
    int lvl = micLevel;
    frame++;

    if (m == M_THINK) {
      if (now > nextLook) { tx = tx > 0 ? -10 : 10; ty = -8; nextLook = now + 900; }
    } else if (m != M_IDLE || lvl > 0) {
      tx = 0; ty = 0;
    } else if (now > nextLook) {
      tx = random(-14, 15); ty = random(-6, 7);
      nextLook = now + 700 + random(3500);
    }
    x += (tx - x) * 0.35f;
    y += (ty - y) * 0.35f;

    if (!blink && now > nextBlink && (m == M_IDLE || m == M_THINK)) {
      blink = 1;
      nextBlink = now + 1500 + random(4500);
    }
    float lid = LID[blink];
    if (blink && ++blink >= 7) blink = 0;

    drawEyes(m, x, y, lid, lvl, frame);
    delay(25);
  }
}

// ----------------------------- HTTP -----------------------------
bool chunked;   // framing of the response being read
long left;      // bytes left in this chunk / body; -1 = until the server closes

int waitByte() {
  uint32_t t0 = millis();
  while (!net.available()) {
    if (!net.connected() || millis() - t0 > NET_TIMEOUT) return -1;
    delay(1);
  }
  return net.read();
}

String readLine() {
  String s;
  int c;
  while ((c = waitByte()) >= 0 && c != '\n')
    if (c != '\r') s += (char)c;
  return s;
}

bool writeAll(const uint8_t* p, size_t n) {
  while (n) {
    size_t w = net.write(p, n);
    if (!w) return false;
    p += w;
    n -= w;
  }
  return true;
}

int readHeaders() {
  String line = readLine();
  int status = line.length() >= 12 ? line.substring(9, 12).toInt() : 0;
  chunked = false;
  left = -1;
  while ((line = readLine()).length()) {
    line.toLowerCase();
    if (line.startsWith("transfer-encoding:") && line.indexOf("chunked") > 0) chunked = true;
    else if (line.startsWith("content-length:")) left = line.substring(15).toInt();
  }
  if (chunked) left = 0;
  return status;
}

int bodyRead(uint8_t* buf, int max) {   // handles both chunked and plain bodies; 0 = finished
  if (chunked && left == 0) {
    String sz = readLine();
    if (!sz.length()) sz = readLine();   // CRLF that closes the previous chunk
    left = strtol(sz.c_str(), nullptr, 16);
    if (left <= 0) { left = 0; chunked = false; return 0; }
  }
  if (left == 0) return 0;
  uint32_t t0 = millis();
  while (!net.available()) {
    if (!net.connected() || millis() - t0 > NET_TIMEOUT) return 0;
    delay(1);
  }
  int want = (left > 0 && left < max) ? (int)left : max;
  int n = net.read(buf, want);
  if (n <= 0) return 0;
  if (left > 0) left -= n;
  return n;
}

size_t readFull(uint8_t* buf, size_t n) {
  size_t got = 0;
  int r;
  while (got < n && (r = bodyRead(buf + got, n - got)) > 0) got += r;
  return got;
}

// ----------------------------- talking to the server -----------------------------
bool wifiOk() {   // reconnects if the router dropped us
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.println("Wi-Fi lost, reconnecting...");
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (uint32_t t0 = millis(); WiFi.status() != WL_CONNECTED && millis() - t0 < 8000;) delay(200);
  return WiFi.status() == WL_CONNECTED;
}

// Opens a request. For POST the caller sends `len` bytes of body right after.
bool request(const char* method, const String& path, size_t len) {
  net.stop();   // never reuse a half-open connection from an earlier request
  if (!wifiOk() || !net.connect(SERVER_HOST, 80, 5000)) {
    Serial.printf("Can't reach the server at %s (Wi-Fi %s)\n", SERVER_HOST,
                  WiFi.status() == WL_CONNECTED ? "ok" : "DOWN");
    offline = true;
    return false;
  }
  offline = false;
  net.printf("%s %s HTTP/1.1\r\nHost: %s\r\nX-Token: %s\r\nContent-Type: application/octet-stream\r\n"
             "Content-Length: %u\r\nConnection: close\r\n\r\n",
             method, path.c_str(), SERVER_HOST, DEVICE_TOKEN, (unsigned)len);
  return true;
}

String bodyLine() {
  String s;
  uint8_t c;
  while (bodyRead(&c, 1) == 1 && c != '\n') s += (char)c;
  return s;
}

// Reads the server's reply: "<kind>\n<text>\n" then 16-bit 16 kHz audio until the end.
// kind: answer (show + speak), wake (beep and listen), ignore (not for Friday), error (show).
// The voice lands in the audio buffer as 8-bit DAC values (mono; played on both speakers).
size_t reply(String& kind, String& text) {
  int status = readHeaders();
  if (status != 200) {
    net.stop();
    kind = "error";
    if (status == 401) text = "Wrong DEVICE_TOKEN in secrets.h";
    else if (status) { text = "Server error "; text += status; }
    else text = "No reply from the server";
    return 0;
  }
  kind = bodyLine();
  text = bodyLine();
  size_t n = 0, cap = capacity(), got;
  uint8_t buf[512];
  while (n < cap && (got = readFull(buf, sizeof buf)) >= 2 * DECIM) {
    for (size_t i = 0; i + 2 * DECIM <= got && n < cap; i += 2 * DECIM) {
      int sum = 0;
      for (int k = 0; k < DECIM; k++) sum += (int16_t)(buf[i + 2 * k] | buf[i + 2 * k + 1] << 8);
      int v = 128 + (sum / DECIM) * VOLUME / 25600;
      at(n++) = v < 0 ? 0 : (v > 255 ? 255 : v);
    }
  }
  net.stop();
  return n;
}

// Sends the recorded audio (first `bytes` of the buffer) and reads the reply.
size_t talk(const char* mode, size_t bytes, String& kind, String& text) {
  String path = "/talk?mode=";
  path += mode;
  path += "&rate=";
  path += MIC_RATE;
  kind = "error";
  text = "Can't reach Friday's server";
  if (!request("POST", path, bytes)) return 0;
  for (int k = 0; bytes; k++) {
    size_t n = bytes < CHUNK ? bytes : CHUNK;
    if (!writeAll(chunk[k], n)) { net.stop(); text = "Upload failed"; return 0; }
    bytes -= n;
  }
  return reply(kind, text);
}

// ----------------------------- microphone -----------------------------
int16_t pre[PRE_BLOCKS][MIC_BLOCK];   // ring of the most recent audio
int preHead = 0;                      // oldest block in the ring
float noiseFloor = 10;                // learned background loudness of the room
int loudest = 0, voicedBlocks = 0;    // stats of the last capture
int clipped = 0;                      // samples that hit the limit (too loud = MIC_SHIFT too low)

// Reads one block of audio as 16-bit samples. Returns its loudness (average level).
int readBlock(int16_t* out) {
  static int32_t dc = 0;   // mic DC offset, x256
  int32_t raw[MIC_BLOCK];
  size_t n = mic.readBytes((char*)raw, sizeof raw) / 4;
  long sum = 0;
  for (size_t i = 0; i < MIC_BLOCK; i++) {
    int32_t s = i < n ? raw[i] >> MIC_SHIFT : 0;   // INMP441 sends 24-bit audio in a 32-bit slot
    dc += (s * 256 - dc) >> 10;
    s -= dc >> 8;
    if (s > 32767) { s = 32767; clipped++; }
    else if (s < -32768) { s = -32768; clipped++; }
    out[i] = s;
    sum += s < 0 ? -s : s;
  }
  return sum / MIC_BLOCK;
}

// Is this block speech? Also keeps learning how loud the room normally is.
bool loud(int level) {
  bool v = level > noiseFloor * VAD_RATIO && level > MIN_VOICE;
  noiseFloor += (level - noiseFloor) * (v ? 0.002f : 0.05f);   // slow while loud, so a fan stops counting
  return v;
}

// Call repeatedly: keeps the pre-roll ring fresh and returns true once speech begins.
bool speechStarted() {
  static int run = 0;
  int lvl = readBlock(pre[preHead]);
  preHead = (preHead + 1) % PRE_BLOCKS;
  run = loud(lvl) ? run + 1 : 0;
  if (run * BLOCK_MS < 60) return false;   // ~60 ms of steady sound, not a click
  run = 0;
  return true;
}

size_t store(size_t pos, const int16_t* s) {
  for (int i = 0; i < MIC_BLOCK; i++) {
    at(pos++) = s[i] & 0xFF;
    at(pos++) = (s[i] >> 8) & 0xFF;
  }
  return pos;
}

// Records into the audio buffer until BOOT is released, or, in wake mode, until a pause.
// Returns bytes of audio.
size_t capture(bool holdButton) {
  size_t pos = 0, cap = capacity();
  if (!holdButton)
    for (int k = 0; k < PRE_BLOCKS && pos + 2 * MIC_BLOCK <= cap; k++)
      pos = store(pos, pre[(preHead + k) % PRE_BLOCKS]);
  int16_t blk[MIC_BLOCK];
  uint32_t lastVoice = millis();
  loudest = 0;
  clipped = 0;
  voicedBlocks = holdButton ? 0 : (60 + BLOCK_MS - 1) / BLOCK_MS;   // the onset blocks
  while (pos + 2 * MIC_BLOCK <= cap) {
    if (holdButton ? digitalRead(PIN_BTN) == HIGH : millis() - lastVoice > SILENCE_MS) break;
    int lvl = readBlock(blk);
    if (lvl > loudest) loudest = lvl;
    if (loud(lvl)) { lastVoice = millis(); voicedBlocks++; }
    micLevel = lvl / 6 > 100 ? 100 : lvl / 6;
    pos = store(pos, blk);
  }
  micLevel = 0;
#if DEBUG_AUDIO
  Serial.printf("Capture: %.1f s, loudest %d, room noise %d, clipped samples %d\n",
                pos / (MIC_RATE * 2.0f), loudest, (int)noiseFloor, clipped);
  if (clipped > 200) Serial.println("  -> too loud / distorted: raise MIC_SHIFT");
  else if (loudest < MIN_PEAK) Serial.println("  -> too quiet: lower MIC_SHIFT or check mic wiring/slot");
#endif
  return pos;
}

void flushMic(int ms = 400) {   // drop stale audio (our own speaker) before listening again
  int16_t junk[MIC_BLOCK];
  for (int t = 0; t < ms; t += BLOCK_MS) readBlock(junk);
  for (int k = 0; k < PRE_BLOCKS; k++) memset(pre[k], 0, sizeof pre[k]);   // forget the pre-roll too
}

// ----------------------------- speakers -----------------------------
inline void spk(uint8_t v) {   // one sample to the left and/or right speaker
  dacWrite(PIN_SPK_L, SPK_LEFT ? v : 128);
  dacWrite(PIN_SPK_R, SPK_RIGHT ? v : 128);
}

void play(size_t n) {
  uint32_t t0 = micros();
  for (size_t i = 0; i < n; i++) {
    if ((i & 255) == 0 && digitalRead(PIN_BTN) == LOW) break;   // BOOT interrupts Friday
    uint32_t due = t0 + (uint32_t)((uint64_t)i * 1000000 / PLAY_RATE);
    while ((int32_t)(micros() - due) < 0) {}
    spk(at(i));
  }
  spk(128);
}

void beep() {   // rising "boop-beep": Friday heard its name
  int amp = VOLUME * 128 / 300;
  const int freqs[] = {880, 1320};
  for (int f : freqs) {
    uint32_t half = 500000 / f, t = micros(), end = t + 90000;
    bool hi = false;
    while ((int32_t)(micros() - end) < 0) {
      spk(hi ? 128 + amp : 128 - amp);
      hi = !hi;
      t += half;
      while ((int32_t)(micros() - t) < 0) {}
    }
  }
  spk(128);
}

// ----------------------------- Friday -----------------------------
void oops(const String& m) {
  digitalWrite(PIN_LED, LOW);
  Serial.println(m);
  setText(m, 8000);
}

// Shows and speaks an answer, or shows what went wrong.
void respond(const String& kind, const String& text, size_t n) {
  digitalWrite(PIN_LED, LOW);
  if (kind != "answer") {
    if (text.length()) oops(text);
    else if (mood != M_TEXT) mood = M_IDLE;
    return;
  }
  Serial.print("Friday: ");
  Serial.println(text);
  setText(text);
  if (n) play(n);
  else Serial.println("(no voice - check the server log: journalctl -u friday -f)");
  textUntil = millis() + 15000;   // keep it readable after speaking
  flushMic();
}

// After the greeting or the beep: waits up to 6 s for you to start talking
// (no "Friday" needed), records it and answers.
void listenForReply() {
  digitalWrite(PIN_LED, HIGH);
  uint32_t t0 = millis();
  while (!speechStarted()) {
    if (millis() - t0 > 6000) {   // nobody answered
      digitalWrite(PIN_LED, LOW);
      if (mood != M_TEXT) mood = M_IDLE;
      return;
    }
    if (digitalRead(PIN_BTN) == LOW) { digitalWrite(PIN_LED, LOW); return; }   // loop() handles the button
  }
  mood = M_LISTEN;
  size_t bytes = capture(false);
  digitalWrite(PIN_LED, LOW);
  if (voicedBlocks * BLOCK_MS < 200 || loudest < MIN_PEAK) {   // noise, not a sentence
    mood = M_IDLE;
    return;
  }
  mood = M_THINK;
  String kind, text;
  size_t n = talk("ask", bytes, kind, text);
  respond(kind, text, n);
}

void greet() {   // runs at every start-up, so pressing EN means "say hello"
  String kind = "error", text = "Can't reach Friday's server";
  size_t n = 0;
  if (request("GET", "/greet", 0)) n = reply(kind, text);
  respond(kind, text, n);
  if (kind == "answer") listenForReply();
}

void askByButton() {
  mood = M_LISTEN;
  digitalWrite(PIN_LED, HIGH);
  size_t bytes = capture(true);
  digitalWrite(PIN_LED, LOW);
  mood = M_IDLE;
  if (bytes < MIC_RATE) return oops("Hold BOOT the whole time you talk");   // under 0.5 s
  if (loudest < MIN_PEAK) return oops("Mic too quiet. Check wiring or MIC_SLOT / MIC_SHIFT");
  mood = M_THINK;
  String kind, text;
  size_t n = talk("ask", bytes, kind, text);
  respond(kind, text, n);
}

// Someone started talking: record the sentence and let the server check if it's for Friday.
void heardSpeech() {
  size_t bytes = capture(false);
  if (voicedBlocks * BLOCK_MS < 200 || loudest < MIN_PEAK) return;   // a knock, a cough or hum
  Serial.println("Asking the server if that was for Friday...");
  String kind, text;
  size_t n = talk("wake", bytes, kind, text);   // the eyes keep idling: it may not be for Friday
  if (kind == "ignore") return;
  if (kind == "error") { Serial.println(text); flushMic(150); return; }   // keep the eyes on screen
  if (kind == "wake") {   // just "Friday": smile, beep, wait for the question
    mood = M_HAPPY;
    beep();
    flushMic(200);
    listenForReply();
    return;
  }
  respond(kind, text, n);
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_BTN, INPUT_PULLUP);
  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_LED, LOW);
  spk(128);   // park both speaker lines at mid-level to avoid pops
  xTaskCreatePinnedToCore(eyesTask, "eyes", 6144, nullptr, 1, nullptr, 0);   // face on core 0

  mic.setPins(PIN_MIC_SCK, PIN_MIC_WS, -1, PIN_MIC_SD);
  if (!mic.begin(I2S_MODE_STD, MIC_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, MIC_SLOT))
    Serial.println("Mic init failed");

  setText("Connecting WiFi...", 60000);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);   // faster replies
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (uint32_t t0 = millis(); WiFi.status() != WL_CONNECTED; delay(300)) {
    Serial.print('.');
    if (millis() - t0 > 20000) {
      String m = "Can't join Wi-Fi \"";
      m += WIFI_SSID;
      m += "\". Check secrets.h and use 2.4 GHz";
      setText(m, 60000);
      t0 = millis();
    }
  }
  Serial.println(WiFi.localIP());

  while (nChunks < MAX_CHUNKS && ESP.getFreeHeap() > KEEP_FREE + CHUNK) {
    chunk[nChunks] = (uint8_t*)malloc(CHUNK);
    if (!chunk[nChunks]) break;
    nChunks++;
  }
  Serial.printf("Ready. Free heap %u bytes. I can listen %.1f s and speak %.1f s\n",
                (unsigned)ESP.getFreeHeap(), capacity() / (MIC_RATE * 2.0f), capacity() / (float)PLAY_RATE);
  Serial.println("Say \"Friday\" or hold BOOT to talk");
  flushMic(500);   // let the mic settle after power-up
  greet();
}

void loop() {
  if (mood == M_TEXT && (int32_t)(millis() - textUntil) > 0) mood = M_IDLE;
  if (digitalRead(PIN_BTN) == LOW) {   // push-to-talk
    askByButton();
    while (digitalRead(PIN_BTN) == LOW) delay(10);
    return;
  }
  if (WAKE_WORD && speechStarted()) heardSpeech();
}
