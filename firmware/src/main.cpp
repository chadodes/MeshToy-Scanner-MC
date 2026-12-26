/*
  MeshToy-Scanner-MC — a MeshToys toy (SPEC: MeshToys v0.1)
  ---------------------------------------------------------
  Receive-only MeshCore scanner for the LilyGO T-LoRa Dual,
  forked from MultiPassRelayStation-MC 0.9.0 with the relay core
  removed: this firmware NEVER transmits (no bridge, no repeats,
  no adverts, no messages — the transmit path is deleted, not
  disabled).

  Each radio independently scans the MeshCore profiles checked
  for it in Settings: dwell on each profile for a few seconds,
  and when a valid packet is heard, park on that profile for a
  hold period (each further packet refreshes the hold, up to a
  max). Adverts and Public-channel texts are decoded into the
  live terminal; everything else lands as a metadata line.
  Per-profile heard stats live in RAM and on the dashboard.

  Profiles (radio params; communities sharing the Canada air
  params are one stop — a listener cannot hear a path-hash
  convention):
    Canada       910.525 MHz BW 62.5 SF7 CR 4/5
    NEO CR8      910.525 MHz BW 62.5 SF7 CR 4/8
    SCARCS       909.000 MHz BW 62.5 SF7 CR 4/5
    Private Fast 918.000 MHz BW 250  SF7 CR 4/5
  Sync word 0x12, preamble 32, TCXO 1.6 V, LDO regulator only,
  HP PA only — the standing T-LoRa Dual board rules.

  MeshToys citizenship: marketplace (direct-to-slot downloads),
  WiFi credential escrow, /flash page, meshtoy.local hostname,
  Launch buttons. Settings behind the 4-digit code (default
  1234). Serial: 1/2/b listen toggles, s stats, c clear
  seen-table, w WiFi setup (scan-and-pick) plus Improv
  Wi-Fi serial provisioning, h help.

  Rev 0.1.5: new Wi-Fi credentials (Improv or 'w') are tried
  first and saved (own NVS + meshtoy escrow) only after a
  successful connect; on failure the previous credentials are
  restored and reconnected, nothing bad persisted (first boot:
  nothing persisted). Mirrors the Meshtastic station 0.12.7
  Improv behaviour, extended to 'w'.
*/

#include <Arduino.h>
#include <RadioLib.h>
#include <SPI.h>
#include "mbedtls/sha256.h"
#include <Adafruit_NeoPixel.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <SPIFFS.h>
#include "esp_ota_ops.h"
#include "esp_image_format.h"
#include <SHA256.h>
#include <AES.h>

#define FW_REV "0.1.6"

// ---- Pins ---------------------------------------------------------------
#define LORA_SCK 25
#define LORA_MOSI 32
#define LORA_MISO 33

#define R1_CS 27
#define R1_IRQ 37
#define R1_RST 26
#define R1_BUSY 36

#define R2_CS 13
#define R2_IRQ 34
#define R2_RST 21
#define R2_BUSY 39

#define LED_PIN 5

#define SW1_TX 14
#define SW1_RX 10
#define SW2_TX 15
// SW2_RX is GPIO 9 — flash pin, never driven.

// ---- Per-side config ------------------------------------------------------
struct SideConfig {
  const char *label;  // "CA" / "PF"
  const char *preset; // "Canada" / "Private Fast"
  float freqMHz;
  float bwKhz;
  uint8_t sf;
  uint8_t cr; // coding rate denominator: 5 => 4/5
};

// Community profile table (SPEC.md §4 — the "province
// switcher"). Radio params only: path-hash size rides in each
// packet, and region scopes are a transport-code feature, so
// communities that share the Canada air params differ here
// only by name/note. TX power is 22 dBm on every profile.
struct Profile {
  const char *name;
  const char *tag;
  float freqMHz;
  float bwKhz;
  uint8_t sf;
  uint8_t cr;
  const char *note;
};
// Slots 4..7 are user presets, loaded from NVS at boot; their
// names live in customName so the table can point at them.
static char customName[4][16] = {"", "", "", ""};
static char customTag[4][4] = {"U1", "U2", "U3", "U4"};
static Profile kProfiles[] = {
    {"Canada", "CA", 910.525f, 62.5f, 7, 5, "Canada/USA preset (same air params)"},
    {"NEO CR8", "NEO", 910.525f, 62.5f, 7, 8, "Canada freq, CR 4/8"},
    {"SCARCS", "SC", 909.0f, 62.5f, 7, 5, "Southern Alberta freq"},
    {"Private Fast", "PF", 918.0f, 250.0f, 7, 5, "Chad's own nodes"},
    {"", "U1", 0, 0, 0, 0, "User preset"},
    {"", "U2", 0, 0, 0, 0, "User preset"},
    {"", "U3", 0, 0, 0, 0, "User preset"},
    {"", "U4", 0, 0, 0, 0, "User preset"},
    // MeshCore community presets (api.meshcore.nz config,
    // 2026-12-22), deduped: one stop per identical air-param
    // set, aliases named in the profile name. Canada/USA
    // collapse into index 0 above. Indices 0..7 never move
    // (NVS scan masks + user slots depend on them).
    {"Australia", "AU", 915.800f, 250.0f, 10, 5, "MeshCore preset"},
    {"Australia (Narrow)", "AUN", 916.575f, 62.5f, 7, 7, "MeshCore preset"},
    {"Australia (Mid)", "AUM", 915.075f, 125.0f, 9, 5, "MeshCore preset"},
    {"Australia: SA, WA / Brazil", "AU/BR", 923.125f, 62.5f, 8, 8,
     "SA, WA and Brazil share these air params"},
    {"Australia: QLD", "QLD", 923.125f, 62.5f, 8, 5, "MeshCore preset"},
    {"Costa Rica", "CR", 910.525f, 125.0f, 11, 5, "MeshCore preset"},
    {"EU/UK (Narrow) / Switzerland / Limburg", "EU/UK", 869.618f, 62.5f, 8, 8,
     "EU/UK Narrow, Switzerland and Limburg share these air params"},
    {"EU/UK (Deprecated)", "EU-OLD", 869.525f, 250.0f, 11, 5,
     "Deprecated MeshCore preset"},
    {"Czech Republic (Narrow)", "CZ", 869.432f, 62.5f, 7, 5, "MeshCore preset"},
    {"EU 433MHz (Long Range)", "EU433L", 433.650f, 250.0f, 11, 5,
     "MeshCore preset; 433 MHz - antenna mismatch on 915 hardware"},
    {"EU 433MHz (Narrow)", "EU433N", 433.650f, 62.5f, 8, 8,
     "MeshCore preset; 433 MHz - antenna mismatch on 915 hardware"},
    {"Hungary / Netherlands / Slovakia", "HU/NL", 869.618f, 62.5f, 7, 5,
     "Hungary, Netherlands and Slovakia share these air params"},
    {"New Zealand (Narrow)", "NZN", 917.375f, 62.5f, 7, 5, "MeshCore preset"},
    {"New Zealand (Gisborne)", "NZG", 917.375f, 250.0f, 11, 5, "MeshCore preset"},
    {"Portugal 433", "PT433", 433.375f, 62.5f, 9, 6,
     "MeshCore preset; 433 MHz - antenna mismatch on 915 hardware"},
    {"Portugal 868", "PT868", 869.618f, 62.5f, 7, 6, "MeshCore preset"},
    {"Thailand", "TH", 921.000f, 62.5f, 7, 5, "MeshCore preset"},
    {"USA - Southern California", "SOCAL", 927.875f, 62.5f, 7, 5,
     "MeshCore preset"},
    {"Vietnam (Narrow)", "VNN", 920.250f, 62.5f, 8, 5, "MeshCore preset"},
    {"Vietnam (Deprecated)", "VN-OLD", 920.250f, 250.0f, 11, 5,
     "Deprecated MeshCore preset"},
};
static bool profDefined(int i)
{
  // Built-ins: 0..3 originals and 8+ community presets.
  // User slots 4..7 are defined only once named.
  return i < 4 || i >= 8 || kProfiles[i].name[0] != 0;
}
static const int kNumProfiles = sizeof(kProfiles) / sizeof(kProfiles[0]);
static int profIdx[2] = {0, 3}; // current profile per radio (scan engine)
static SideConfig sideCfg[2];
static void rebuildSideCfg()
{
  for (int i = 0; i < 2; i++) {
    const Profile &pr = kProfiles[profIdx[i]];
    sideCfg[i].label = pr.tag;
    sideCfg[i].preset = pr.name;
    sideCfg[i].freqMHz = pr.freqMHz;
    sideCfg[i].bwKhz = pr.bwKhz;
    sideCfg[i].sf = pr.sf;
    sideCfg[i].cr = pr.cr;
  }
}

// ---- Radios ---------------------------------------------------------------
SPIClass radioSPI(VSPI);
LR1121 radio1 = new Module(R1_CS, R1_IRQ, R1_RST, R1_BUSY, radioSPI);
LR1121 radio2 = new Module(R2_CS, R2_IRQ, R2_RST, R2_BUSY, radioSPI);

volatile bool flag1 = false;
volatile bool flag2 = false;

#if defined(ESP8266) || defined(ESP32)
ICACHE_RAM_ATTR
#endif
void onRx1(void) { flag1 = true; }
#if defined(ESP8266) || defined(ESP32)
ICACHE_RAM_ATTR
#endif
void onRx2(void) { flag2 = true; }

// ---- Counters -------------------------------------------------------------
struct Counters {
  uint32_t rx = 0;        // packets read
  uint32_t parsed = 0;    // MeshCore framing parsed cleanly
  uint32_t newPkt = 0;    // parsed + first sighting in the seen-table
  uint32_t dup = 0;       // parsed + already in the seen-table
  uint32_t txRepeat = 0;     // same-side repeats transmitted on this side
  uint32_t txBridge = 0;     // bridge copies transmitted on this side
  uint32_t txOrigin = 0;     // packets originated by the station on this side
  uint32_t txBusy = 0;       // jobs dropped: TX queue full
  uint32_t txGuard = 0;      // jobs dropped by the airtime / rate guards
  uint32_t txSuppressed = 0; // queued repeats cancelled by a DUP hearing
  uint32_t txDefer = 0;      // TX deferred: target radio was receiving
  uint32_t parseFail = 0; // bad path_len / empty payload
  uint32_t crcFail = 0;
  uint32_t tooShort = 0;  // < 2 bytes, no header to parse
};
static Counters c1, c2;

static bool listen1 = true; // Stage A default: both radios
static bool listen2 = true;

static uint32_t lastStatsMs = 0;

// ---- MeshCore names ---------------------------------------------------------
static const char *routeName(uint8_t r)
{
  switch (r) {
    case 0: return "T-FLOOD";
    case 1: return "FLOOD";
    case 2: return "DIRECT";
    case 3: return "T-DIRECT";
    default: return "?";
  }
}

static const char *typeName(uint8_t t)
{
  switch (t) {
    case 0x00: return "REQ";
    case 0x01: return "RESP";
    case 0x02: return "TXT_MSG";
    case 0x03: return "ACK";
    case 0x04: return "ADVERT";
    case 0x05: return "GRP_TXT";
    case 0x06: return "GRP_DATA";
    case 0x07: return "ANON_REQ";
    case 0x08: return "PATH";
    case 0x09: return "TRACE";
    case 0x0A: return "MULTIPART";
    case 0x0B: return "CONTROL";
    case 0x0F: return "RAW";
    default: return "UNK";
  }
}

// MeshCore Packet::calculatePacketHash: SHA-256 over the payload
// TYPE byte, then the payload (TRACE also mixes in path_len).
// The dedup key is the first 8 bytes (MAX_HASH_SIZE).
static void packetHash(uint8_t type, uint8_t pathLen, const uint8_t *payload,
                       uint16_t payloadLen, uint8_t out8[8])
{
  uint8_t full[32];
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  mbedtls_sha256_update(&ctx, &type, 1);
  if (type == 0x09) // PAYLOAD_TYPE_TRACE
    mbedtls_sha256_update(&ctx, &pathLen, 1);
  if (payloadLen > 0)
    mbedtls_sha256_update(&ctx, payload, payloadLen);
  mbedtls_sha256_finish(&ctx, full);
  mbedtls_sha256_free(&ctx);
  memcpy(out8, full, 8);
}

// ---- Identity ---------------------------------------------------------------
// None: a scanner never transmits, so it needs no Ed25519
// identity, originates no adverts, and appends no path hashes.

// ---- Settings + WiFi (scanner) ----------------------------------------------
// All runtime settings live in the scanner's own NVS namespace
// "scannermc". WiFi credentials are set via the serial 'w'
// prompt or adopted from the MeshToys escrow — never compiled
// in, never in the repo.
static String wifiSsid, wifiPass;
static String settingsPin = "1234";
static bool wifiUp = false;
static uint32_t lastWifiTryMs = 0;
// Credential trial (0.1.5): wifiSsid/wifiPass hold unproven creds
// while improvProvisioning; wifiOld* is the restore point (RAM
// only). Nothing persists until improvService() sees a connect.
static bool improvProvisioning = false; // trial running (Improv/'w')
static bool trialImprov = false;        // trial came from Improv RPC
static String wifiOldSsid, wifiOldPass;
static bool timeValid = false;

// Scanner settings: per-radio profile masks (bit i = kProfiles[i]),
// dwell seconds per profile stop, hold seconds on traffic, and the
// max continuous hold before scanning resumes anyway.
static uint32_t scanMask[2] = {0x9, 0x7}; // R1 Canada+PF; R2 Canada+NEO+SCARCS
static int dwellSec = 8;
static int holdSec = 180;
static int maxHoldSec = 600;

static int firstChecked(int r)
{
  for (int i = 0; i < kNumProfiles; i++)
    if (scanMask[r] & (1u << i))
      return i;
  return 0;
}

static void saveSettings()
{
  Preferences prefs;
  prefs.begin("scannermc", false);
  // During a trial, other settings saves must not leak the
  // unproven creds into NVS: write the restore point instead.
  prefs.putString("ssid", improvProvisioning ? wifiOldSsid : wifiSsid);
  prefs.putString("pass", improvProvisioning ? wifiOldPass : wifiPass);
  prefs.putString("setpin", settingsPin);
  prefs.putUInt("mask1w", scanMask[0]);
  prefs.putUInt("mask2w", scanMask[1]);
  prefs.putInt("dwell", dwellSec);
  prefs.putInt("hold", holdSec);
  prefs.putInt("maxhold", maxHoldSec);
  for (int s = 0; s < 4; s++) {
    const Profile &pr = kProfiles[4 + s];
    prefs.putString(("cu" + String(s) + "n").c_str(), String(customName[s]));
    prefs.putFloat(("cu" + String(s) + "f").c_str(), pr.freqMHz);
    prefs.putFloat(("cu" + String(s) + "b").c_str(), pr.bwKhz);
    prefs.putUChar(("cu" + String(s) + "s").c_str(), pr.sf);
    prefs.putUChar(("cu" + String(s) + "c").c_str(), pr.cr);
  }
  prefs.end();
}

static void loadSettings()
{
  Preferences prefs;
  prefs.begin("scannermc", true);
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  settingsPin = prefs.getString("setpin", "1234");
  // Wide masks live under new keys (the old mask1/mask2 are
  // uchar-typed in NVS); fall back to them so existing users
  // keep their checked profiles across the upgrade.
  scanMask[0] = prefs.isKey("mask1w") ? prefs.getUInt("mask1w", 0x9)
                                      : prefs.getUChar("mask1", 0x9);
  scanMask[1] = prefs.isKey("mask2w") ? prefs.getUInt("mask2w", 0x7)
                                      : prefs.getUChar("mask2", 0x7);
  dwellSec = prefs.getInt("dwell", 8);
  holdSec = prefs.getInt("hold", 180);
  maxHoldSec = prefs.getInt("maxhold", 600);
  for (int s = 0; s < 4; s++) {
    String nm = prefs.getString(("cu" + String(s) + "n").c_str(), "");
    nm.trim();
    if (nm.length() > 15)
      nm = nm.substring(0, 15);
    nm.toCharArray(customName[s], sizeof(customName[s]));
    Profile &pr = kProfiles[4 + s];
    pr.name = customName[s];
    pr.tag = customTag[s];
    pr.freqMHz = prefs.getFloat(("cu" + String(s) + "f").c_str(), 0);
    pr.bwKhz = prefs.getFloat(("cu" + String(s) + "b").c_str(), 0);
    pr.sf = prefs.getUChar(("cu" + String(s) + "s").c_str(), 0);
    pr.cr = prefs.getUChar(("cu" + String(s) + "c").c_str(), 0);
    bool bwOk = false;
    const float bws[] = {7.8f, 10.4f, 15.6f, 20.8f, 31.25f,
                         41.7f, 62.5f, 125.0f, 250.0f, 500.0f};
    for (float b : bws)
      if (fabsf(pr.bwKhz - b) < 0.01f)
        bwOk = true;
    if (customName[s][0] == 0 || pr.freqMHz < 800 || pr.freqMHz > 1000 ||
        !bwOk || pr.sf < 5 || pr.sf > 12 || pr.cr < 5 || pr.cr > 8)
      customName[s][0] = 0; // blank or invalid: the slot stays empty
  }
  prefs.end();
  for (int r = 0; r < 2; r++) {
    scanMask[r] &= (kNumProfiles >= 32) ? 0xFFFFFFFFu
                                        : ((1u << kNumProfiles) - 1u);
    for (int i = 0; i < kNumProfiles; i++)
      if (!profDefined(i))
        scanMask[r] &= ~(1u << i);
    if (!scanMask[r])
      scanMask[r] = 0x9;
  }
  if (dwellSec < 3 || dwellSec > 30)
    dwellSec = 8;
  if (holdSec < 30 || holdSec > 900)
    holdSec = 180;
  if (maxHoldSec < holdSec || maxHoldSec > 1800)
    maxHoldSec = 600;
  profIdx[0] = firstChecked(0);
  profIdx[1] = firstChecked(1);
  rebuildSideCfg();
}

// ---- WiFi credential escrow (MeshToys SPEC 6.7) ---------------------------
// The shared NVS namespace "meshtoy" (keys wssid/wpass) lets any
// MeshToys firmware on this board adopt WiFi credentials set by any
// other. This station mirrors its own creds there once connected
// (once per boot) and adopts from it on boot when it has none.
static bool escrowPresent()
{
  Preferences p;
  if (!p.begin("meshtoy", true)) return false;
  bool has = p.getString("wssid", "").length() > 0;
  p.end();
  return has;
}

static void escrowWrite(const String &ssid, const String &pass)
{
  Preferences p;
  if (!p.begin("meshtoy", false)) return;
  p.putString("wssid", ssid);
  p.putString("wpass", pass);
  p.end();
}

static void escrowMirrorOnce()
{
  static bool done = false;
  if (done) return;
  done = true;
  if (wifiSsid.length() == 0) return;
  Preferences p;
  if (!p.begin("meshtoy", false)) return;
  String curS = p.getString("wssid", "");
  String curP = p.getString("wpass", "");
  if (curS != wifiSsid || curP != wifiPass) {
    p.putString("wssid", wifiSsid);
    p.putString("wpass", wifiPass);
    Serial.println(F("MeshCore Scanner: mirrored WiFi credentials into the "
                     "meshtoy escrow"));
  }
  p.end();
}

// Boot adoption: own "multipassmc" creds empty -> try the escrow, then
// the Meshtastic station's namespace ("multipass" wssid/wpass). Adopted
// creds are saved via saveSettings(), so this runs once.
static void adoptWifiCreds()
{
  if (wifiSsid.length() > 0) return;
  String s, p;
  {
    Preferences q;
    if (q.begin("meshtoy", true)) {
      s = q.getString("wssid", "");
      p = q.getString("wpass", "");
      q.end();
    }
  }
  if (!s.length()) {
    Preferences q;
    if (q.begin("multipassmc", true)) {
      s = q.getString("ssid", "");
      p = q.getString("pass", "");
      q.end();
    }
  }
  if (!s.length()) {
    Preferences q;
    if (q.begin("multipass", true)) {
      s = q.getString("wssid", "");
      p = q.getString("wpass", "");
      q.end();
    }
  }
  if (!s.length()) return;
  wifiSsid = s;
  wifiPass = p;
  saveSettings();
  Serial.println(F("MeshCore Scanner: adopted WiFi credentials from the "
                   "MeshToys escrow"));
}

// ---- Radio / counter accessors ----------------------------------------------
static LR1121 &radioFor(int side) { return side == 1 ? radio1 : radio2; }
static Counters &countersFor(int side) { return side == 1 ? c1 : c2; }

// ---- Seen-table (SPEC.md §3) ----------------------------------------------
// Ring buffer of the last 256 packet hashes (the 8-byte MeshCore
// dedup key). An entry counts as seen for 5 minutes. ONE table for
// both radios: a packet bridged between profiles keeps its hash,
// so the same table will suppress loops in Stage D.
struct SeenEntry {
  uint8_t hash[8];
  uint32_t seenMs = 0;
  bool used = false;
};
static SeenEntry seenTable[256];
static uint8_t seenHead = 0;    // next insert slot (wraps at 256)
static uint32_t seenStored = 0; // entries currently held, max 256
static const uint32_t kSeenExpiryMs = 5UL * 60UL * 1000UL;

// Returns true if this hash was already seen within the expiry
// window. Otherwise records it as seen now and returns false.
static bool seenCheckAndInsert(const uint8_t hash[8])
{
  uint32_t now = millis();
  for (int i = 0; i < 256; i++) {
    if (seenTable[i].used && memcmp(seenTable[i].hash, hash, 8) == 0 &&
        (uint32_t)(now - seenTable[i].seenMs) < kSeenExpiryMs)
      return true;
  }
  memcpy(seenTable[seenHead].hash, hash, 8);
  seenTable[seenHead].seenMs = now;
  seenTable[seenHead].used = true;
  seenHead++; // uint8_t wraps 255 -> 0 on its own
  if (seenStored < 256)
    seenStored++;
  return false;
}

static void seenClear()
{
  for (int i = 0; i < 256; i++)
    seenTable[i].used = false;
  seenHead = 0;
  seenStored = 0;
}

// ---- Status LED -------------------------------------------------------------
// Blink language (Chad, 2026-12-02, carried from the Meshtastic
// station): blink COUNT = radio (R1 x1, R2 x2), colour = direction
// (green RX, red TX). Stage B never transmits; red is wired in for
// Stage C. One white blink at boot = LED alive. Non-blocking queue
// + state machine, so blinking never stalls packet handling.
static Adafruit_NeoPixel led(1, LED_PIN, NEO_GRB + NEO_KHZ800);

struct LedEvent {
  uint32_t color;
  uint8_t blinks;
};
static LedEvent ledQueue[4];
static uint8_t ledQHead = 0;
static uint8_t ledQTail = 0;
static bool ledActive = false;
static bool ledPhaseOn = false;
static uint8_t ledBlinksLeft = 0;
static uint32_t ledEventColor = 0;
static uint32_t ledNextMs = 0;
static const uint32_t kLedOnMs = 120;
static const uint32_t kLedOffMs = 120;

static void ledQueueEvent(uint32_t color, uint8_t blinks)
{
  uint8_t next = (ledQTail + 1) % 4;
  if (next == ledQHead)
    return; // queue full — a status blink is not worth blocking for
  ledQueue[ledQTail].color = color;
  ledQueue[ledQTail].blinks = blinks;
  ledQTail = next;
}

static void ledEvent(int sideNum, bool isTx)
{
  uint32_t color = isTx ? led.Color(255, 0, 0) : led.Color(0, 255, 0);
  ledQueueEvent(color, (uint8_t)sideNum);
}

static void ledService()
{
  uint32_t now = millis();
  if (!ledActive) {
    if (ledQHead == ledQTail)
      return;
    ledEventColor = ledQueue[ledQHead].color;
    ledBlinksLeft = ledQueue[ledQHead].blinks;
    ledQHead = (ledQHead + 1) % 4;
    ledActive = true;
    ledPhaseOn = true;
    led.setPixelColor(0, ledEventColor);
    led.show();
    ledNextMs = now + kLedOnMs;
    return;
  }
  if ((int32_t)(now - ledNextMs) < 0)
    return;
  if (ledPhaseOn) {
    led.clear();
    led.show();
    ledPhaseOn = false;
    ledBlinksLeft--;
    if (ledBlinksLeft == 0)
      ledActive = false;
    else
      ledNextMs = now + kLedOffMs;
  } else {
    led.setPixelColor(0, ledEventColor);
    led.show();
    ledPhaseOn = true;
    ledNextMs = now + kLedOnMs;
  }
}

static void printHexByte(uint8_t b)
{
  if (b < 0x10)
    Serial.print('0');
  Serial.print(b, HEX);
}

// ---- Stats / help -----------------------------------------------------------
static void printStats()
{
  Serial.println(F("--- counters ---"));
  for (int r = 0; r < 2; r++) {
    const Counters &c = r == 0 ? c1 : c2;
    Serial.print(r == 0 ? F("R1 ") : F("R2 "));
    Serial.print(sideCfg[r].preset);
    Serial.print(F(": rx="));
    Serial.print(c.rx);
    Serial.print(F(" parsed="));
    Serial.print(c.parsed);
    Serial.print(F(" new="));
    Serial.print(c.newPkt);
    Serial.print(F(" dup="));
    Serial.print(c.dup);
    Serial.print(F(" parseFail="));
    Serial.print(c.parseFail);
    Serial.print(F(" crcFail="));
    Serial.println(c.crcFail);
  }
  Serial.print(F("seen-table: "));
  Serial.print(seenStored);
  Serial.println(F("/256"));
}

// ---- WiFi + web server lifecycle -------------------------------------------
static WebServer webServer(80);
static bool webStarted = false;
static void startWeb(); // defined with the web handlers below

static void wifiStartAttempt()
{
  if (wifiSsid.length() == 0)
    return;
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("meshtoy");
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  lastWifiTryMs = millis();
}

static void wifiService()
{
  if (wifiSsid.length() == 0)
    return;
  if (WiFi.status() == WL_CONNECTED) {
    if (!wifiUp) {
      wifiUp = true;
      Serial.print(F("WiFi connected: "));
      Serial.print(WiFi.localIP());
      Serial.print(F("  (http://multipassmc.local)"));
      Serial.println();
      configTime(0, 0, "pool.ntp.org", "time.nist.gov");
      setenv("TZ", "CST6CDT,M3.2.0/2,M11.1.0/2", 1);
      tzset();
      MDNS.begin("meshtoy");
      if (!webStarted) {
        startWeb();
        webStarted = true;
      }
      if (!improvProvisioning) // never mirror unproven trial creds
        escrowMirrorOnce();
    }
    if (!timeValid && time(nullptr) > 1700000000) {
      timeValid = true;
      setenv("TZ", "CST6CDT,M3.2.0/2,M11.1.0/2", 1);
      tzset();
      Serial.println(F("NTP time synced"));
    }
  } else {
    if (wifiUp) {
      wifiUp = false;
      timeValid = false;
      Serial.println(F("WiFi lost - retrying"));
    }
    if (millis() - lastWifiTryMs > 20000)
      wifiStartAttempt();
  }
  if (webStarted)
    webServer.handleClient();
}

// ---- WiFi scan (shared: 'w' pick list + Improv scan RPC) ---------------
// Blocking scan (~seconds; LoRa RX flags wait), deduped by SSID
// keeping the strongest AP, strongest first, capped at 15.
// Hidden (empty-SSID) networks are skipped — pick them by typing
// the SSID manually in the 'w' prompt.
struct ScanNet {
  char ssid[33];
  int16_t rssi;
  bool auth; // true = secured (anything but open)
};
static ScanNet scanNets[15];
static uint8_t scanNetCount = 0;

static void wifiScanCollect()
{
  scanNetCount = 0;
  WiFi.mode(WIFI_STA);
  int n = WiFi.scanNetworks(false, false);
  if (n <= 0) {
    if (n == 0)
      WiFi.scanDelete();
    return;
  }
  for (int i = 0; i < n; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0)
      continue;
    if (ssid.length() > 32)
      ssid = ssid.substring(0, 32);
    int16_t rssi = (int16_t)WiFi.RSSI(i);
    bool auth = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
    int slot = -1;
    for (int j = 0; j < scanNetCount; j++)
      if (ssid == scanNets[j].ssid) {
        slot = j;
        break;
      }
    if (slot >= 0) {
      if (rssi > scanNets[slot].rssi) {
        scanNets[slot].rssi = rssi;
        scanNets[slot].auth = auth;
      }
      continue;
    }
    if (scanNetCount < 15) {
      slot = scanNetCount++;
    } else {
      slot = 0; // weakest entry; replace only if this AP is stronger
      for (int j = 1; j < scanNetCount; j++)
        if (scanNets[j].rssi < scanNets[slot].rssi)
          slot = j;
      if (rssi <= scanNets[slot].rssi)
        continue;
    }
    ssid.toCharArray(scanNets[slot].ssid, sizeof(scanNets[slot].ssid));
    scanNets[slot].rssi = rssi;
    scanNets[slot].auth = auth;
  }
  WiFi.scanDelete();
  for (int i = 0; i + 1 < scanNetCount; i++)
    for (int j = i + 1; j < scanNetCount; j++)
      if (scanNets[j].rssi > scanNets[i].rssi) {
        ScanNet t = scanNets[i];
        scanNets[i] = scanNets[j];
        scanNets[j] = t;
      }
}

// ---- Improv Wi-Fi serial provisioning state ------------------------------
// Hand-rolled per https://www.improv-wifi.com/serial/ (no library).
// Parser + RPC handlers are below printHelp(); these flags are up
// here because the 'w' prompt and setup() touch them too.
static uint32_t improvProvStartMs = 0;
static bool improvBootPending = false;
static uint32_t improvBootDeadlineMs = 0;

// ---- Serial line prompt (WiFi 'w': scan-and-pick) -----------------------
// 'w' scans and lists networks; enter a number to pick, type an
// SSID manually (hidden networks, or when the scan found none),
// or empty to cancel. Line steps do not echo; the password step
// echoes '*'. Lines end on CR or LF (miniterm CRLF: the paired
// second char is swallowed, CR is never required).
static uint8_t wifiPrompt = 0; // 1 = pick/SSID, 2 = password
static String promptLine;
static String npSsid;
static char promptSwallow = 0; // paired terminator char to ignore

// Start trying new creds (RAM only). A retry mid-trial keeps the
// true restore point. Caller sends Improv state 0x03 first if needed.
static void wifiTrialStart(const String &ssid, const String &pass,
                           bool fromImprov)
{
  if (!improvProvisioning) {
    wifiOldSsid = wifiSsid;
    wifiOldPass = wifiPass;
  }
  wifiSsid = ssid;
  wifiPass = pass;
  improvProvisioning = true;
  improvBootPending = false; // trial verdict announces the state
  trialImprov = fromImprov;
  improvProvStartMs = millis();
  WiFi.disconnect();
  wifiUp = false;
  lastWifiTryMs = millis() - 21000; // wifiService connects at once
}

static void wifiPromptStart()
{
  if (improvProvisioning) {
    Serial.println(F("Wi-Fi setup in progress - try 'w' again shortly"));
    return;
  }
  Serial.println(F("\nScanning for WiFi networks..."));
  wifiScanCollect();
  wifiPrompt = 1;
  promptLine = "";
  promptSwallow = 0;
  if (scanNetCount == 0) {
    Serial.println(F("No networks found."));
    Serial.print(F("SSID (empty to cancel): "));
    return;
  }
  for (int i = 0; i < scanNetCount; i++) {
    Serial.print(F(" "));
    if (i + 1 < 10)
      Serial.print(' ');
    Serial.print(i + 1);
    Serial.print(F(") "));
    Serial.print(scanNets[i].ssid);
    Serial.print(F("  "));
    Serial.print(scanNets[i].rssi);
    Serial.print(F(" dBm  "));
    Serial.println(scanNets[i].auth ? F("secured") : F("open"));
  }
  Serial.print(F("Enter number, type an SSID, or empty to cancel: "));
}
// returns true when the char completed a line
static bool promptLineChar(char ch, bool star)
{
  if (promptSwallow) {
    char sw = promptSwallow;
    promptSwallow = 0;
    if (ch == sw)
      return false; // second half of a CRLF / LFCR pair
  }
  if (ch == '\r' || ch == '\n') {
    promptSwallow = (ch == '\r') ? '\n' : '\r';
    Serial.println();
    return true;
  }
  if (ch == 0x08 || ch == 0x7f) {
    if (promptLine.length())
      promptLine.remove(promptLine.length() - 1);
    return false;
  }
  if (promptLine.length() < 64) // SSID max 32, WPA passphrase max 63
    promptLine += ch;
  if (star)
    Serial.print('*');
  return false;
}

static void wifiPromptChar(char ch)
{
  bool star = (wifiPrompt == 2);
  if (!promptLineChar(ch, star))
    return;
  if (wifiPrompt == 1) {
    String line = promptLine;
    promptLine = "";
    if (line.length() == 0) {
      wifiPrompt = 0;
      promptSwallow = 0;
      Serial.println(F("WiFi setup cancelled."));
      if (wifiSsid.length() && WiFi.status() != WL_CONNECTED)
        lastWifiTryMs = millis() - 21000; // scan may have stalled a retry
      return;
    }
    bool allDigits = true;
    for (size_t i = 0; i < line.length(); i++)
      if (line[i] < '0' || line[i] > '9')
        allDigits = false;
    if (allDigits && scanNetCount > 0) {
      long pick = line.toInt();
      if (pick < 1 || pick > scanNetCount) {
        Serial.print(F("No network #"));
        Serial.print(pick);
        Serial.print(F(" - enter 1-"));
        Serial.print(scanNetCount);
        Serial.print(F(", type an SSID, or empty to cancel: "));
        return; // stay on the pick step
      }
      npSsid = scanNets[pick - 1].ssid;
    } else {
      npSsid = line; // manual SSID (also the 0-networks fallback)
    }
    wifiPrompt = 2;
    Serial.print(F("SSID: "));
    Serial.println(npSsid);
    Serial.print(F("Password: "));
    return;
  }
  String pass = promptLine;
  promptLine = "";
  wifiPrompt = 0;
  promptSwallow = 0;
  Serial.print(F("Trying "));
  Serial.print(npSsid);
  Serial.println(F(" - saved only if it connects"));
  wifiTrialStart(npSsid, pass, false);
}

static void printHelp()
{
  Serial.println(F("commands: 1 = R1 only, 2 = R2 only, b = both, s = stats, "
                   "c = clear seen-table, w = WiFi setup, h = help"));
}

// One non-Improv serial byte: prompt input or a single-char command.
static void serialDispatch(char ch)
{
  if (wifiPrompt) {
    wifiPromptChar(ch);
  } else if (ch == 'w') {
    wifiPromptStart();
  } else if (ch == '1') {
    listen1 = true;
    listen2 = false;
    Serial.println(F("listening: R1 only"));
  } else if (ch == '2') {
    listen1 = false;
    listen2 = true;
    Serial.println(F("listening: R2 only"));
  } else if (ch == 'b') {
    listen1 = true;
    listen2 = true;
    Serial.println(F("listening: both radios"));
  } else if (ch == 's') {
    printStats();
  } else if (ch == 'c') {
    seenClear();
    Serial.println(F("seen-table cleared"));
  } else if (ch == 'h') {
    printHelp();
  }
}

// ---- Improv Wi-Fi serial (https://www.improv-wifi.com/serial/) ----------
// Packet: "IMPROV" + version 0x01 + type + length + data + checksum
// (sum of all preceding bytes & 0xFF). Types: 0x01 current state,
// 0x02 error state, 0x03 RPC command (client->device), 0x04 RPC
// result. The parser scans RX for the header; every non-Improv byte
// reaches serialDispatch() unchanged and in order, so the single-
// char commands and the 'w' prompt keep working on the same wire.
// Credentials are never echoed to the log.
static void improvSendPacket(uint8_t type, const uint8_t *data, uint8_t len)
{
  uint8_t hdr[9] = {'I', 'M', 'P', 'R', 'O', 'V', 0x01, type, len};
  uint8_t sum = 0;
  for (int i = 0; i < 9; i++)
    sum += hdr[i];
  for (int i = 0; i < len; i++)
    sum += data[i];
  Serial.write(hdr, 9);
  if (len)
    Serial.write(data, len);
  Serial.write(&sum, 1);
}
static void improvSendState(uint8_t s) { improvSendPacket(0x01, &s, 1); }
static void improvSendError(uint8_t e) { improvSendPacket(0x02, &e, 1); }
// 0x02 ready, 0x03 provisioning, 0x04 provisioned (0x00 stopped is
// never sent: this device always accepts provisioning).
static uint8_t improvCurrentState()
{
  if (improvProvisioning)
    return 0x03;
  if (WiFi.status() == WL_CONNECTED)
    return 0x04;
  return 0x02;
}
// RPC result data: command, data length, length-prefixed strings.
static void improvSendResult(uint8_t cmd, const char *const *strs,
                             uint8_t count)
{
  static uint8_t buf[192];
  uint8_t pos = 0;
  buf[pos++] = cmd;
  buf[pos++] = 0; // data length, filled in below
  for (int i = 0; i < count; i++) {
    uint8_t l = (uint8_t)strlen(strs[i]);
    if (pos + 1 + l > sizeof(buf))
      return;
    buf[pos++] = l;
    memcpy(buf + pos, strs[i], l);
    pos += l;
  }
  buf[1] = pos - 2;
  improvSendPacket(0x04, buf, pos);
}
static void improvSendUrlResult()
{
  char url[32];
  snprintf(url, sizeof(url), "http://%s/",
           WiFi.localIP().toString().c_str());
  const char *strs[] = {url};
  improvSendResult(0x01, strs, 1);
}

static void improvHandleRpc(uint8_t cmd, const uint8_t *data, uint8_t len)
{
  switch (cmd) {
  case 0x01: { // send Wi-Fi settings: ssid_len, ssid, pass_len, pass
    if (len < 2 || data[0] < 1 || data[0] > 32 ||
        len < 2 + data[0] || data[1 + data[0]] > 63 ||
        len != 2 + data[0] + data[1 + data[0]]) {
      improvSendError(0x01); // invalid RPC
      return;
    }
    String ssid, pass;
    for (int i = 0; i < data[0]; i++)
      ssid += (char)data[1 + i];
    for (int i = 0; i < data[1 + data[0]]; i++)
      pass += (char)data[2 + data[0] + i];
    wifiPrompt = 0; // provisioning supersedes a half-typed 'w' prompt
    promptSwallow = 0;
    improvSendState(0x03); // provisioning, before the connect attempt
    Serial.print(F("Improv: provisioning WiFi, SSID "));
    Serial.println(ssid); // SSID only, never the password
    // Tried first, saved only after a successful connect
    // (improvService decides; failure restores previous creds).
    wifiTrialStart(ssid, pass, true);
    return;
  }
  case 0x02: // request current state
    improvSendState(improvCurrentState());
    if (WiFi.status() == WL_CONNECTED)
      improvSendUrlResult();
    return;
  case 0x03: { // device info; firmware name must match the flasher
               // manifest name exactly
    const char *strs[] = {"MeshCore Scanner (T-LoRa Dual)", FW_REV,
                          "ESP32-PICO-D4", "meshtoy"};
    improvSendResult(0x03, strs, 4);
    return;
  }
  case 0x04: { // scan networks: one result per network, then empty
    wifiScanCollect();
    for (int i = 0; i < scanNetCount; i++) {
      char rssi[8];
      snprintf(rssi, sizeof(rssi), "%d", scanNets[i].rssi);
      const char *strs[] = {scanNets[i].ssid, rssi,
                            scanNets[i].auth ? "YES" : "NO"};
      improvSendResult(0x04, strs, 3);
    }
    improvSendResult(0x04, nullptr, 0);
    return;
  }
  default:
    improvSendError(0x02); // unknown RPC
    return;
  }
}

static void improvHandlePacket(uint8_t type, const uint8_t *data, uint8_t len)
{
  improvBootPending = false; // a client is talking; boot state is moot
  improvSendError(0x00);     // every RPC starts from a clean error state
  if (type != 0x03) {        // clients only ever send RPC commands
    improvSendError(0x02);
    return;
  }
  if (len < 2 || data[1] != len - 2) {
    improvSendError(0x01); // invalid RPC framing
    return;
  }
  improvHandleRpc(data[0], data + 2, len - 2);
}

// Parser: bytes are held only while they could still be an Improv
// header/packet. A mismatch or a >1 s stall replays the held bytes
// to serialDispatch() in order (so an SSID typed at the 'w' prompt
// survives even if it starts with "IM..."), and the mismatching
// byte is reprocessed fresh.
static uint8_t improvBuf[265]; // 9 header + 255 data + 1 checksum
static uint16_t improvLen = 0;
static uint16_t improvExpected = 0; // total packet bytes, once known
static uint32_t improvLastMs = 0;

static void improvFlush()
{
  uint16_t n = improvLen;
  improvLen = 0;
  improvExpected = 0;
  for (uint16_t i = 0; i < n; i++)
    serialDispatch((char)improvBuf[i]);
}

static void improvFeed(uint8_t b)
{
  if (improvLen == 0) {
    if (b == 'I') {
      improvBuf[0] = b;
      improvLen = 1;
      improvLastMs = millis();
    } else {
      serialDispatch((char)b);
    }
    return;
  }
  improvLastMs = millis();
  if (improvLen < 6) {
    if (b == (uint8_t)"IMPROV"[improvLen]) {
      improvBuf[improvLen++] = b;
    } else {
      improvFlush();
      improvFeed(b); // reprocess fresh (may itself start a header)
    }
    return;
  }
  improvBuf[improvLen++] = b;
  if (improvLen == 7 && improvBuf[6] != 0x01) {
    // "IMPROV" but not version 1: typed text, not a packet. Replay
    // the header, then reprocess the version byte fresh.
    uint8_t v = improvBuf[6];
    improvLen = 6;
    improvFlush();
    improvFeed(v);
    return;
  }
  if (improvLen == 9)
    improvExpected = 9 + improvBuf[8] + 1;
  if (improvExpected && improvLen >= improvExpected) {
    uint8_t sum = 0;
    for (uint16_t i = 0; i + 1 < improvExpected; i++)
      sum += improvBuf[i];
    uint8_t type = improvBuf[7];
    uint8_t dlen = improvBuf[8];
    bool ok = sum == improvBuf[improvExpected - 1];
    improvLen = 0;
    improvExpected = 0;
    if (ok)
      improvHandlePacket(type, improvBuf + 9, dlen);
    else
      improvSendError(0x01); // framing sane, checksum wrong
  }
}

// Non-blocking provisioning watch + boot state + parser stall flush.
// Provisioning is bounded: success needs the new SSID connected
// (after a grace period so a not-yet-dropped old connection cannot
// fake it); failure at 25 s, or sooner on a definitive auth/no-SSID
// status. Creds are saved (NVS + escrow) only on success; on
// failure the previous creds are restored and reconnected, with
// NVS and the escrow untouched. 'w' trials share this verdict;
// only Improv-sourced trials send Improv error/state packets.
static void improvService()
{
  if (improvLen && millis() - improvLastMs > 1000)
    improvFlush();
  if (improvBootPending) {
    if (WiFi.status() == WL_CONNECTED) {
      improvBootPending = false;
      improvSendState(0x04);
    } else if ((int32_t)(millis() - improvBootDeadlineMs) >= 0) {
      improvBootPending = false;
      improvSendState(improvCurrentState());
    }
  }
  if (improvProvisioning) {
    uint32_t elapsed = millis() - improvProvStartMs;
    wl_status_t st = WiFi.status();
    if (elapsed > 1500 && st == WL_CONNECTED && WiFi.SSID() == wifiSsid) {
      improvProvisioning = false; // proven: now it may persist
      wifiOldSsid = "";
      wifiOldPass = "";
      saveSettings();
      escrowWrite(wifiSsid, wifiPass);
      if (trialImprov) {
        improvSendState(0x04); // provisioned
        improvSendUrlResult();
      }
      Serial.print(F("Wi-Fi saved: "));
      Serial.println(wifiSsid);
    } else if (elapsed > 25000 ||
               (elapsed > 10000 &&
                (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL))) {
      improvProvisioning = false;
      wifiSsid = wifiOldSsid; // restore; NVS + escrow were untouched
      wifiPass = wifiOldPass;
      wifiOldSsid = "";
      wifiOldPass = "";
      WiFi.disconnect();
      wifiUp = false;
      if (wifiSsid.length())
        lastWifiTryMs = millis() - 21000; // back on previous network
      if (trialImprov) {
        improvSendError(0x03); // unable to connect
        improvSendState(0x02); // ready to retry
      }
      Serial.println(F("Wi-Fi connect failed - previous credentials "
                       "restored, nothing saved"));
    }
  }
}

// FEM switch: RX only in this stage. TX lines stay LOW throughout.
static void femRx1() { digitalWrite(SW1_TX, LOW); digitalWrite(SW1_RX, HIGH); }
static void femTx1() { digitalWrite(SW1_RX, LOW); digitalWrite(SW1_TX, HIGH); }
static void femTx2() { digitalWrite(SW2_TX, HIGH); /* GPIO 9 untouched */ }
static void femRx2Wrap() { digitalWrite(SW2_TX, LOW); }
static void femRx2() { digitalWrite(SW2_TX, LOW); /* GPIO 9 untouched */ }

static bool beginRadio(LR1121 &radio, const SideConfig &cfg, const char *name)
{
  radio.tcxoVoltage = 1.6f;
  Serial.print(name);
  Serial.print(F(" init ... "));
  ConfigLoRa_t config;
  config.frequency = cfg.freqMHz;
  config.bandwidth = cfg.bwKhz;
  config.spreadingFactor = cfg.sf;
  config.codingRate = cfg.cr;
  config.syncWord = 0x12; // MeshCore: LR1121 private sync word
  config.power = 22;      // HP PA state for later stages; RX-only here
  config.preambleLength = 32; // MeshCore preambleLengthForSF(SF7) = 32
  int state = radio.begin(config);
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("begin FAILED, code "));
    Serial.println(state);
    return false;
  }
  state = radio.setRegulatorLDO();
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("setRegulatorLDO FAILED, code "));
    Serial.println(state);
    return false;
  }
  state = radio.setOutputPower(22, true); // force high-power PA
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(F("setOutputPower FAILED, code "));
    Serial.println(state);
    return false;
  }
  Serial.println(F("ok"));
  return true;
}

static void startRx(LR1121 &radio, void (*femRx)(), const char *name)
{
  femRx();
  int state = radio.startReceive();
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(name);
    Serial.print(F(" startReceive FAILED, code "));
    Serial.println(state);
  }
}

static void scanOnPacket(int r, bool isDup, float rssi, float snr);
static void scanApplySettings();
static void decodeAndLog(const char *side, int sideNum, uint8_t type,
                         const uint8_t *payload, size_t payloadLen,
                         float rssi, float snr);
static void utilAddRx(int side, uint32_t airMs);

// Handle one flagged reception. May queue a Radio 1 repeat.
static void handleRx(LR1121 &radio, const SideConfig &cfg, Counters &cnt,
                     const char *side)
{
  uint8_t buf[256];
  size_t len = radio.getPacketLength();
  if (len == 0) {
    // Spurious trigger with an empty buffer — seen right after our
    // own transmissions in the Meshtastic build. Never a real
    // packet: re-arm and return without touching the counters.
    radio.startReceive();
    return;
  }
  if (len > sizeof(buf))
    len = sizeof(buf);
  int state = radio.readData(buf, len);
  float rssi = radio.getRSSI();
  float snr = radio.getSNR();
  if (state == RADIOLIB_ERR_CRC_MISMATCH) {
    cnt.crcFail++;
    Serial.print(side);
    Serial.println(F(" CRC mismatch (packet heard, CRC failed)"));
    return;
  }
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(side);
    Serial.print(F(" readData FAILED, code "));
    Serial.println(state);
    return;
  }
  cnt.rx++;
  if (len < 2) {
    cnt.tooShort++;
    Serial.print(side);
    Serial.print(F(" too short: "));
    Serial.print(len);
    Serial.println(F(" bytes"));
    return;
  }

  // Parse per Packet::readFrom.
  uint8_t header = buf[0];
  uint8_t route = header & 0x03;
  uint8_t type = (header >> 2) & 0x0F;
  uint8_t ver = (header >> 6) & 0x03;
  size_t i = 1;
  uint16_t tc0 = 0, tc1 = 0;
  bool hasTc = (route == 0 || route == 3);
  if (hasTc) {
    if (len < 6) {
      cnt.parseFail++;
      Serial.print(side);
      Serial.println(F(" parse FAIL: transport route but < 6 bytes"));
      return;
    }
    tc0 = (uint16_t)buf[1] | ((uint16_t)buf[2] << 8);
    tc1 = (uint16_t)buf[3] | ((uint16_t)buf[4] << 8);
    i = 5;
  }
  uint8_t pathLenByte = buf[i++];
  uint8_t hashSize = (pathLenByte >> 6) + 1;
  uint8_t hopCount = pathLenByte & 63;
  bool pathOk = (hashSize != 4) && ((uint16_t)hopCount * hashSize <= 64) &&
                (i + (size_t)hopCount * hashSize < len);
  if (!pathOk) {
    cnt.parseFail++;
    Serial.print(side);
    Serial.print(F(" parse FAIL: path_len=0x"));
    printHexByte(pathLenByte);
    Serial.print(F(" len="));
    Serial.println(len);
    return;
  }
  const uint8_t *path = &buf[i];
  i += (size_t)hopCount * hashSize;
  const uint8_t *payload = &buf[i];
  uint16_t payloadLen = (uint16_t)(len - i);
  cnt.parsed++;

  uint8_t hash8[8];
  packetHash(type, pathLenByte, payload, payloadLen, hash8);
  bool isDup = seenCheckAndInsert(hash8);
  if (isDup)
    cnt.dup++;
  else
    cnt.newPkt++;
  ledEvent(side[1] - '0', false);

  Serial.print(side);
  Serial.print(isDup ? F(" DUP ") : F(" NEW "));
  Serial.print(routeName(route));
  Serial.print(F(" "));
  Serial.print(typeName(type));
  Serial.print(F(" v"));
  Serial.print(ver);
  if (hasTc) {
    Serial.print(F(" tc="));
    if (tc0 < 0x1000) Serial.print('0');
    if (tc0 < 0x100) Serial.print('0');
    if (tc0 < 0x10) Serial.print('0');
    Serial.print(tc0, HEX);
    Serial.print('/');
    if (tc1 < 0x1000) Serial.print('0');
    if (tc1 < 0x100) Serial.print('0');
    if (tc1 < 0x10) Serial.print('0');
    Serial.print(tc1, HEX);
  }
  Serial.print(F(" path["));
  Serial.print(hashSize);
  Serial.print(F("B x "));
  Serial.print(hopCount);
  Serial.print(F("]:"));
  for (uint8_t h = 0; h < hopCount; h++) {
    Serial.print(' ');
    for (uint8_t b = 0; b < hashSize; b++)
      printHexByte(path[(size_t)h * hashSize + b]);
  }
  Serial.print(F(" payload="));
  Serial.print(payloadLen);
  Serial.print(F("B hash="));
  for (uint8_t b = 0; b < 8; b++)
    printHexByte(hash8[b]);

  if (type == 0x04 && payloadLen > 100) {
    // ADVERT: pubkey(32) + timestamp(4) + signature(64) + app data.
    // The node name lives in the app data; print it sanitized.
    Serial.print(F(" adv from "));
    for (uint8_t b = 0; b < 4; b++)
      printHexByte(payload[b]);
    Serial.print(F(".. appdata=\""));
    for (uint16_t k = 100; k < payloadLen; k++) {
      uint8_t ch = payload[k];
      Serial.print((ch >= 0x20 && ch < 0x7F) ? (char)ch : '.');
    }
    Serial.print(F("\""));
  } else if (type == 0x05 && payloadLen >= 3) {
    // GRP_TXT: channel hash byte + 2-byte MAC + ciphertext.
    Serial.print(F(" chanHash=0x"));
    printHexByte(payload[0]);
  }

  Serial.print(F(" rssi="));
  Serial.print(rssi, 1);
  Serial.print(F(" snr="));
  Serial.println(snr, 1);
  utilAddRx(side[1] - '0', radio.getTimeOnAir(len) / 1000);
  if (!isDup)
    decodeAndLog(side, side[1] - '0', type, payload, payloadLen, rssi, snr);

  // Scanner: a NEW packet feeds the current profile's stats
  // and (re)starts the hold; a DUP refreshes the hold only.
  scanOnPacket(side[1] - '0' - 1, isDup, rssi, snr);
}

// ---- Scan engine --------------------------------------------------------------
// Per-profile heard stats (RAM only; a reboot restarts them).
struct ProfStats {
  uint32_t count = 0;  // NEW packets heard on this profile
  uint32_t lastMs = 0; // millis() of the last NEW packet (0 = never)
  float lastRssi = 0;
  float lastSnr = 0;
};
static ProfStats profStats[2][kNumProfiles];
static bool scanHolding[2] = {false, false};
static uint32_t scanDwellDue[2] = {0, 0};
static uint32_t scanHoldUntil[2] = {0, 0};
static uint32_t scanHoldStart[2] = {0, 0};
static bool scanInitDone = false;

static void applyProfile(int r, int p)
{
  profIdx[r] = p;
  rebuildSideCfg();
  LR1121 &radio = radioFor(r + 1);
  const SideConfig &cfg = sideCfg[r];
  radio.setFrequency(cfg.freqMHz);
  radio.setBandwidth(cfg.bwKhz);
  radio.setSpreadingFactor(cfg.sf);
  radio.setCodingRate(cfg.cr);
  if (r == 0)
    femRx1();
  else
    femRx2();
  int state = radio.startReceive();
  if (state != RADIOLIB_ERR_NONE) {
    Serial.print(r == 0 ? F("R1") : F("R2"));
    Serial.print(F(" retune FAILED, code "));
    Serial.println(state);
  }
}

static int nextChecked(int r, int cur)
{
  for (int k = 1; k <= kNumProfiles; k++) {
    int p = (cur + k) % kNumProfiles;
    if (scanMask[r] & (1u << p))
      return p;
  }
  return cur;
}

static void scanAdvance(int r, uint32_t now)
{
  int np = nextChecked(r, profIdx[r]);
  scanHolding[r] = false;
  if (np != profIdx[r])
    applyProfile(r, np);
  scanDwellDue[r] = now + (uint32_t)dwellSec * 1000UL;
}

static void scanOnPacket(int r, bool isDup, float rssi, float snr)
{
  if (r < 0 || r > 1)
    return;
  uint32_t now = millis();
  if (!isDup) {
    ProfStats &st = profStats[r][profIdx[r]];
    st.count++;
    st.lastMs = now;
    st.lastRssi = rssi;
    st.lastSnr = snr;
  }
  // Any valid packet (new, or a repeat of one already seen) means
  // the channel is busy: park here. The max-hold cap keeps a busy
  // channel from pinning the radio forever.
  if (!scanHolding[r]) {
    scanHolding[r] = true;
    scanHoldStart[r] = now;
  }
  scanHoldUntil[r] = now + (uint32_t)holdSec * 1000UL;
}

static void scanService()
{
  uint32_t now = millis();
  if (!scanInitDone) {
    scanInitDone = true;
    for (int r = 0; r < 2; r++)
      scanDwellDue[r] = now + (uint32_t)dwellSec * 1000UL;
    return;
  }
  for (int r = 0; r < 2; r++) {
    if (scanHolding[r]) {
      if ((int32_t)(now - scanHoldUntil[r]) >= 0 ||
          now - scanHoldStart[r] >= (uint32_t)maxHoldSec * 1000UL)
        scanAdvance(r, now);
    } else if ((int32_t)(now - scanDwellDue[r]) >= 0) {
      scanAdvance(r, now);
    }
  }
}

static void scanApplySettings()
{
  uint32_t now = millis();
  for (int r = 0; r < 2; r++) {
    if (!(scanMask[r] & (1u << profIdx[r]))) {
      // Current profile was unchecked: jump to the first checked.
      scanHolding[r] = false;
      applyProfile(r, firstChecked(r));
    }
    scanDwellDue[r] = now + (uint32_t)dwellSec * 1000UL;
    if (scanHolding[r])
      scanHoldUntil[r] = now + (uint32_t)holdSec * 1000UL;
  }
}

// ---- Terminal log ring (Stage E) --------------------------------------------
static String logLines[36];
static uint8_t logHead = 0;
static bool logWrapped = false;

static String clockStamp()
{
  if (!timeValid)
    return String("--:--:--");
  time_t now = time(nullptr);
  struct tm tmv;
  localtime_r(&now, &tmv);
  char buf[16];
  snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min,
           tmv.tm_sec);
  return String(buf);
}

static void logPush(const String &line)
{
  logLines[logHead] = clockStamp() + " " + line;
  logHead = (logHead + 1) % 36;
  if (logHead == 0)
    logWrapped = true;
}

// ---- Public channel crypto (MeshCore Utils, ported) --------------------------
// PUBLIC_GROUP_PSK from MeshCore's companion example — the
// published public-channel key, not a secret.
static uint8_t publicSecret[32];
static bool publicSecretReady = false;

static int b64Val(char c)
{
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static void publicSecretInit()
{
  if (publicSecretReady)
    return;
  const char *b64 = "izOH6cXN6mrJ5e26oRXNcg==";
  memset(publicSecret, 0, sizeof(publicSecret));
  int out = 0;
  uint32_t acc = 0;
  int nbits = 0;
  for (const char *c = b64; *c && out < 32; c++) {
    int v = b64Val(*c);
    if (v < 0)
      break;
    acc = (acc << 6) | (uint32_t)v;
    nbits += 6;
    if (nbits >= 8) {
      nbits -= 8;
      publicSecret[out++] = (uint8_t)(acc >> nbits);
    }
  }
  publicSecretReady = true;
}

static uint8_t publicChanHash()
{
  publicSecretInit();
  uint8_t digest[32];
  mbedtls_sha256(publicSecret, 16, digest, 0);
  return digest[0];
}

// AES-128-ECB (zero-padded) + truncated HMAC-SHA256, exactly
// as MeshCore's Utils::encryptThenMAC / MACThenDecrypt.
static int groupEncrypt(const uint8_t *secret, uint8_t *dest,
                        const uint8_t *src, int srcLen)
{
  AES128 aes;
  aes.setKey(secret, 16);
  int encLen = 0;
  const uint8_t *sp = src;
  uint8_t *dp = dest + 2;
  int remaining = srcLen;
  while (remaining >= 16) {
    aes.encryptBlock(dp, sp);
    dp += 16;
    sp += 16;
    remaining -= 16;
    encLen += 16;
  }
  if (remaining > 0) {
    uint8_t tmp[16] = {0};
    memcpy(tmp, sp, remaining);
    aes.encryptBlock(dp, tmp);
    encLen += 16;
  }
  SHA256 sha;
  uint8_t hmac[32];
  sha.resetHMAC(secret, 32);
  sha.update(dest + 2, encLen);
  sha.finalizeHMAC(secret, 32, hmac, 32);
  dest[0] = hmac[0];
  dest[1] = hmac[1];
  return 2 + encLen;
}

static int groupDecrypt(const uint8_t *secret, uint8_t *dest,
                        const uint8_t *src, int srcLen)
{
  if (srcLen <= 2)
    return 0;
  int encLen = srcLen - 2;
  if (encLen % 16 != 0)
    return 0;
  SHA256 sha;
  uint8_t hmac[32];
  sha.resetHMAC(secret, 32);
  sha.update(src + 2, encLen);
  sha.finalizeHMAC(secret, 32, hmac, 32);
  if (hmac[0] != src[0] || hmac[1] != src[1])
    return 0;
  AES128 aes;
  aes.setKey(secret, 16);
  for (int off = 0; off < encLen; off += 16)
    aes.decryptBlock(dest + off, src + 2 + off);
  return encLen;
}

// ---- Noise floor sampling + history ------------------------------------------
static float noiseFloor[2] = {0.0f, 0.0f};
static int8_t nfHist[2][1440];
static int nfHead = 0;
static uint32_t lastNoiseSampleMs = 0, lastNoisePushMs = 0;
static bool noiseInit = false;

static void noiseService()
{
  uint32_t now = millis();
  if (!noiseInit) {
    for (int r = 0; r < 2; r++)
      for (int i = 0; i < 1440; i++)
        nfHist[r][i] = -128;
    noiseInit = true;
  }
  if (now - lastNoiseSampleMs >= 10000) {
    lastNoiseSampleMs = now;
    float v1 = radio1.getRSSI(false, true);
    float v2 = radio2.getRSSI(false, true);
    noiseFloor[0] = noiseFloor[0] == 0.0f ? v1 : noiseFloor[0] * 0.7f + v1 * 0.3f;
    noiseFloor[1] = noiseFloor[1] == 0.0f ? v2 : noiseFloor[1] * 0.7f + v2 * 0.3f;
  }
  if (now - lastNoisePushMs >= 60000) {
    lastNoisePushMs = now;
    for (int r = 0; r < 2; r++)
      nfHist[r][nfHead] = noiseFloor[r] == 0.0f ? (int8_t)-128 : (int8_t)lroundf(noiseFloor[r]);
    nfHead = (nfHead + 1) % 1440;
  }
}

// RX airtime ring for the utilisation estimate.
struct RxAirEntry {
  uint32_t atMs = 0;
  uint16_t airMs = 0;
  uint8_t side = 0;
};
static RxAirEntry rxAirLog[24];
static uint8_t rxAirHead = 0;
static void utilAddRx(int side, uint32_t airMs)
{
  rxAirLog[rxAirHead].atMs = millis();
  rxAirLog[rxAirHead].airMs = (uint16_t)airMs;
  rxAirLog[rxAirHead].side = (uint8_t)side;
  rxAirHead = (rxAirHead + 1) % 24;
}
static float utilPercent(int side, uint32_t now)
{
  uint32_t sum = 0; // RX only: this firmware never transmits
  for (int i = 0; i < 24; i++)
    if (rxAirLog[i].side == side && (uint32_t)(now - rxAirLog[i].atMs) < 60000)
      sum += rxAirLog[i].airMs;
  float pct = (float)sum / 600.0f;
  return pct > 100.0f ? 100.0f : pct;
}

// ---- Terminal decode -----------------------------------------------------------
// Latest decoded event, consumed by the MQTT block.
static String lastEventText;
static uint32_t lastEventMs = 0;
static String lastPkt[2];

static String hexPrefix(const uint8_t *b, int n)
{
  String out;
  for (int i = 0; i < n; i++) {
    char tmp[4];
    snprintf(tmp, sizeof(tmp), "%02X", b[i]);
    out += tmp;
  }
  return out;
}

static void decodeAndLog(const char *side, int sideNum, uint8_t type,
                         const uint8_t *payload, size_t payloadLen,
                         float rssi, float snr)
{
  String line = side;
  line += ' ';
  if (type == 4 && payloadLen >= 100) { // ADVERT
    const uint8_t *app = payload + 100;
    size_t appLen = payloadLen - 100;
    uint8_t flags = appLen ? app[0] : 0;
    size_t off = 1;
    if (flags & 0x10) off += 8;
    if (flags & 0x20) off += 2;
    if (flags & 0x40) off += 2;
    String name;
    if ((flags & 0x80) && off < appLen) {
      for (size_t i = off; i < appLen && app[i] != 0; i++) {
        char c = (char)app[i];
        name += (c >= 32 && c < 127) ? c : '.';
      }
    }
    static const char *kAdvTypes[] = {"node", "chat", "repeater", "room", "sensor"};
    int t = flags & 0x0F;
    line += "ADV ";
    line += hexPrefix(payload, 4);
    line += " '";
    line += name.length() ? name : String("?");
    line += "' (";
    line += (t <= 4) ? kAdvTypes[t] : "node";
    line += ")";
    lastPkt[sideNum - 1] = "ADV '" + name + "'";
  } else if (type == 5 && payloadLen >= 4) { // GRP_TXT
    if (payload[0] == publicChanHash()) {
      uint8_t plain[192];
      int n = groupDecrypt(publicSecret, plain, payload + 1, payloadLen - 1);
      if (n >= 6 && plain[4] == 0) {
        String text;
        for (int i = 5; i < n && plain[i] != 0; i++) {
          char c = (char)plain[i];
          text += (c >= 32 && c < 127) ? c : '.';
        }
        line += "PUBLIC: " + text;
        lastPkt[sideNum - 1] = "PUB " + text;
        lastEventText = text;
        lastEventMs = millis();
      } else {
        line += "GRP_TXT public (undecryptable)";
        lastPkt[sideNum - 1] = "GRP_TXT public";
      }
    } else {
      line += "GRP_TXT chan 0x";
      line += hexPrefix(payload, 1);
      lastPkt[sideNum - 1] = "GRP_TXT (private)";
    }
  } else {
    static const char *kTypes[] = {"REQ", "RESP", "TXT", "ACK", "ADV", "GRP_TXT",
                                   "GRP_DATA", "ANON_REQ", "PATH", "TRACE",
                                   "MULTIPART", "CONTROL", "?", "?", "?", "RAW"};
    line += (type <= 15) ? kTypes[type] : "?";
    line += " (";
    line += String((int)payloadLen);
    line += "B)";
    lastPkt[sideNum - 1] = line.substring(3);
  }
  char tail[40];
  snprintf(tail, sizeof(tail), "  rssi %.0f snr %.1f", rssi, snr);
  line += tail;
  logPush(line);
}

// ---- Web auth + handlers (Stage E) -------------------------------------------
static bool otherSlotValid();
static String sessionToken;
static int pinFailCount = 0;
static uint32_t pinLockoutUntilMs = 0;
static uint32_t rebootDueMs = 0;

static bool settingsAuthed()
{
  if (!webServer.hasHeader("Cookie"))
    return false;
  String cookie = webServer.header("Cookie");
  return sessionToken.length() > 0 &&
         cookie.indexOf("mpauth=" + sessionToken) >= 0;
}

static void handleUnlock()
{
  if ((int32_t)(pinLockoutUntilMs - millis()) > 0) {
    webServer.send(429, "application/json",
                   "{\"error\":\"locked out - try again in a minute\"}");
    return;
  }
  if (webServer.arg("pin") == settingsPin) {
    pinFailCount = 0;
    sessionToken = String((uint32_t)esp_random(), HEX) +
                   String((uint32_t)esp_random(), HEX);
    webServer.sendHeader("Set-Cookie",
                         "mpauth=" + sessionToken + "; Path=/; Max-Age=86400");
    webServer.send(200, "application/json", "{\"ok\":true}");
  } else {
    if (++pinFailCount >= 5) {
      pinLockoutUntilMs = millis() + 60000;
      pinFailCount = 0;
    }
    webServer.send(403, "application/json", "{\"error\":\"wrong code\"}");
  }
}

static String jsonEscape(const String &in)
{
  String out;
  for (size_t i = 0; i < (size_t)in.length(); i++) {
    char c = in[i];
    if (c == '"' || c == '\\')
      out += '\\';
    if (c >= 32 && c < 127)
      out += c;
  }
  return out;
}


// partner-firmware switch state (protocol switch block below)
static bool pSlotPartner = false, pStored = false;
static String pSlotRev, pStoredRev;
static uint32_t pStoredSize = 0;
static void partnerScan(bool force);

static void handleJson()
{
  String j = "{";
  j += "\"rev\":\"" FW_REV "\",";
  j += "\"toy\":\"meshcore-scanner\",";
  uint32_t up = millis() / 1000;
  j += "\"uptimeSec\":" + String(up) + ",";
  char upBuf[32];
  snprintf(upBuf, sizeof(upBuf), "%ud %02u:%02u:%02u", up / 86400,
           (up / 3600) % 24, (up / 60) % 60, up % 60);
  j += "\"uptime\":\"" + String(upBuf) + "\",";
  uint32_t heapFree = ESP.getFreeHeap(), heapTotal = ESP.getHeapSize();
  j += "\"freeHeap\":" + String(heapFree) + ",";
  j += "\"heapTotal\":" + String(heapTotal) + ",";
  j += "\"seen\":" + String(seenStored) + ",";
  j += "\"wifi\":{\"ssid\":\"" + jsonEscape(wifiSsid) + "\",\"ip\":\"";
  j += wifiUp ? WiFi.localIP().toString() : String("");
  j += "\",\"rssi\":" + String(wifiUp ? WiFi.RSSI() : 0) + "},";
  j += "\"escrow\":" + String(escrowPresent() ? "true" : "false") + ",";
  const esp_partition_t *run = esp_ota_get_running_partition();
  j += "\"ota\":{\"slot\":\"" + String(run ? run->label : "?") +
       "\",\"otherValid\":" + String(otherSlotValid() ? "true" : "false") +
       "},";
  partnerScan(false);
  j += "\"partner\":{\"slotPartner\":" +
       String(pSlotPartner ? "true" : "false") + ",\"slotRev\":\"" + pSlotRev +
       "\",\"slotValid\":" + String(otherSlotValid() ? "true" : "false") +
       ",\"stored\":" + String(pStored ? "true" : "false") +
       ",\"storedRev\":\"" + pStoredRev + "\",\"storedSize\":" +
       String(pStoredSize) + "},";
  j += "\"settings\":{\"locked\":" +
       String(settingsAuthed() ? "false" : "true") + ",\"dwell\":" +
       String(dwellSec) + ",\"hold\":" + String(holdSec) +
       ",\"maxhold\":" + String(maxHoldSec) + ",\"mask1\":" +
       String(scanMask[0]) + ",\"mask2\":" + String(scanMask[1]) +
       ",\"profiles\":[";
  for (int i = 0; i < kNumProfiles; i++) {
    if (i)
      j += ",";
    j += "{\"name\":\"" + String(kProfiles[i].name) + "\",\"freq\":" +
         String(kProfiles[i].freqMHz, 3) + ",\"bw\":" +
         String(kProfiles[i].bwKhz, 1) + ",\"sf\":" + String(kProfiles[i].sf) +
         ",\"cr\":" + String(kProfiles[i].cr) + ",\"note\":\"" +
         String(kProfiles[i].note) + "\",\"custom\":" +
         String(i >= 4 && i < 8 ? "true" : "false") + ",\"defined\":" +
         String(profDefined(i) ? "true" : "false") + "}";
  }
  j += "]},";
  uint32_t now = millis();
  j += "\"radios\":[";
  for (int sd = 0; sd < 2; sd++) {
    if (sd)
      j += ",";
    const Counters &c = sd == 0 ? c1 : c2;
    const SideConfig &cfg = sideCfg[sd];
    j += "{\"tag\":\"R" + String(sd + 1) + "\",\"profile\":\"" +
         String(cfg.preset) + "\",\"profileIdx\":" + String(profIdx[sd]) +
         ",\"holding\":" + String(scanHolding[sd] ? "true" : "false") +
         ",\"holdLeft\":" +
         String(scanHolding[sd] ? (int)((scanHoldUntil[sd] - now) / 1000) : 0) +
         ",\"noise\":" + String(noiseFloor[sd], 1) + ",\"util\":" +
         String(utilPercent(sd + 1, now), 1) + ",\"rx\":" + String(c.rx) +
         ",\"new\":" + String(c.newPkt) + ",\"dup\":" + String(c.dup) +
         ",\"parsed\":" + String(c.parsed) + ",\"parseFail\":" +
         String(c.parseFail) + ",\"crcFail\":" + String(c.crcFail) +
         ",\"last\":\"" + jsonEscape(lastPkt[sd]) + "\",\"profiles\":[";
    for (int p = 0; p < kNumProfiles; p++) {
      if (p)
        j += ",";
      const ProfStats &st = profStats[sd][p];
      j += "{\"count\":" + String(st.count) + ",\"ago\":" +
           String(st.lastMs ? (int)((now - st.lastMs) / 1000) : -1) +
           ",\"rssi\":" + String(st.lastRssi, 0) + ",\"snr\":" +
           String(st.lastSnr, 1) + "}";
    }
    j += "]}";
  }
  j += "]}";
  webServer.send(200, "application/json", j);
}

static void handleLog()
{
  String out;
  if (logWrapped) {
    for (int i = 0; i < 36; i++)
      out += logLines[(logHead + i) % 36] + "\n";
  } else {
    for (int i = 0; i < logHead; i++)
      out += logLines[i] + "\n";
  }
  webServer.send(200, "text/plain", out);
}

static void handleNoise()
{
  int n = webServer.arg("n").toInt();
  if (n <= 0 || n > 1440)
    n = 360;
  String j = "{\"r1\":[";
  for (int k = 0; k < 2; k++) {
    if (k)
      j += "],\"r2\":[";
    for (int i = 0; i < n; i++) {
      int idx = (nfHead - n + i) % 1440;
      if (idx < 0)
        idx += 1440;
      if (i)
        j += ",";
      j += String((int)nfHist[k][idx]);
    }
  }
  j += "]}";
  webServer.send(200, "application/json", j);
}

static void handleSettings()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  uint32_t m1 = (uint32_t)strtoul(webServer.arg("mask1").c_str(), nullptr, 10);
  uint32_t m2 = (uint32_t)strtoul(webServer.arg("mask2").c_str(), nullptr, 10);
  int dw = webServer.arg("dwell").toInt();
  int hd = webServer.arg("hold").toInt();
  int mh = webServer.arg("maxhold").toInt();
  uint32_t full = (1u << kNumProfiles) - 1u;
  if (m1 < 1 || m1 > full || m2 < 1 || m2 > full || dw < 3 || dw > 30 ||
      hd < 30 || hd > 900 || mh < hd || mh > 1800) {
    webServer.send(400, "application/json",
                   "{\"error\":\"check the scan settings ranges\"}");
    return;
  }
  String np = webServer.arg("newpin");
  if (np.length()) {
    bool digits = np.length() == 4;
    for (size_t i = 0; i < (size_t)np.length(); i++)
      if (!isDigit(np[i]))
        digits = false;
    if (!digits) {
      webServer.send(400, "application/json",
                     "{\"error\":\"code must be 4 digits\"}");
      return;
    }
    settingsPin = np;
  }
  scanMask[0] = m1;
  scanMask[1] = m2;
  dwellSec = dw;
  holdSec = hd;
  maxHoldSec = mh;
  for (int s = 0; s < 4; s++) {
    String pre = "cu" + String(s);
    if (!webServer.hasArg(pre + "n"))
      continue;
    String nm = webServer.arg(pre + "n");
    nm.trim();
    String clean;
    for (size_t k = 0; k < nm.length() && clean.length() < 15; k++) {
      char ch = nm[k];
      if (ch >= 32 && ch < 127 && ch != '"' && ch != '\\')
        clean += ch;
    }
    Profile &pr = kProfiles[4 + s];
    if (clean.length() == 0) {
      customName[s][0] = 0;
      pr.name = customName[s];
      scanMask[0] &= ~(1u << (4 + s));
      scanMask[1] &= ~(1u << (4 + s));
      continue;
    }
    float f = webServer.arg(pre + "f").toFloat();
    float b = webServer.arg(pre + "b").toFloat();
    int sf = webServer.arg(pre + "s").toInt();
    int cr = webServer.arg(pre + "c").toInt();
    bool bwOk = false;
    const float bws[] = {7.8f, 10.4f, 15.6f, 20.8f, 31.25f,
                         41.7f, 62.5f, 125.0f, 250.0f, 500.0f};
    for (float x : bws)
      if (fabsf(b - x) < 0.01f)
        bwOk = true;
    if (f < 800 || f > 1000 || !bwOk || sf < 5 || sf > 12 || cr < 5 ||
        cr > 8) {
      webServer.send(400, "application/json",
                     "{\"error\":\"user preset " + String(s + 1) +
                         ": check freq (800-1000 MHz), bandwidth, SF (5-12), "
                         "CR (5-8)\"}");
      return;
    }
    clean.toCharArray(customName[s], sizeof(customName[s]));
    pr.name = customName[s];
    pr.tag = customTag[s];
    pr.freqMHz = f;
    pr.bwKhz = b;
    pr.sf = (uint8_t)sf;
    pr.cr = (uint8_t)cr;
  }
  saveSettings();
  scanApplySettings();
  webServer.send(200, "application/json", "{\"ok\":true}");
}

// ---- OTA (same pattern as the Meshtastic station) ------------------------------
static const esp_partition_t *otherAppPartition()
{
  const esp_partition_t *cur = esp_ota_get_running_partition();
  if (!cur)
    return nullptr;
  esp_partition_subtype_t want =
      cur->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0
          ? ESP_PARTITION_SUBTYPE_APP_OTA_1
          : ESP_PARTITION_SUBTYPE_APP_OTA_0;
  return esp_partition_find_first(ESP_PARTITION_TYPE_APP, want, nullptr);
}

static bool otherSlotValid()
{
  const esp_partition_t *o = otherAppPartition();
  if (!o)
    return false;
  esp_image_header_t hdr;
  if (esp_partition_read(o, 0, &hdr, sizeof(hdr)) != ESP_OK)
    return false;
  return hdr.magic == ESP_IMAGE_HEADER_MAGIC;
}

static bool otaError = false;

// ===================== protocol switch (partner firmware) =============
// A standalone app image is self-delimiting: walk the segment table
// and confirm the computed length matches the image size. A factory
// image fails (its first image is the ~40 KB bootloader). Reading
// back from a flash partition - used to verify a direct-to-slot
// download after Update.end().
static bool partitionImageOk(const esp_partition_t *part, uint32_t imgSize)
{
  if (!part || imgSize < 64 || imgSize > part->size) return false;
  uint8_t hdr[24];
  if (esp_partition_read(part, 0, hdr, sizeof(hdr)) != ESP_OK) return false;
  if (hdr[0] != 0xE9) return false;
  int segs = hdr[1];
  if (segs < 1 || segs > 32) return false;
  uint32_t len = 24, off = 24;
  for (int i = 0; i < segs; i++) {
    uint8_t sh[8];
    if (esp_partition_read(part, off, sh, sizeof(sh)) != ESP_OK) return false;
    uint32_t slen = sh[4] | (sh[5] << 8) | (sh[6] << 16) | ((uint32_t)sh[7] << 24);
    len += 8 + slen;
    if (len > imgSize) return false;
    off += 8 + slen;
  }
  len += 1;
  len = (len + 15) & ~15u;
  if (hdr[23]) len += 32;
  return imgSize >= len && imgSize - len <= 64;
}

// Incremental version of the same segment walk, fed chunk by chunk -
// used by the /flash upload so the image structure is fully validated
// BEFORE Update.end() commits the slot.
struct ImgWalk {
  uint8_t hdr[24];
  size_t hdrHave = 0;
  int segsLeft = -1;
  uint8_t sh[8];
  size_t shHave = 0;
  uint32_t segLeft = 0;
  uint32_t computed = 0;
  bool hashAppended = false;
  bool bad = false;

  void feed(const uint8_t *p, size_t n)
  {
    while (n > 0 && !bad) {
      if (segsLeft < 0) {
        size_t take = sizeof(hdr) - hdrHave;
        if (take > n) take = n;
        memcpy(hdr + hdrHave, p, take);
        hdrHave += take; p += take; n -= take;
        if (hdrHave == sizeof(hdr)) {
          if (hdr[0] != 0xE9 || hdr[1] < 1 || hdr[1] > 32) { bad = true; return; }
          segsLeft = hdr[1];
          hashAppended = hdr[23] != 0;
          computed = sizeof(hdr);
        }
      } else if (segLeft > 0) {
        size_t take = segLeft;
        if (take > n) take = n;
        segLeft -= (uint32_t)take; p += take; n -= take;
      } else if (segsLeft > 0) {
        size_t take = sizeof(sh) - shHave;
        if (take > n) take = n;
        memcpy(sh + shHave, p, take);
        shHave += take; p += take; n -= take;
        if (shHave == sizeof(sh)) {
          segLeft = sh[4] | (sh[5] << 8) | (sh[6] << 16) | ((uint32_t)sh[7] << 24);
          computed += 8 + segLeft;
          if (computed > 1310720) { bad = true; return; }
          segsLeft--;
          shHave = 0;
        }
      } else {
        return;
      }
    }
  }

  bool valid(uint32_t received) const
  {
    if (bad || segsLeft != 0 || segLeft != 0 || shHave != 0) return false;
    uint32_t len = computed + 1;
    len = (len + 15) & ~15u;
    if (hashAppended) len += 32;
    return received >= len && received - len <= 64;
  }
};

// Update.end() points the boot config at the freshly written slot.
// Installs here are two-step by design (write, then Switch), so put
// the boot config back on the running firmware right away; /switch
// flips it again when the user asks.
static void restoreBootToRunning()
{
  const esp_partition_t *run = esp_ota_get_running_partition();
  if (run) esp_ota_set_boot_partition(run);
}

// The two Multipass firmwares share this board and partition table.
// Each image carries a marker string ("multipass-proto:<name>
// rev:<rev>"). The idle app slot and the on-board SPIFFS store are
// scanned for the PARTNER's marker, so the dashboard can offer a
// one-tap protocol switch - fully offline: the partner either already
// sits in the other slot (a boot flip) or in the SPIFFS store at
// /partner.bin (flash + boot). A normal update that overwrites the
// partner's slot is healed from the store.
static bool scanFileFor(File &f, const String &prefix, String &revOut);
static const char kProtoMarker[] =
    "meshtoy:meshcore-scanner rev:0.1.6";
static const char kPartnerPrefix[] = "multipass-proto:meshtastic rev:";
#define PARTNER_FILE "/partner.bin"
#define PARTNER_TMP "/partner.tmp"

static bool scanPartitionMarker(const esp_partition_t *part,
                                const char *prefix, String &revOut)
{
  const size_t mlen = strlen(prefix);
  const size_t CH = 4096, KEEP = 64;
  static uint8_t buf[4096 + 64];
  size_t overlap = 0;
  for (uint32_t off = 0; off < part->size; off += CH) {
    size_t want = part->size - off;
    if (want > CH) want = CH;
    if (esp_partition_read(part, off, buf + overlap, want) != ESP_OK)
      return false;
    size_t total = overlap + want;
    size_t limit = (off + want >= part->size) ? total : (total > KEEP ? total - KEEP : 0);
    for (size_t i = 0; i + mlen <= limit; i++) {
      if (memcmp(buf + i, prefix, mlen) == 0) {
        char v[20];
        size_t n = 0;
        for (size_t k = i + mlen; k < total && n < 19; k++) {
          char c = (char)buf[k];
          if ((c >= '0' && c <= '9') || c == '.') v[n++] = c; else break;
        }
        v[n] = 0;
        if (n > 0 && strchr(v, '.')) { revOut = v; return true; }
      }
    }
    overlap = total > KEEP ? KEEP : total;
    memmove(buf, buf + total - overlap, overlap);
  }
  return false;
}

static bool scanFileMarker(File &f, String &revOut)
{
  const size_t mlen = strlen(kPartnerPrefix);
  const size_t CH = 4096, KEEP = 64;
  static uint8_t buf[4096 + 64];
  size_t overlap = 0;
  uint32_t fsize = f.size();
  f.seek(0);
  while (f.position() < fsize) {
    size_t want = fsize - f.position();
    if (want > CH) want = CH;
    size_t got = f.read(buf + overlap, want);
    if (got == 0) return false;
    size_t total = overlap + got;
    size_t limit = (f.position() >= fsize) ? total : (total > KEEP ? total - KEEP : 0);
    for (size_t i = 0; i + mlen <= limit; i++) {
      if (memcmp(buf + i, kPartnerPrefix, mlen) == 0) {
        char v[20];
        size_t n = 0;
        for (size_t k = i + mlen; k < total && n < 19; k++) {
          char c = (char)buf[k];
          if ((c >= '0' && c <= '9') || c == '.') v[n++] = c; else break;
        }
        v[n] = 0;
        if (n > 0 && strchr(v, '.')) { revOut = v; return true; }
      }
    }
    overlap = total > KEEP ? KEEP : total;
    memmove(buf, buf + total - overlap, overlap);
  }
  return false;
}

// A standalone app image is self-delimiting: walk the segment table
// and confirm the computed length matches the file size. A factory
// image fails (its first image is the ~40 KB bootloader), which keeps
// factory bins out of the partner store.
static bool fileImageOk(File &f, uint32_t fileSize)
{
  if (fileSize < 64 || fileSize > 1300000) return false;
  f.seek(0);
  uint8_t hdr[24];
  if (f.read(hdr, 24) != 24 || hdr[0] != 0xE9) return false;
  int segs = hdr[1];
  if (segs < 1 || segs > 32) return false;
  uint32_t len = 24;
  for (int i = 0; i < segs; i++) {
    uint8_t sh[8];
    if (f.read(sh, 8) != 8) return false;
    uint32_t slen = sh[4] | (sh[5] << 8) | (sh[6] << 16) | ((uint32_t)sh[7] << 24);
    len += 8 + slen;
    if (len > fileSize) return false;
    if (!f.seek(f.position() + slen)) return false;
  }
  len += 1;
  len = (len + 15) & ~15u;
  if (hdr[23]) len += 32;
  return fileSize >= len && fileSize - len <= 64;
}

static uint32_t pScanMs = 0;
static void partnerScan(bool force)
{
  if (!force && pScanMs && millis() - pScanMs < 30000) return;
  pScanMs = millis();
  pSlotPartner = false;
  pStored = false;
  pStoredSize = 0;
  pSlotRev = "";
  pStoredRev = "";
  const esp_partition_t *other = otherAppPartition();
  if (other && otherSlotValid()) {
    pSlotPartner =
        scanPartitionMarker(other, "multipass-proto:meshtastic rev:", pSlotRev) ||
        scanPartitionMarker(other, "multipass-proto:meshcore rev:", pSlotRev);
  }
  if (SPIFFS.exists(PARTNER_FILE)) {
    File f = SPIFFS.open(PARTNER_FILE, "r");
    if (f) {
      pStoredSize = f.size();
      pStored = scanFileMarker(f, pStoredRev);
      if (!pStored) { f.seek(0); pStored = scanFileFor(f, "meshtoy:", pStoredRev); }
      f.close();
    }
  }
}

static void handleSwitch()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  partnerScan(true);
  const esp_partition_t *other = otherAppPartition();
  if (other && pSlotPartner) {
    if (esp_ota_set_boot_partition(other) == ESP_OK) {
      webServer.send(200, "application/json", "{\"ok\":true}");
      rebootDueMs = millis() + 1200;
    } else {
      webServer.send(500, "application/json", "{\"error\":\"boot flip failed\"}");
    }
    return;
  }
  if (other && otherSlotValid()) {
    if (esp_ota_set_boot_partition(other) == ESP_OK) {
      webServer.send(200, "application/json", "{\"ok\":true}");
      rebootDueMs = millis() + 1200;
    } else {
      webServer.send(500, "application/json", "{\"error\":\"boot flip failed\"}");
    }
    return;
  }
  webServer.send(400, "application/json",
                 "{\"error\":\"no partner firmware in the other slot\"}");
}


// ---- MeshToys marketplace client (MeshToys SPEC v0.1, section 6) -------
// Browses the toys.json catalog from the MeshToys repo and downloads
// a toy DIRECTLY into the idle app slot (rev 0.9.0, the MeshToys
// direct-slot model the toys already use): size + SHA-256 are checked
// before the slot commits, the written slot is read back for the
// structure walk and identity marker, and the boot config is restored
// to the running firmware - Switch performs the real flip.
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "mbedtls/sha256.h"

static const char kToyId[] = "meshcore-scanner";
static const char kManifestUrl[] =
    "https://raw.githubusercontent.com/chadodes/MeshToys/main/toys.json";
static const char kProfileName[] = "tlora-dual-1280";
#define MAX_TOYS 12
#define TOY_TMP_FILE "/toy.tmp"
#define MANIFEST_FILE "/toys.json"

struct ToyEntry {
  String id, name, desc, version, url, sha, marker;
  uint32_t size = 0;
  bool base = false;
};
static ToyEntry gToys[MAX_TOYS];
static int gToyCount = -1;  // -1 = not parsed yet
static String gManifestError;
static String gManifestUpdated;
static String gSlotRev[MAX_TOYS];
static String gStoreToyId, gStoreToyRev;
static uint32_t gToyScanMs = 0;

static bool scanPartitionFor(const esp_partition_t *part, const String &prefix,
                             String &revOut)
{
  const size_t mlen = prefix.length();
  const size_t CH = 4096, KEEP = 64;
  static uint8_t buf[4096 + 64];
  size_t overlap = 0;
  for (uint32_t off = 0; off < part->size; off += CH) {
    size_t want = part->size - off;
    if (want > CH) want = CH;
    if (esp_partition_read(part, off, buf + overlap, want) != ESP_OK)
      return false;
    size_t total = overlap + want;
    size_t limit = (off + want >= part->size) ? total : (total > KEEP ? total - KEEP : 0);
    for (size_t i = 0; i + mlen <= limit; i++) {
      if (memcmp(buf + i, prefix.c_str(), mlen) == 0) {
        char v[20];
        size_t n = 0;
        for (size_t k = i + mlen; k < total && n < 19; k++) {
          char c = (char)buf[k];
          if ((c >= '0' && c <= '9') || c == '.') v[n++] = c; else break;
        }
        v[n] = 0;
        if (n > 0 && strchr(v, '.')) { revOut = v; return true; }
      }
    }
    overlap = total > KEEP ? KEEP : total;
    memmove(buf, buf + total - overlap, overlap);
  }
  return false;
}

static bool scanFileFor(File &f, const String &prefix, String &revOut)
{
  const size_t mlen = prefix.length();
  const size_t CH = 4096, KEEP = 64;
  static uint8_t buf[4096 + 64];
  size_t overlap = 0;
  uint32_t fsize = f.size();
  f.seek(0);
  while (f.position() < fsize) {
    size_t want = fsize - f.position();
    if (want > CH) want = CH;
    size_t got = f.read(buf + overlap, want);
    if (got == 0) return false;
    size_t total = overlap + got;
    size_t limit = (f.position() >= fsize) ? total : (total > KEEP ? total - KEEP : 0);
    for (size_t i = 0; i + mlen <= limit; i++) {
      if (memcmp(buf + i, prefix.c_str(), mlen) == 0) {
        char v[20];
        size_t n = 0;
        for (size_t k = i + mlen; k < total && n < 19; k++) {
          char c = (char)buf[k];
          if ((c >= '0' && c <= '9') || c == '.') v[n++] = c; else break;
        }
        v[n] = 0;
        if (n > 0 && strchr(v, '.')) { revOut = v; return true; }
      }
    }
    overlap = total > KEEP ? KEEP : total;
    memmove(buf, buf + total - overlap, overlap);
  }
  return false;
}

static int verCmp(const String &a, const String &b)
{
  int pa[4] = {0, 0, 0, 0}, pb[4] = {0, 0, 0, 0};
  int n = 0;
  for (size_t i = 0; i <= a.length() && n < 4; i++) {
    if (i == a.length() || a[i] == '.') n++;
    else if (a[i] >= '0' && a[i] <= '9') pa[n] = pa[n] * 10 + (a[i] - '0');
  }
  n = 0;
  for (size_t i = 0; i <= b.length() && n < 4; i++) {
    if (i == b.length() || b[i] == '.') n++;
    else if (b[i] >= '0' && b[i] <= '9') pb[n] = pb[n] * 10 + (b[i] - '0');
  }
  for (int i = 0; i < 4; i++)
    if (pa[i] != pb[i]) return pa[i] > pb[i] ? 1 : -1;
  return 0;
}

static String jsonStr(const String &obj, const char *key)
{
  String pat = String("\"") + key + "\"";
  int p = obj.indexOf(pat);
  if (p < 0) return "";
  int c = obj.indexOf(':', p + pat.length());
  if (c < 0) return "";
  int q1 = obj.indexOf('"', c);
  if (q1 < 0) return "";
  int q2 = obj.indexOf('"', q1 + 1);
  if (q2 < 0) return "";
  return obj.substring(q1 + 1, q2);
}

static long jsonInt(const String &obj, const char *key)
{
  String pat = String("\"") + key + "\"";
  int p = obj.indexOf(pat);
  if (p < 0) return 0;
  int c = obj.indexOf(':', p + pat.length());
  if (c < 0) return 0;
  size_t i = c + 1;
  while (i < obj.length() && obj[i] == ' ') i++;
  long v = 0;
  while (i < obj.length() && obj[i] >= '0' && obj[i] <= '9') {
    v = v * 10 + (obj[i] - '0');
    i++;
  }
  return v;
}

static bool parseManifest()
{
  gToyCount = 0;
  gManifestError = "";
  File f = SPIFFS.open(MANIFEST_FILE, "r");
  if (!f) {
    gManifestError = "no catalog cached yet - Refresh needs internet";
    return false;
  }
  String s = f.readString();
  f.close();
  if (s.indexOf("\"schema\":1") < 0 && s.indexOf("\"schema\": 1") < 0) {
    gManifestError = "unsupported catalog schema";
    return false;
  }
  if (s.indexOf(kProfileName) < 0) {
    gManifestError = "catalog targets a different partition profile";
    return false;
  }
  gManifestUpdated = jsonStr(s, "updated");
  int pos = s.indexOf("\"toys\"");
  if (pos < 0) {
    gManifestError = "catalog has no toys list";
    return false;
  }
  int i = pos;
  while (gToyCount < MAX_TOYS) {
    int open = s.indexOf('{', i);
    if (open < 0) break;
    int depth = 0, close = -1;
    for (int k = open; k < (int)s.length(); k++) {
      if (s[k] == '{') depth++;
      else if (s[k] == '}' && --depth == 0) { close = k; break; }
    }
    if (close < 0) break;
    String obj = s.substring(open, close + 1);
    ToyEntry &t = gToys[gToyCount];
    t.id = jsonStr(obj, "id");
    t.name = jsonStr(obj, "name");
    t.desc = jsonStr(obj, "description");
    t.version = jsonStr(obj, "version");
    t.url = jsonStr(obj, "url");
    t.sha = jsonStr(obj, "sha256");
    t.marker = jsonStr(obj, "marker");
    t.size = (uint32_t)jsonInt(obj, "size");
    t.base = obj.indexOf("\"base\":true") >= 0 || obj.indexOf("\"base\": true") >= 0;
    if (t.id.length() && t.url.length() && t.marker.length()) gToyCount++;
    i = close + 1;
  }
  if (!gToyCount) gManifestError = "catalog parsed but lists no usable toys";
  return gToyCount > 0;
}

static void toysScan(bool force)
{
  if (!force && gToyScanMs && (int32_t)(millis() - gToyScanMs) < 30000) return;
  gToyScanMs = millis();
  const esp_partition_t *other = otherAppPartition();
  for (int i = 0; i < gToyCount; i++) {
    gSlotRev[i] = "";
    if (other && gToys[i].marker.length())
      scanPartitionFor(other, gToys[i].marker + " rev:", gSlotRev[i]);
  }
  gStoreToyId = "";
  gStoreToyRev = "";
  File f = SPIFFS.open(PARTNER_FILE, "r");
  if (f) {
    for (int i = 0; i < gToyCount; i++) {
      f.seek(0);
      String r;
      if (scanFileFor(f, gToys[i].marker + " rev:", r)) {
        gStoreToyId = gToys[i].id;
        gStoreToyRev = r;
        break;
      }
    }
    f.close();
  }
}

enum DlState : uint8_t { DL_IDLE, DL_START, DL_STREAM, DL_DONE, DL_ERROR };
static DlState gDlState = DL_IDLE;
static String gDlId, gDlError;
static uint32_t gDlReceived = 0, gDlTotal = 0, gDlLastMs = 0;
static ToyEntry *gDlToy = nullptr;
static WiFiClientSecure gDlSec;
static HTTPClient gDlHttp;
static WiFiClient *gDlStream = nullptr;
static mbedtls_sha256_context gDlSha;

// ---- credential escrow endpoint (SPEC 6.7, session required) --------------
static void handleEscrow()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  String ssid = webServer.arg("ssid");
  String pass = webServer.arg("pass");
  if (!ssid.length()) {
    webServer.send(400, "application/json", "{\"error\":\"ssid required\"}");
    return;
  }
  escrowWrite(ssid, pass);
  webServer.send(200, "application/json", "{\"ok\":true}");
}

// ---- /flash: manual OTA back door (SPEC 6.8, PIN-gated) ---------------------
static bool gUpOk = false;
static String gUpError;
static uint32_t gUpReceived = 0;
static ImgWalk gUpWalk;
static bool gUpActive = false;

static void flashAbort(const String &why)
{
  if (Update.isRunning()) Update.abort();
  gUpActive = false;
  if (!gUpError.length()) gUpError = why;
}

static void handleFlashUploadData()
{
  HTTPUpload &up = webServer.upload();
  if (up.status == UPLOAD_FILE_START) {
    gUpOk = false;
    gUpError = "";
    gUpReceived = 0;
    gUpWalk = ImgWalk();
    gUpActive = false;
    if (!settingsAuthed()) {
      gUpError = "locked - unlock Settings on the main page first";
      return;
    }
    if (gDlState == DL_START || gDlState == DL_STREAM) {
      gUpError = "a marketplace download is running";
      return;
    }
    const esp_partition_t *other = otherAppPartition();
    const esp_partition_t *upd = esp_ota_get_next_update_partition(nullptr);
    if (!other || !upd || upd != other) {
      gUpError = "no idle slot available";
      return;
    }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      gUpError = "cannot start the slot write";
      return;
    }
    gUpActive = true;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!gUpActive) return;
    const esp_partition_t *other = otherAppPartition();
    if (gUpReceived == 0 && up.currentSize > 0 && up.buf[0] != 0xE9) {
      flashAbort("not an ESP32 app image (bad magic byte)");
      return;
    }
    if (!other || gUpReceived + up.currentSize > other->size) {
      flashAbort("image is larger than the idle slot");
      return;
    }
    gUpWalk.feed(up.buf, up.currentSize);
    if (gUpWalk.bad) {
      flashAbort("image structure check failed");
      return;
    }
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      flashAbort("slot write failed");
      return;
    }
    gUpReceived += up.currentSize;
  } else if (up.status == UPLOAD_FILE_END) {
    if (!gUpActive) return;
    gUpActive = false;
    if (!gUpWalk.valid(gUpReceived)) {
      flashAbort("image structure check failed");
      return;
    }
    if (!Update.end(true)) {
      restoreBootToRunning();
      gUpError = "slot commit failed";
      return;
    }
    restoreBootToRunning();  // booting it is /switch's job, not the upload's
    gUpOk = true;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    flashAbort("upload aborted");
  }
}

static String flashPageHead()
{
  return String(
      "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
      "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
      "<title>Manual flash - MeshToys</title><style>"
      "body{margin:0;font-family:system-ui,sans-serif;background:#0A1120;color:#E8EEF7}"
      ".w{max-width:640px;margin:0 auto;padding:18px 14px}"
      ".c{background:#101A30;border:1px solid #24457F;border-radius:14px;padding:14px 16px}"
      "p{color:#8FA3C8;line-height:1.55}"
      ".btn{background:#A9D92B;color:#0A1120;border:0;font-weight:800;padding:8px 16px;border-radius:8px;cursor:pointer}"
      "a{color:#2BB7C6}</style></head><body><div class=\"w\">");
}

static void handleFlashPage()
{
  if (!settingsAuthed()) {
    String h = flashPageHead();
    h += "<section class=\"c\"><h2 style=\"margin-top:0\">Locked</h2>"
         "<p>The manual flash page needs the settings code - unlock "
         "Settings on the <a href=\"/\">main page</a> first, then come "
         "back.</p></section></div></body></html>";
    webServer.send(403, "text/html", h);
    return;
  }
  const esp_partition_t *other = otherAppPartition();
  String slot = other ? String(other->label) : String("?");
  String kb = other ? String(other->size / 1024) : String("0");
  String h = flashPageHead();
  h += "<section class=\"c\"><h2 style=\"margin-top:0\">Manual flash (back door)</h2>"
       "<p>This writes the chosen file <b>directly into the idle app slot (" +
       slot + ", " + kb +
       " KB)</b>, bypassing the marketplace: no catalog, marker or profile "
       "checks - only a structurally valid ESP32 app image that fits the slot. "
       "The running firmware is not touched; afterwards boot the new image "
       "with Switch on the <a href=\"/\">main page</a>.</p>"
       "<form method=\"POST\" action=\"/flash-upload\" enctype=\"multipart/form-data\">"
       "<p><input type=\"file\" name=\"firmware\" accept=\".bin\"></p>"
       "<p><button class=\"btn\" type=\"submit\">Upload &amp; write idle slot</button></p>"
       "</form></section></div></body></html>";
  webServer.send(200, "text/html", h);
}

static void handleFlashUploadDone()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  const esp_partition_t *other = otherAppPartition();
  String slot = other ? String(other->label) : String("?");
  String h = flashPageHead();
  if (gUpOk) {
    h += "<section class=\"c\"><h2 style=\"margin-top:0\">Written to " + slot +
         "</h2><p>" + String(gUpReceived) +
         " bytes written to the idle slot and structure-checked. Boot it with "
         "Switch on the <a href=\"/\">main page</a>.</p></section>";
  } else {
    h += "<section class=\"c\"><h2 style=\"margin-top:0\">Flash failed</h2><p>" +
         jsonEscape(gUpError.length() ? gUpError : String("no file received")) +
         ". The running firmware is untouched.</p>"
         "<p><a href=\"/flash\">Try again</a></p></section>";
  }
  h += "</div></body></html>";
  webServer.send(200, "text/html", h);
}


static void dlFail(const String &why)
{
  if (gDlState == DL_STREAM) {
    mbedtls_sha256_free(&gDlSha);
    if (Update.isRunning()) Update.abort();
  }
  gDlError = why;
  gDlState = DL_ERROR;
  gDlHttp.end();
  gDlStream = nullptr;
}

static void dlFinish()
{
  gDlHttp.end();
  gDlStream = nullptr;
  unsigned char digest[32];
  mbedtls_sha256_finish(&gDlSha, digest);
  mbedtls_sha256_free(&gDlSha);
  char hex[65];
  for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
  hex[64] = 0;
  String why;
  if (gDlReceived != gDlToy->size) why = "size mismatch";
  else if (gDlToy->sha != hex) why = "SHA-256 mismatch";
  if (why.length()) {  // never commit a slot write that failed checks
    if (Update.isRunning()) Update.abort();
    gDlState = DL_ERROR;
    gDlError = why;
    return;
  }
  if (!Update.end(true)) {
    restoreBootToRunning();
    gDlState = DL_ERROR;
    gDlError = "slot commit failed";
    return;
  }
  restoreBootToRunning();  // Update.end() armed the new slot; Switch decides
  const esp_partition_t *other = otherAppPartition();
  String rev;
  if (!partitionImageOk(other, gDlToy->size)) why = "image structure check failed";
  else if (!scanPartitionFor(other, gDlToy->marker + " rev:", rev) ||
           rev != gDlToy->version)
    why = "identity marker mismatch";
  if (why.length()) {
    gDlState = DL_ERROR;
    gDlError = why;
    return;
  }
  partnerScan(true);
  gToyScanMs = 0;
  toysScan(true);
  gDlState = DL_DONE;
}


static void dlService()
{
  if (gDlState == DL_START) {
    if (!gDlToy) {
      gDlState = DL_ERROR;
      gDlError = "internal error";
      return;
    }
    gDlSec.setInsecure();
    if (!gDlHttp.begin(gDlSec, gDlToy->url)) {
      gDlState = DL_ERROR;
      gDlError = "bad download URL";
      return;
    }
    gDlHttp.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    gDlHttp.addHeader("User-Agent", "MeshToys-Base/1.0");
    int code = gDlHttp.GET();
    if (code != 200) {
      gDlHttp.end();
      gDlState = DL_ERROR;
      gDlError = "HTTP " + String(code);
      return;
    }
    int len = gDlHttp.getSize();
    if (len > 0 && (uint32_t)len != gDlToy->size) {
      gDlHttp.end();
      gDlState = DL_ERROR;
      gDlError = "size mismatch";
      return;
    }
    gDlTotal = gDlToy->size;
    gDlStream = gDlHttp.getStreamPtr();
    const esp_partition_t *other = otherAppPartition();
    const esp_partition_t *upd = esp_ota_get_next_update_partition(nullptr);
    if (!other || !upd || upd != other || gDlToy->size > other->size) {
      gDlHttp.end();
      gDlState = DL_ERROR;
      gDlError = "no idle slot for the install";
      return;
    }
    if (!Update.begin(gDlToy->size, U_FLASH)) {
      gDlHttp.end();
      gDlState = DL_ERROR;
      gDlError = "cannot start the slot write";
      return;
    }
    mbedtls_sha256_init(&gDlSha);
    mbedtls_sha256_starts(&gDlSha, 0);
    gDlReceived = 0;
    gDlLastMs = millis();
    gDlState = DL_STREAM;
    return;
  }
  if (gDlState == DL_STREAM) {
    static uint8_t buf[2048];
    int avail = gDlStream ? gDlStream->available() : 0;
    if (avail > 0) {
      int want = avail > (int)sizeof(buf) ? (int)sizeof(buf) : avail;
      int n = gDlStream->read(buf, want);
      if (n > 0) {
        if (Update.write(buf, (size_t)n) != (size_t)n) {
          dlFail("slot write failed");
          return;
        }
        mbedtls_sha256_update(&gDlSha, buf, n);
        gDlReceived += n;
        gDlLastMs = millis();
      }
    }
    if (gDlReceived >= gDlToy->size) {
      dlFinish();
      return;
    }
    if ((int32_t)(millis() - gDlLastMs) > 20000) {
      dlFail("download stalled");
      return;
    }
    if (!gDlHttp.connected() && (!gDlStream || gDlStream->available() <= 0))
      dlFail("connection lost");
  }
}

static void handleToys()
{
  if (gToyCount < 0) parseManifest();
  toysScan(false);
  String j = "{\"ok\":true";
  if (gManifestError.length())
    j += ",\"error\":\"" + jsonEscape(gManifestError) + "\"";
  j += ",\"updated\":\"" + jsonEscape(gManifestUpdated) + "\"";
  j += ",\"fetched\":";
  j += SPIFFS.exists(MANIFEST_FILE) ? "true" : "false";
  j += ",\"download\":{\"state\":\"";
  switch (gDlState) {
    case DL_START: j += "start"; break;
    case DL_STREAM: j += "stream"; break;
    case DL_DONE: j += "done"; break;
    case DL_ERROR: j += "error"; break;
    default: j += "idle";
  }
  j += "\",\"id\":\"" + jsonEscape(gDlId) + "\",\"received\":" + String(gDlReceived) +
       ",\"total\":" + String(gDlTotal) + ",\"error\":\"" + jsonEscape(gDlError) + "\"}";
  j += ",\"store\":{\"toy\":\"" + jsonEscape(gStoreToyId) + "\",\"rev\":\"" +
       jsonEscape(gStoreToyRev) + "\"}";
  j += ",\"toys\":[";
  for (int i = 0; i < gToyCount; i++) {
    ToyEntry &t = gToys[i];
    if (i) j += ",";
    j += "{\"id\":\"" + jsonEscape(t.id) + "\",\"name\":\"" + jsonEscape(t.name) +
         "\",\"desc\":\"" + jsonEscape(t.desc) + "\",\"version\":\"" + t.version +
         "\",\"size\":" + String(t.size) + ",\"base\":" + (t.base ? "true" : "false");
    String st = "none";
    if (t.id == kToyId) st = "running";
    else if (gSlotRev[i].length()) st = "installed";
    j += ",\"status\":\"" + st + "\",\"installedRev\":\"" + gSlotRev[i] + "\"";
    j += ",\"staged\":";
    j += (gStoreToyId == t.id) ? "true" : "false";
    j += ",\"update\":";
    bool upd = false;
    if (t.id == kToyId) upd = verCmp(t.version, FW_REV) > 0;
    else if (gSlotRev[i].length()) upd = verCmp(t.version, gSlotRev[i]) > 0;
    j += upd ? "true" : "false";
    j += "}";
  }
  j += "]}";
  webServer.send(200, "application/json", j);
}

static void handleToysRefresh()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  if (gDlState == DL_START || gDlState == DL_STREAM) {
    webServer.send(409, "application/json", "{\"error\":\"a download is running\"}");
    return;
  }
  WiFiClientSecure sec;
  sec.setInsecure();
  HTTPClient http;
  if (!http.begin(sec, kManifestUrl)) {
    webServer.send(500, "application/json", "{\"error\":\"bad catalog URL\"}");
    return;
  }
  http.addHeader("User-Agent", "MeshToys-Base/1.0");
  int code = http.GET();
  if (code != 200) {
    http.end();
    webServer.send(502, "application/json",
                   "{\"error\":\"catalog fetch failed, HTTP " + String(code) + "\"}");
    return;
  }
  String body = http.getString();
  http.end();
  File f = SPIFFS.open("/toys.tmp", "w");
  if (!f) {
    webServer.send(500, "application/json", "{\"error\":\"cannot cache the catalog\"}");
    return;
  }
  f.print(body);
  f.close();
  SPIFFS.remove(MANIFEST_FILE);
  SPIFFS.rename("/toys.tmp", MANIFEST_FILE);
  gToyCount = -1;
  gToyScanMs = 0;
  if (parseManifest()) {
    webServer.send(200, "application/json", "{\"ok\":true}");
  } else {
    webServer.send(200, "application/json",
                   "{\"error\":\"" + jsonEscape(gManifestError) + "\"}");
  }
}

static void handleToyDownload()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  if (gToyCount < 0) parseManifest();
  if (gDlState == DL_START || gDlState == DL_STREAM) {
    webServer.send(409, "application/json", "{\"error\":\"a download is already running\"}");
    return;
  }
  String id = webServer.arg("id");
  for (int i = 0; i < gToyCount; i++) {
    if (gToys[i].id == id) {
      gDlToy = &gToys[i];
      gDlId = id;
      gDlError = "";
      gDlReceived = 0;
      gDlTotal = gToys[i].size;
      gDlState = DL_START;
      webServer.send(200, "application/json", "{\"ok\":true}");
      return;
    }
  }
  webServer.send(404, "application/json", "{\"error\":\"unknown toy\"}");
}

static void handleUpdateUpload()
{
  HTTPUpload &up = webServer.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaError = !settingsAuthed();
    if (!otaError && !Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH))
      otaError = true;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (!otaError && Update.write(up.buf, up.currentSize) != up.currentSize)
      otaError = true;
  } else if (up.status == UPLOAD_FILE_END) {
    if (!otaError && !Update.end(true))
      otaError = true;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
  }
}

static void handleUpdateDone()
{
  if (!settingsAuthed() || otaError || Update.hasError()) {
    webServer.send(500, "application/json", "{\"error\":\"update failed\"}");
    return;
  }
  webServer.send(200, "application/json", "{\"ok\":true}");
  rebootDueMs = millis() + 1500;
}

static void handleRevert()
{
  if (!settingsAuthed()) {
    webServer.send(403, "application/json", "{\"error\":\"locked\"}");
    return;
  }
  const esp_partition_t *o = otherAppPartition();
  if (!o || !otherSlotValid() ||
      esp_ota_set_boot_partition(o) != ESP_OK) {
    webServer.send(400, "application/json",
                   "{\"error\":\"no valid other slot\"}");
    return;
  }
  webServer.send(200, "application/json", "{\"ok\":true}");
  rebootDueMs = millis() + 1500;
}

static const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Multipass Relay Station — MeshCore</title>
<style>
:root{--card:#0A1836;--card2:#0D2050;--line:#1E3A6E;--txt:#EDF2FF;--mut:#93A5CC;--lime:#A9D92B;--cyan:#2BB7C6;--term:#020B06;--phos:#46FF7A}
*{box-sizing:border-box}
body{margin:0;font-family:system-ui,'Segoe UI',Roboto,sans-serif;color:var(--txt);background:linear-gradient(155deg,#04081A 0%,#071227 52%,#0A1E46 100%);min-height:100vh}
body::before{content:"";position:fixed;inset:0;background-image:linear-gradient(rgba(90,130,220,.06) 1px,transparent 1px),linear-gradient(90deg,rgba(90,130,220,.06) 1px,transparent 1px);background-size:44px 44px;pointer-events:none}
body::after{content:"";position:fixed;inset:0;background:radial-gradient(900px 480px at 88% -8%,rgba(38,90,200,.35),transparent 60%);pointer-events:none}
.wrap{position:relative;max-width:1180px;margin:0 auto;padding:28px 18px 40px}
header.top{display:flex;flex-wrap:wrap;align-items:flex-end;gap:14px 26px;margin-bottom:18px}
.mark{width:46px;height:46px;border-radius:12px;background:linear-gradient(140deg,var(--lime),#6FA316);display:flex;align-items:center;justify-content:center;font-size:24px;font-weight:900;color:#0A1402;box-shadow:0 6px 22px rgba(169,217,43,.35)}
h1{font-size:1.65rem;margin:0;line-height:1.1;font-weight:800}
h1 .thin{color:var(--lime)}
.tag{color:var(--cyan);font-size:.72rem;letter-spacing:.32em;text-transform:uppercase;margin-top:5px;font-weight:600}
.pills{display:flex;flex-wrap:wrap;gap:8px;margin-left:auto;flex-basis:100%;justify-content:flex-end}
.protos{display:flex;gap:10px;margin-left:auto;align-self:center}
.proto{font-size:.8rem;font-weight:800;letter-spacing:.18em;padding:8px 16px;border-radius:999px;border:1px solid var(--line);white-space:nowrap}
.proto.on{color:var(--lime);border-color:var(--lime);text-shadow:0 0 9px rgba(169,217,43,.95),0 0 26px rgba(169,217,43,.55);box-shadow:0 0 16px rgba(169,217,43,.35),inset 0 0 10px rgba(169,217,43,.14)}
.proto.off{color:var(--mut);opacity:.42}
.proto svg{width:14px;height:14px;vertical-align:-2px;margin-right:7px}
.proto.on svg{filter:drop-shadow(0 0 4px rgba(169,217,43,.9))}
.pill{background:rgba(13,32,80,.65);border:1px solid var(--line);border-radius:99px;padding:7px 13px;font-size:.8rem;color:var(--mut);white-space:nowrap}
.pill b{color:var(--txt);font-weight:700}
.pill.on{border-color:rgba(169,217,43,.55);color:var(--lime);font-weight:700}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:16px}
@media(max-width:820px){.grid{grid-template-columns:1fr}}
.card{background:linear-gradient(180deg,var(--card2),var(--card));border:1px solid var(--line);border-radius:16px;padding:20px 22px;box-shadow:0 12px 32px rgba(0,0,0,.35)}
.cardhead{display:flex;align-items:baseline;gap:12px;flex-wrap:wrap;margin-bottom:14px}
.cardhead h2{margin:0;font-size:1.02rem;letter-spacing:.22em;text-transform:uppercase;color:#fff}
.freq{margin-left:auto;color:var(--cyan);font-weight:700;font-size:1.05rem}
.kpis{display:grid;grid-template-columns:repeat(5,1fr);gap:10px;margin:6px 0 16px}
@media(max-width:520px){.kpis{grid-template-columns:repeat(3,1fr)}}
.kpi{background:rgba(4,10,28,.55);border:1px solid rgba(30,58,110,.7);border-radius:12px;padding:10px 6px 8px;text-align:center}
.num{font-size:2.1rem;font-weight:800;line-height:1.05;color:#fff;font-variant-numeric:tabular-nums}
.num.lime{color:var(--lime)}.num.cyan{color:var(--cyan)}
.lab{font-size:.62rem;letter-spacing:.16em;text-transform:uppercase;color:var(--mut);margin-top:3px}
.meter{margin:10px 0}
.meter .row{display:flex;justify-content:space-between;align-items:baseline}
.meter .name{font-size:.7rem;letter-spacing:.18em;text-transform:uppercase;color:var(--mut)}
.meter .val{font-size:1.25rem;font-weight:800}
.bar{height:9px;background:#050D24;border:1px solid var(--line);border-radius:99px;margin-top:5px;overflow:hidden}
.bar i{display:block;height:100%;width:0;background:linear-gradient(90deg,var(--cyan),var(--lime));border-radius:99px;transition:width .6s}
.last{font-size:.92rem;margin:14px 0 4px}
.ex{font-size:.78rem;color:var(--mut);margin:0}
.termcard{grid-column:1/-1}
.dot{display:inline-block;width:9px;height:9px;border-radius:50%;background:var(--lime);box-shadow:0 0 10px var(--lime);margin-right:9px;animation:pulse 2s infinite}
@keyframes pulse{50%{opacity:.35}}
#term{background:var(--term);border:1px solid #14532D;border-radius:12px;padding:14px 16px;height:330px;overflow-y:auto;font-family:ui-monospace,'Cascadia Mono',Menlo,Consolas,monospace;font-size:.93rem;line-height:1.55;color:var(--phos);text-shadow:0 0 7px rgba(70,255,122,.4);box-shadow:inset 0 0 60px rgba(0,0,0,.75);background-image:repeating-linear-gradient(0deg,rgba(255,255,255,.025) 0 1px,transparent 1px 3px)}
#term .line{white-space:pre-wrap;word-break:break-word}
#termgrip{height:16px;display:flex;align-items:center;justify-content:center;cursor:ns-resize;touch-action:none}
#termgrip span{display:block;width:52px;height:5px;border-radius:3px;background:#14532D}
#termgrip:hover span{background:var(--lime)}
.nfgraph{margin-top:10px}
.nfgraph canvas{width:100%;height:64px;display:block;background:rgba(2,6,17,.55);border:1px solid rgba(143,163,200,.25);border-radius:8px}
.nfbtns{display:flex;gap:6px;margin-top:6px;align-items:center}
.nfbtns .lab2{font-size:.72rem;letter-spacing:.14em;color:#8FA3C8;text-transform:uppercase;margin-right:2px}
.nfbtns button{background:transparent;border:1px solid rgba(143,163,200,.35);color:#8FA3C8;border-radius:20px;padding:2px 10px;font-size:.74rem;cursor:pointer}
.nfbtns button.on{background:var(--lime);color:#0A1428;border-color:var(--lime);font-weight:700}
#upfile{min-width:320px;flex:1 1 auto;max-width:560px}
#term .dimline{color:#2E9E57;text-shadow:none}
#term a.maplink{color:#57B6FF;text-decoration:underline;text-underline-offset:3px;cursor:pointer;text-shadow:0 0 7px rgba(87,182,255,.45)}
#term a.maplink:hover{color:#9AD4FF}
.cursor{display:inline-block;width:9px;height:1.02em;background:var(--phos);vertical-align:text-bottom;animation:blink 1.06s steps(1) infinite;box-shadow:0 0 8px rgba(70,255,122,.6)}
@keyframes blink{50%{opacity:0}}
select{background:#050D24;color:var(--txt);border:1px solid var(--line);border-radius:9px;padding:9px 11px;font-size:1rem;width:100%}
.pinbox{background:#050D24;color:var(--txt);border:1px solid var(--line);border-radius:9px;padding:9px 11px;width:140px;text-align:center;letter-spacing:.4em;font-size:1.15rem}
.btn{background:#12295C;color:var(--txt);border:1px solid var(--line);border-radius:9px;padding:10px 16px;font-size:.95rem;cursor:pointer}
.btn.lime{background:linear-gradient(140deg,var(--lime),#7FB01B);color:#0A1402;font-weight:800;border:none}
.btn.ghost{background:transparent}
.sbtn{width:34px;height:34px;border-radius:8px;background:#12295C;color:var(--txt);border:1px solid var(--line);font-size:1.1rem;cursor:pointer}
.setgrid{display:grid;grid-template-columns:1fr 1fr;gap:22px}
.fwdrow{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:16px;padding:11px 13px;border:1px solid var(--line);border-radius:12px;background:rgba(13,32,80,.45);font-weight:700}
.fwdsw{border-radius:99px;padding:8px 16px;font:inherit;font-size:.85rem;font-weight:800;cursor:pointer;border:1px solid rgba(255,93,93,.45);background:rgba(255,93,93,.12);color:#FF8A8A}
.fwdsw.on{border-color:rgba(169,217,43,.55);background:rgba(169,217,43,.13);color:var(--lime)}
.msgin{flex:1;letter-spacing:0;text-align:left;font-size:1rem;padding:11px 13px;width:100%}
.idrow{display:grid;grid-template-columns:1fr 132px;gap:14px;margin-bottom:8px}
@media(max-width:820px){.setgrid{grid-template-columns:1fr}}
.setside h3{margin:0 0 6px;font-size:.95rem;letter-spacing:.14em;text-transform:uppercase}
.flab{display:block;font-size:.68rem;letter-spacing:.16em;text-transform:uppercase;color:var(--mut);margin:14px 0 6px}
.chk{display:flex;gap:8px;align-items:center;margin-top:16px;font-size:.95rem}
.knobwrap{display:flex;gap:16px;align-items:center}
.knob{--ang:135deg;width:104px;height:104px;border-radius:50%;background:radial-gradient(circle at 35% 30%,#1B3263,#0A1836 70%);border:2px solid var(--line);position:relative;cursor:ns-resize;touch-action:none;box-shadow:0 8px 20px rgba(0,0,0,.45)}
.knobpointer{position:absolute;inset:0;transform:rotate(var(--ang))}
.knobpointer::before{content:"";position:absolute;left:50%;top:7px;width:4px;height:30px;margin-left:-2px;border-radius:2px;background:var(--lime);box-shadow:0 0 8px rgba(169,217,43,.8)}
.knobcap{position:absolute;inset:34px;border-radius:50%;background:radial-gradient(circle at 40% 32%,#24457F,#0C1E42);border:1px solid var(--line)}
.knobval{font-size:1.5rem;font-weight:800}
.kbtns{display:flex;gap:6px;margin-top:6px}
footer{color:var(--mut);font-size:.78rem;margin-top:18px;text-align:center}
footer a{color:var(--cyan)}
</style></head>
<body><div class="wrap">
<header class="top">
<div class="mark">M</div>
<div><h1>MeshCore <span class="thin">Scanner</span></h1>
<div class="tag">Receive-only MeshCore scanner &middot; LilyGO T-LoRa Dual &middot; never transmits</div></div>
<div class="protos"><span class="proto off" title="Not running"><svg viewBox="0 0 24 24" aria-hidden="true"><polyline points="4,18 8,6 12,14 16,6 20,18" fill="none" stroke="currentColor" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/><circle cx="4" cy="18" r="1.9" fill="currentColor"/><circle cx="8" cy="6" r="1.9" fill="currentColor"/><circle cx="12" cy="14" r="1.9" fill="currentColor"/><circle cx="16" cy="6" r="1.9" fill="currentColor"/><circle cx="20" cy="18" r="1.9" fill="currentColor"/></svg>MESHTASTIC</span><span class="proto on" title="Running protocol"><svg viewBox="0 0 24 24" aria-hidden="true"><g stroke="currentColor" stroke-width="1.6"><line x1="12" y1="12" x2="12" y2="4"/><line x1="12" y1="12" x2="19" y2="8"/><line x1="12" y1="12" x2="19" y2="16"/><line x1="12" y1="12" x2="12" y2="20"/><line x1="12" y1="12" x2="5" y2="16"/><line x1="12" y1="12" x2="5" y2="8"/></g><circle cx="12" cy="4" r="1.9" fill="currentColor"/><circle cx="19" cy="8" r="1.9" fill="currentColor"/><circle cx="19" cy="16" r="1.9" fill="currentColor"/><circle cx="12" cy="20" r="1.9" fill="currentColor"/><circle cx="5" cy="16" r="1.9" fill="currentColor"/><circle cx="5" cy="8" r="1.9" fill="currentColor"/><circle cx="12" cy="12" r="2.4" fill="currentColor"/></svg>MESHCORE</span></div>
<div class="pills">
<span class="pill" id="wifiPill">WiFi &mdash;</span>
<span class="pill">Uptime <b id="upV">&mdash;</b></span>
<span class="pill">Heap <b id="heapV">&mdash;</b> <b id="heapP"></b></span>
<span class="pill">Seen <b id="seenV">&mdash;</b></span>
</div>
</header>
<div class="grid">
<section class="card">
<div class="cardhead"><h2 id="pn1">Radio 1</h2><span class="freq" id="pf1">&mdash;</span></div>
<div class="kpis">
<div class="kpi"><div class="num" id="rx1">&ndash;</div><div class="lab">Received</div></div>
<div class="kpi"><div class="num cyan" id="er1">&ndash;</div><div class="lab">Errors</div></div>
<div class="kpi"><div class="num" id="nw1">&ndash;</div><div class="lab">New</div></div>
<div class="kpi"><div class="num" id="dp1">&ndash;</div><div class="lab">Duplicates</div></div>
</div>
<div class="meter"><div class="row"><span class="name">Noise floor</span><span class="val" id="nf1">&mdash;</span></div><div class="bar"><i id="nfb1"></i></div></div>
<div class="nfgraph"><canvas id="nfg1"></canvas><div class="nfbtns" id="nfbtns1"><span class="lab2">History</span><button data-h="1">1h</button><button data-h="6">6h</button><button data-h="12">12h</button><button data-h="24" class="on">24h</button></div></div>
<div class="meter"><div class="row"><span class="name">Channel utilisation</span><span class="val" id="ut1">&mdash;</span></div><div class="bar"><i id="utb1"></i></div></div>
<p class="last" id="lp1">Last packet: &mdash;</p>
<p class="ex" id="ex1"></p>
<div id="pt1"></div>
</section>
<section class="card">
<div class="cardhead"><h2 id="pn2">Radio 2</h2><span class="freq" id="pf2">&mdash;</span></div>
<div class="kpis">
<div class="kpi"><div class="num" id="rx2">&ndash;</div><div class="lab">Received</div></div>
<div class="kpi"><div class="num cyan" id="er2">&ndash;</div><div class="lab">Errors</div></div>
<div class="kpi"><div class="num" id="nw2">&ndash;</div><div class="lab">New</div></div>
<div class="kpi"><div class="num" id="dp2">&ndash;</div><div class="lab">Duplicates</div></div>
</div>
<div class="meter"><div class="row"><span class="name">Noise floor</span><span class="val" id="nf2">&mdash;</span></div><div class="bar"><i id="nfb2"></i></div></div>
<div class="nfgraph"><canvas id="nfg2"></canvas><div class="nfbtns" id="nfbtns2"><span class="lab2">History</span><button data-h="1">1h</button><button data-h="6">6h</button><button data-h="12">12h</button><button data-h="24" class="on">24h</button></div></div>
<div class="meter"><div class="row"><span class="name">Channel utilisation</span><span class="val" id="ut2">&mdash;</span></div><div class="bar"><i id="utb2"></i></div></div>
<p class="last" id="lp2">Last packet: &mdash;</p>
<p class="ex" id="ex2"></p>
<div id="pt2"></div>
</section>
<section class="card termcard">
<div class="cardhead"><h2><span class="dot"></span>Live Traffic</h2><span class="freq" style="font-size:.78rem;letter-spacing:.16em">ADVERTS + PUBLIC CHANNEL, DECODED</span><button id="chimbtn" class="btn ghost" style="padding:5px 12px;font-size:.78rem">CHIME: OFF</button></div>
<div id="term"><div id="tlines" class="line"></div><div class="line"><span style="color:#2E9E57">meshcore-scanner@tlora-dual:~$</span> <span class="cursor"></span></div></div>
<div id="termgrip" title="Drag to resize the terminal"><span></span></div>
</section>
<section class="card termcard">
<div class="cardhead"><h2>Settings</h2><span class="freq" id="lockstate" style="font-size:.78rem;letter-spacing:.16em">LOCKED</span></div>
<div id="lockview">
<p class="ex" style="margin-bottom:12px">The stats above are open on the LAN. Changing which profiles each radio scans, the dwell/hold timing or the code itself needs the settings code.</p>
<div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap">
<input id="pin" type="password" inputmode="numeric" autocomplete="off" maxlength="4" placeholder="&bull;&bull;&bull;&bull;" class="pinbox">
<button id="unlockbtn" class="btn">Unlock settings</button>
<span id="lockmsg" class="ex"></span>
</div>
</div>
<div id="setview" style="display:none">
<div class="setgrid">
<div class="setside">
<h3 id="settitle1">Radio 1</h3>
<label class="flab">Profiles to scan</label>
<div id="cb1"></div>
</div>
<div class="setside">
<h3 id="settitle2">Radio 2</h3>
<label class="flab">Profiles to scan</label>
<div id="cb2"></div>
</div>
</div>
<div style="margin-top:14px;display:flex;gap:14px;align-items:flex-end;flex-wrap:wrap">
<div><label class="flab">Dwell (s)</label><input id="dwell" type="number" min="3" max="30" class="pinbox" style="letter-spacing:0;width:84px"></div>
<div><label class="flab">Hold (s)</label><input id="hold" type="number" min="30" max="900" class="pinbox" style="letter-spacing:0;width:84px"></div>
<div><label class="flab">Max hold (s)</label><input id="maxhold" type="number" min="30" max="1800" class="pinbox" style="letter-spacing:0;width:84px"></div>
</div>
<p class="ex" style="margin-top:10px">Each radio cycles its checked profiles, dwelling on each, and parks when it hears a valid packet: every further packet refreshes the hold, up to the max hold. Changes apply live &mdash; no reboot.</p>
<div style="margin-top:16px">
<label class="flab">Your presets &mdash; name one to define it, blank the name to remove it</label>
<div id="curows"></div>
<p class="ex">Frequency 800&ndash;1000 MHz &middot; SF 5&ndash;12 &middot; CR 4/5&ndash;4/8. After saving a new preset, reload the page to tick it in the scan lists above.</p>
</div>
<div style="margin-top:18px;display:flex;gap:10px;align-items:center;flex-wrap:wrap">
<label class="flab" style="margin:0">New code (optional)</label>
<input id="newpin" type="password" inputmode="numeric" autocomplete="off" maxlength="4" placeholder="4 digits" class="pinbox" style="letter-spacing:.2em">
<button id="savebtn" class="btn lime">Save</button>
<button id="lockbtn" class="btn ghost">Lock</button>
<span id="savemsg" class="ex"></span>
</div>
<p class="ex" style="margin-top:10px">Saving stores everything to NVS and applies it live. Each radio needs at least one profile checked.</p>
</div>
</section>
<section class="card termcard">
<div class="cardhead"><h2>Firmware Update</h2><span class="freq" style="font-size:.78rem;letter-spacing:.16em">OVER-THE-AIR</span></div>
<div id="uplock"><p class="ex">Unlock Settings above to update the firmware. An update writes the idle app slot and reboots the board; WiFi and scan settings all survive. Use the app-only file (the one ending in -app.bin) from the release page &mdash; not the factory image.</p></div>
<div id="upview" style="display:none">
<p class="ex" style="margin-bottom:10px">Running: <b id="upinfo">&mdash;</b></p>
<div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap">
<input id="upfile" type="file" accept=".bin" class="pinbox" style="letter-spacing:0">
<button id="upbtn" class="btn lime">Upload &amp; reboot</button>
<span id="upmsg" class="ex"></span>
</div>
<div class="bar" style="margin-top:12px;display:none" id="upbarwrap"><i id="upbar"></i></div>
<p class="ex" style="margin-top:10px">The image is verified before the boot slot switches &mdash; a bad or interrupted upload leaves the running firmware untouched. The serial cable remains the recovery path.</p>
<div style="margin-top:8px;display:flex;gap:10px;align-items:center;flex-wrap:wrap" id="revrow">
<button id="revbtn" class="btn ghost">Revert to the other slot</button>
<span id="revmsg" class="ex"></span>
</div>
<div style="margin-top:14px;border-top:1px solid #24457F;padding-top:12px">
<p class="ex" style="margin-bottom:10px">Protocol switch: <b id="swinfo">&mdash;</b></p>
<div style="display:flex;gap:10px;align-items:center;flex-wrap:wrap">
<button id="swbtn" class="btn lime">Switch</button>
<span id="swmsg" class="ex"></span>
</div>
<p class="ex" style="margin-top:10px">The other firmware lives in the other app slot on this board, so switching needs no internet, no NAS and no files at hand. Marketplace downloads install straight into that slot; if an update overwrites it, just download the toy again. Manual route: <a href="/flash" style="color:var(--cyan)">flash an app image directly</a> (unlock first).</p>
</div>
</div>
</section>
</div>
<section class="card">
<div class="cardhead"><h2>Marketplace</h2><span class="freq" style="font-size:.78rem;letter-spacing:.16em">MESHTOYS</span></div>
<div id="mplock"><p class="ex">Unlock Settings above to browse the MeshToys catalog. Downloads are verified (size, SHA-256, identity marker, image structure) and written straight into the idle app slot; Switch boots it.</p></div>
<div id="mpview" style="display:none">
<p class="ex" id="mpinfo">Catalog not loaded yet.</p>
<div id="mptoys"></div>
<div class="row" style="margin-top:10px"><button id="mprefresh" class="btn">Refresh catalog</button><span id="mpmsg" class="ex"></span></div>
<div id="mpbarwrap" style="display:none;height:8px;background:var(--line);border-radius:4px;margin-top:8px"><div id="mpbar" style="height:100%;width:0%;background:var(--lime);border-radius:4px"></div></div>
</div>
</section>
<footer>Stats open on the LAN &middot; settings code-protected &middot; firmware rev <span id="revV">&mdash;</span> &middot; JSON at <a href="/json">/json</a> &middot; Designed by Chad Ringström 2026</footer>
</div>
<script>
var upBase=0, upSec=0, lastJson=null, chimeOn=localStorage.getItem("chime")==="1", lastLogText="";
function $(i){return document.getElementById(i)}
function fmtUp(s){var d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60),x=s%60;return d+"d "+("0"+h).slice(-2)+":"+("0"+m).slice(-2)+":"+("0"+x).slice(-2)}
setInterval(function(){ if(upBase){ upSec++; $("upV").textContent=fmtUp(upBase+upSec);} },1000);
function beep(){ try{ var ctx=beep.ctx||(beep.ctx=new (window.AudioContext||window.webkitAudioContext)());
  var t=ctx.currentTime; [1318.5,1760].forEach(function(f,i){ var o=ctx.createOscillator(),g=ctx.createGain();
  o.frequency.value=f; o.type="sine"; g.gain.setValueAtTime(0.0001,t+i*0.13); g.gain.exponentialRampToValueAtTime(0.12,t+i*0.13+0.02);
  g.gain.exponentialRampToValueAtTime(0.0001,t+i*0.13+0.16); o.connect(g); g.connect(ctx.destination); o.start(t+i*0.13); o.stop(t+i*0.13+0.18); }); }catch(e){} }
function setChimeBtn(){ $("chimbtn").textContent="CHIME: "+(chimeOn?"ON":"OFF"); }
$("chimbtn").onclick=function(){ chimeOn=!chimeOn; localStorage.setItem("chime",chimeOn?"1":"0"); setChimeBtn(); if(chimeOn) beep(); };
function fmtAgo(a){ if(a<0) return "never"; if(a<60) return a+"s ago"; if(a<3600) return Math.floor(a/60)+"m ago"; return Math.floor(a/3600)+"h ago"; }
function fillSide(n,sd){
  var cp=lastJson.settings.profiles[sd.profileIdx];
  $("pn"+n).textContent="Radio "+n+" \u2014 "+sd.profile;
  $("pf"+n).textContent=(sd.holding?("HOLDING \u00B7 "+Math.floor(sd.holdLeft/60)+":"+("0"+(sd.holdLeft%60)).slice(-2)+" left"):"SCANNING")+" \u00B7 "+cp.freq.toFixed(3)+" MHz \u00B7 BW "+cp.bw+" \u00B7 SF"+cp.sf+" \u00B7 CR 4/"+cp.cr;
  $("rx"+n).textContent=sd.rx; $("nw"+n).textContent=sd.new; $("dp"+n).textContent=sd.dup;
  $("er"+n).textContent=sd.parseFail+sd.crcFail;
  $("nf"+n).textContent=sd.noise.toFixed(1)+" dBm";
  $("nfb"+n).style.width=Math.max(0,Math.min(100,(sd.noise+130)/70*100))+"%";
  $("ut"+n).textContent=sd.util.toFixed(1)+"%";
  $("utb"+n).style.width=Math.min(100,sd.util)+"%";
  $("lp"+n).textContent="Last packet: "+(sd.last?sd.last:"none yet");
  $("ex"+n).textContent="Parsed "+sd.parsed+" \u00B7 Parse fail "+sd.parseFail+" \u00B7 CRC fail "+sd.crcFail;
  var rows="<table style=\"width:100%;border-collapse:collapse;font-size:.85rem;margin-top:6px\">";
  sd.profiles.forEach(function(ps,i){ var pr=lastJson.settings.profiles[i]; var cur=i===sd.profileIdx; if(pr.custom&&!pr.defined) return;
    rows+="<tr style=\""+(cur?"color:var(--lime);font-weight:700":"color:var(--mut)")+"\"><td>"+(cur?"\u25B8 ":"")+pr.name+"</td><td>"+pr.freq.toFixed(3)+" \u00B7 BW "+pr.bw+" \u00B7 SF"+pr.sf+" \u00B7 CR 4/"+pr.cr+"</td><td style=\"text-align:right\">"+ps.count+" heard</td><td style=\"text-align:right\">"+fmtAgo(ps.ago)+(ps.count?(" \u00B7 "+ps.rssi+" dBm / "+ps.snr):"")+"</td></tr>"; });
  $("pt"+n).innerHTML=rows+"</table>";
  $("settitle"+n).textContent="Radio "+n;
}
var cbBuilt=false;
function applySettings(j){
  var locked=j.settings.locked;
  $("lockstate").textContent=locked?"LOCKED":"UNLOCKED";
  $("lockview").style.display=locked?"":"none";
  $("setview").style.display=locked?"none":"";
  $("uplock").style.display=locked?"":"none";
  $("upview").style.display=locked?"none":"";
  $("mplock").style.display=locked?"":"none";
  $("mpview").style.display=locked?"none":"";
  if(!locked){
    if(!cbBuilt){ cbBuilt=true;
      [1,2].forEach(function(n){ var box=$("cb"+n); j.settings.profiles.forEach(function(pr,i){ if(pr.custom&&!pr.defined) return; var lab=document.createElement("label"); lab.style.cssText="display:block;margin:6px 0;color:var(--ink)"; var c=document.createElement("input"); c.type="checkbox"; c.id="cb"+n+"_"+i; c.checked=!!((n===1?j.settings.mask1:j.settings.mask2)&(1<<i)); lab.appendChild(c); lab.appendChild(document.createTextNode(" "+pr.name+" \u2014 "+pr.freq.toFixed(3)+" MHz \u00B7 BW "+pr.bw+" \u00B7 SF"+pr.sf+" \u00B7 CR 4/"+pr.cr)); box.appendChild(lab); }); });
      $("dwell").value=j.settings.dwell; $("hold").value=j.settings.hold; $("maxhold").value=j.settings.maxhold;
      var cu=$("curows"); j.settings.profiles.forEach(function(pr,i){ if(!pr.custom) return; var s2=i-4;
        var row=document.createElement("div"); row.style.cssText="display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin:6px 0";
        var cap=document.createElement("span"); cap.textContent="Preset "+(s2+1); cap.style.cssText="color:var(--mut);min-width:52px"; row.appendChild(cap);
        var isty="background:var(--panel2);border:1px solid var(--line);border-radius:8px;color:var(--ink);padding:7px 9px";
        var nm=document.createElement("input"); nm.id="cu"+s2+"n"; nm.maxLength=15; nm.placeholder="Name"; nm.value=pr.defined?pr.name:""; nm.style.cssText=isty+";flex:1;min-width:110px"; row.appendChild(nm);
        var fq=document.createElement("input"); fq.id="cu"+s2+"f"; fq.type="number"; fq.step="0.001"; fq.min="800"; fq.max="1000"; fq.placeholder="MHz"; fq.value=pr.defined?pr.freq:""; fq.style.cssText=isty+";width:96px"; row.appendChild(fq);
        var bw=document.createElement("select"); bw.id="cu"+s2+"b"; bw.style.cssText=isty;
        [7.8,10.4,15.6,20.8,31.25,41.7,62.5,125,250,500].forEach(function(v){ var o=document.createElement("option"); o.value=v; o.textContent="BW "+v; if(pr.defined&&Math.abs(pr.bw-v)<0.01) o.selected=true; bw.appendChild(o); });
        row.appendChild(bw);
        var sf=document.createElement("input"); sf.id="cu"+s2+"s"; sf.type="number"; sf.min="5"; sf.max="12"; sf.placeholder="SF"; sf.value=pr.defined?pr.sf:"7"; sf.style.cssText=isty+";width:64px"; row.appendChild(sf);
        var cr=document.createElement("input"); cr.id="cu"+s2+"c"; cr.type="number"; cr.min="5"; cr.max="8"; cr.placeholder="CR"; cr.value=pr.defined?pr.cr:"5"; cr.style.cssText=isty+";width:64px"; row.appendChild(cr);
        cu.appendChild(row); });
    }
    $("upinfo").textContent="rev "+j.rev+" \u00B7 slot "+j.ota.slot+(j.ota.otherValid?" \u00B7 previous firmware available in the other slot":" \u00B7 no fallback in the other slot");
    $("revrow").style.display=j.ota.otherValid?"":"none";
  }
}
function poll(){
  fetch("/json").then(function(r){return r.json()}).then(function(j){
    lastJson=j; upBase=j.uptimeSec; upSec=0; $("upV").textContent=fmtUp(j.uptimeSec);
    $("revV").textContent=j.rev;
    $("wifiPill").textContent=j.wifi.ip?("WiFi "+j.wifi.ssid+" \u00B7 "+j.wifi.ip+" \u00B7 "+j.wifi.rssi+" dBm"):"WiFi \u2014";
    $("heapV").textContent=Math.round(j.freeHeap/1024)+" KB";
    var pct=j.heapTotal?Math.round(j.freeHeap*100/j.heapTotal):0;
    var hp=$("heapP"); hp.textContent="("+pct+"% free)"; hp.style.color=pct>=40?"var(--lime)":pct>=20?"#ffb02e":"#ff5a5a";
    $("seenV").textContent=j.seen+"/256";
    fillSide(1,j.radios[0]); fillSide(2,j.radios[1]);
    applySettings(j); renderPartner(j);
  }).catch(function(){});
}
function pollLog(){
  fetch("/log").then(function(r){return r.text()}).then(function(t){
    var el=$("term"); var nearBottom=el.scrollTop+el.clientHeight>=el.scrollHeight-40;
    if(lastLogText && t!==lastLogText && chimeOn){
      var oldLines=lastLogText.split("\n").length, newLines=t.split("\n");
      for(var i=oldLines-1;i<newLines.length;i++){ var L=newLines[i]||"";
        if(L.indexOf("->")<0 && (L.indexOf("PUBLIC:")>=0 || L.indexOf(" ADV ")>=0)){ beep(); break; } }
    }
    lastLogText=t;
    $("tlines").textContent=t.replace(/\n+$/,"");
    if(nearBottom) el.scrollTop=el.scrollHeight;
  }).catch(function(){});
}
let mpTimer=null;
async function mpPost(u,o){ const r=await fetch(u,{method:"POST",headers:{"Content-Type":"application/x-www-form-urlencoded"},body:new URLSearchParams(o).toString()}); return r.json(); }
var mpAutoId=null;
async function loadToys(){ try{ const j=await (await fetch("/toys")).json(); renderToys(j); const dl=j.download||{}; if(mpAutoId && dl.state==="done" && dl.id===mpAutoId){ mpAutoId=null; $("mpmsg").textContent="Update installed - switching..."; doSwitch("mpmsg"); } else if(mpAutoId && dl.state==="error"){ mpAutoId=null; } }catch(e){} }
function renderToys(j){
  const info=$("mpinfo"), box=$("mptoys"); if(!info||!box) return;
  if(j.error) info.textContent="Catalog: "+j.error;
  else if(j.fetched) info.textContent="Catalog from the MeshToys repo"+(j.updated?(" (updated "+j.updated+")"):"")+". Downloads verify against the catalog and write straight into the idle app slot; boot the result with Switch to Image in the Firmware card.";
  else info.textContent="No catalog cached yet - tap Refresh catalog (needs internet).";
  const dl=j.download||{state:"idle"};
  const busy=(dl.state==="start"||dl.state==="stream");
  box.innerHTML="";
  (j.toys||[]).forEach(function(t){
    const d=document.createElement("div");
    d.style.cssText="border:1px solid var(--line);border-radius:10px;padding:10px 12px;margin-top:8px";
    const h=document.createElement("div");
    const nm=document.createElement("b"); nm.textContent=t.name; h.appendChild(nm);
    const vr=document.createElement("span"); vr.className="ex"; vr.textContent=" v"+t.version+" \u00B7 "+(t.size/1024).toFixed(0)+" KB"; h.appendChild(vr);
    const st=document.createElement("span"); st.style.cssText="float:right;font-weight:700";
    if(t.status==="running"){ st.textContent="Running now"; st.style.color="var(--lime)"; if(t.update) st.textContent="Running now \u00B7 update v"+t.version; }
    else if(t.status==="installed"){ st.textContent="In the other slot (rev "+t.installedRev+")"+(t.update?" \u00B7 update v"+t.version:""); st.style.color="var(--cyan)"; }
    else { st.textContent="Not installed"; st.style.color="var(--mut)"; }
    h.appendChild(st); d.appendChild(h);
    const ds=document.createElement("p"); ds.className="ex"; ds.textContent=t.desc; d.appendChild(ds);
    const b=document.createElement("button"); b.className="btn"; b.textContent=(t.status==="running"&&t.update)?("Update to v"+t.version):((t.status==="installed"&&t.update)?"Download update":"Download");
    b.disabled=busy;
    b.onclick=function(){ if(t.status==="running"&&t.update) updToy(t.id); else dlToy(t.id); };
    d.appendChild(b);
    if(t.status==="installed"){ const lb=document.createElement("button"); lb.className="btn lime"; lb.textContent="Launch"; lb.style.marginLeft="8px"; lb.disabled=busy; lb.onclick=function(){ if(!confirm("Launch "+t.name+" v"+t.installedRev+"? The board reboots into it; this firmware stays in its slot as the way back.")) return; withEscrow().then(function(ok){ if(!ok){ $("mpmsg").textContent="WiFi credentials are needed so the launched firmware can come back online."; return; } $("mpmsg").textContent="Launching "+t.name+"..."; doSwitch("mpmsg"); }); }; d.appendChild(lb); }
    box.appendChild(d);
  });
  const bw=$("mpbarwrap"), bar=$("mpbar");
  if(busy){ bw.style.display=""; const pct=dl.total?Math.floor(100*dl.received/dl.total):0; bar.style.width=pct+"%"; $("mpmsg").textContent="Downloading "+(dl.id||"")+" \u2026 "+pct+"%"; if(!mpTimer) mpTimer=setInterval(loadToys,2000); }
  else { bw.style.display="none"; if(mpTimer){ clearInterval(mpTimer); mpTimer=null; }
    if(dl.state==="error") $("mpmsg").textContent="Download failed: "+(dl.error||"unknown");
    else if(dl.state==="done") $("mpmsg").textContent="Downloaded, verified and installed in the other slot \u2014 its Launch button boots it."; }
}
async function dlToy(id){ $("mpmsg").textContent="Starting download\u2026"; try{ const r=await mpPost("/toy-download",{id:id}); if(r.ok){ if(!mpTimer) mpTimer=setInterval(loadToys,2000); loadToys(); } else $("mpmsg").textContent=r.error||"Could not start the download."; }catch(e){ $("mpmsg").textContent="Request failed."; } }
async function updToy(id){ if(!(await withEscrow())){ $("mpmsg").textContent="WiFi credentials are needed so the updated firmware can come back online."; return; } mpAutoId=id; dlToy(id); }
$("mprefresh").onclick=async function(){ $("mpmsg").textContent="Fetching catalog\u2026"; try{ const r=await mpPost("/toys-refresh",{}); if(r.ok){ $("mpmsg").textContent="Catalog refreshed."; loadToys(); } else $("mpmsg").textContent=r.error||"Refresh failed."; }catch(e){ $("mpmsg").textContent="Request failed - the device did not answer. Try again."; } };
loadToys();
poll(); pollLog(); setChimeBtn(); setInterval(poll,5000); setInterval(pollLog,2500);
$("unlockbtn").onclick=function(){
  mpPost("/unlock",{pin:$("pin").value}).then(function(j){
    $("lockmsg").textContent=j.ok?"Unlocked.":(j.error||"wrong code"); if(j.ok) poll();
  });
};
$("pin").onkeydown=function(e){ if(e.key==="Enter") $("unlockbtn").click(); };
$("lockbtn").onclick=function(){ document.cookie="mpauth=; Max-Age=0; Path=/"; poll(); };
$("savebtn").onclick=function(){
  var m=function(n){ var v=0; lastJson.settings.profiles.forEach(function(pr,i){ var e=$("cb"+n+"_"+i); if(e&&e.checked) v|=(1<<i); }); return v; };
  var o={mask1:m(1),mask2:m(2),dwell:$("dwell").value,hold:$("hold").value,maxhold:$("maxhold").value,newpin:$("newpin").value};
  for(var s3=0;s3<4;s3++){ o["cu"+s3+"n"]=$("cu"+s3+"n").value; o["cu"+s3+"f"]=$("cu"+s3+"f").value; o["cu"+s3+"b"]=$("cu"+s3+"b").value; o["cu"+s3+"s"]=$("cu"+s3+"s").value; o["cu"+s3+"c"]=$("cu"+s3+"c").value; }
  mpPost("/settings",o).then(function(j){
    $("savemsg").textContent=j.ok?"Saved \u2014 applied live.":(j.error||"save failed");
  }).catch(function(){ $("savemsg").textContent="Save request failed."; });
};
var PARTNER_NAME="A Multipass station";
var mpEscrow=false;
async function withEscrow(){ if(mpEscrow) return true; var sd=prompt("WiFi network name (SSID) for the firmware you are switching to - saved on the board so it can come back online:"); if(!sd) return false; var pw=prompt("WiFi password for "+sd+":")||""; try{ const r=await mpPost("/escrow",{ssid:sd,pass:pw}); if(r.ok){ mpEscrow=true; return true; } }catch(e){} return false; }
function renderPartner(j){
  var p=j.partner||{}; var txt;
  if(p.slotPartner) txt=PARTNER_NAME+" rev "+p.slotRev+" is in the other slot \u2014 switching is just a boot flip.";
  else if(p.slotValid) txt="The other slot holds a valid firmware (an older build with no marker) \u2014 switching will boot it.";
  else txt="Nothing bootable in the other slot yet - a Marketplace download or the manual flash page puts a firmware there.";
  var si=$("swinfo"); if(si) si.textContent=txt;
  var sb=$("swbtn"); if(sb){ sb.textContent="Switch to Image"; sb.disabled=!(p.slotPartner||p.slotValid); }
  mpEscrow=!!j.escrow;
}
function sigNow(cb){ fetch("/json").then(function(r){ return r.json(); }).then(function(j){ cb(j?((j.toy||j.station||"")+"/"+(j.rev||"")):"", j?(j.uptimeSec||0):-1); }).catch(function(){ cb("",-1); }); }
function verdict(el,sig0,up0){
  var t0=Date.now(), down=false, tries=0;
  var iv=setInterval(function(){
    tries++;
    fetch("/json").then(function(r){ return r.json(); }).then(function(j){
      var sig=(j.toy||j.station||"")+"/"+(j.rev||""), el2=Math.round((Date.now()-t0)/1000);
      if(sig!==sig0 || (up0>=0 && j.uptimeSec<up0) || (down && j.uptimeSec<el2+20)){
        clearInterval(iv);
        var nm=(j.station||j.toy||"the other firmware")+" rev "+(j.rev||"?"), cd=3;
        $(el).textContent="Switched \u2014 now running "+nm+". Reloading in "+cd+"\u2026";
        var iv2=setInterval(function(){ cd--; if(cd<=0){ clearInterval(iv2); location.reload(); } else $(el).textContent="Switched \u2014 now running "+nm+". Reloading in "+cd+"\u2026"; },1000);
      }
      else if(tries>=12){ clearInterval(iv); $(el).textContent="Still on this firmware \u2014 the switch did not take. Try again."; }
    }).catch(function(){ down=true; if(tries>=16){ clearInterval(iv); $(el).textContent="The device did not come back \u2014 check it on the serial console."; } });
  },1500);
}
function doSwitch(el){
  $(el).textContent="Switching...";
  sigNow(function(sig0,up0){
    fetch("/switch",{method:"POST"}).then(function(r){ return r.text().then(function(t){ return {st:r.status,t:t}; }); }).catch(function(){ return {st:0,t:""}; }).then(function(res){
      if(res.st===403){ $(el).textContent="Switch refused - settings are locked. Unlock first."; return; }
      if(res.st>=400){ var m="Switch failed (HTTP "+res.st+")."; try{ m=JSON.parse(res.t).error||m; }catch(e){} $(el).textContent=m; return; }
      $(el).textContent="Switch sent - waiting for the device to come back...";
      verdict(el,sig0,up0);
    });
  });
}
$("swbtn").onclick=function(){
  if(!confirm("Switch to the image in the other slot? It reboots into the other firmware; this one stays in its slot as the way back.")) return;
  withEscrow().then(function(ok){
    if(!ok){ $("swmsg").textContent="WiFi credentials are needed so the other firmware can come back online."; return; }
    doSwitch("swmsg");
  });
};


$("upbtn").onclick=function(){
  var f=$("upfile").files[0]; if(!f){ $("upmsg").textContent="Choose a .bin first."; return; }
  if(!/-app\.bin$/.test(f.name) && !confirm("That is not an -app.bin image. A factory image wipes identity & settings. Continue?")) return;
  var fd=new FormData(); fd.append("firmware",f);
  var xhr=new XMLHttpRequest(); xhr.open("POST","/update");
  $("upbarwrap").style.display="";
  xhr.upload.onprogress=function(e){ if(e.lengthComputable) $("upbar").style.width=Math.round(e.loaded*100/e.total)+"%"; };
  xhr.onload=function(){ $("upmsg").textContent=xhr.status==200?"Uploaded \u2014 rebooting into the new firmware\u2026":"Upload failed ("+xhr.status+")."; };
  xhr.onerror=function(){ $("upmsg").textContent="Upload error."; };
  xhr.send(fd);
};
$("revbtn").onclick=function(){
  if(!confirm("Reboot into the previous firmware in the other slot?")) return;
  $("revmsg").textContent="Switching slots\u2026";
  sigNow(function(sig0,up0){
    fetch("/revert",{method:"POST"}).then(function(r){ return r.text().then(function(t){ return {st:r.status,t:t}; }); }).catch(function(){ return {st:0,t:""}; }).then(function(res){
      if(res.st>=400){ var m="Revert failed (HTTP "+res.st+")."; try{ m=JSON.parse(res.t).error||m; }catch(e){} $("revmsg").textContent=m; return; }
      $("revmsg").textContent="Switch sent \u2014 waiting for the device to come back\u2026";
      verdict("revmsg",sig0,up0);
    });
  });
};

var nfData=null, nfHours=[24,24];
function drawNoise(){
  if(!nfData) return;
  [["nfg1",nfData.r1,0,"#A9D92B"],["nfg2",nfData.r2,1,"#2BB7C6"]].forEach(function(cfg){
    var cv=$(cfg[0]); var dpr=window.devicePixelRatio||1;
    var W=cv.clientWidth, H=cv.clientHeight||64; if(!W) return;
    cv.width=W*dpr; cv.height=H*dpr;
    var ctx=cv.getContext("2d"); ctx.scale(dpr,dpr); ctx.clearRect(0,0,W,H);
    var data=cfg[1].slice(-nfHours[cfg[2]]*60), lo=-130, hi=-55;
    ctx.strokeStyle="rgba(255,255,255,0.10)"; ctx.beginPath();
    for(var g=0; g<=3; g++){ var y=H*(g/3); ctx.moveTo(0,y); ctx.lineTo(W,y); } ctx.stroke();
    ctx.strokeStyle=cfg[3]; ctx.lineWidth=1.3; ctx.beginPath(); var started=false;
    for(var i=0;i<data.length;i++){ var v=data[i]; if(v<=-128) continue;
      var x=i/(data.length-1)*W, y=H-(v-lo)/(hi-lo)*H;
      if(!started){ ctx.moveTo(x,y); started=true; } else ctx.lineTo(x,y); }
    ctx.stroke();
  });
}
function fetchNoise(){
  fetch("/noise?n=1440").then(function(r){return r.json()}).then(function(j){ nfData=j; drawNoise(); }).catch(function(){});
}
[1,2].forEach(function(n){
  document.querySelectorAll("#nfbtns"+n+" button").forEach(function(b){
    b.onclick=function(){ document.querySelectorAll("#nfbtns"+n+" button").forEach(function(x){x.classList.remove("on")});
      b.classList.add("on"); nfHours[n-1]=parseInt(b.dataset.h); drawNoise(); };
  });
});
fetchNoise(); setInterval(fetchNoise,60000); window.addEventListener("resize",drawNoise);
(function(){
  var term=$("term"), grip=$("termgrip"), h=parseInt(localStorage.getItem("termh")||"0");
  if(h) term.style.height=h+"px";
  var dragY=0, startH=0;
  grip.addEventListener("pointerdown",function(e){ dragY=e.clientY; startH=term.clientHeight; grip.setPointerCapture(e.pointerId); });
  grip.addEventListener("pointermove",function(e){ if(dragY){ var nh=Math.max(140,Math.min(760,startH+e.clientY-dragY)); term.style.height=nh+"px"; localStorage.setItem("termh",nh); }});
  grip.addEventListener("pointerup",function(){ dragY=0; });
})();
</script>

</body></html>)HTML";

static void handleRoot()
{
  webServer.send_P(200, "text/html", PAGE);
}
static void startWeb()
{
  const char *hdrs[] = {"Cookie"};
  webServer.collectHeaders(hdrs, 1);
  webServer.on("/", HTTP_GET, handleRoot);
  webServer.on("/json", HTTP_GET, handleJson);
  webServer.on("/log", HTTP_GET, handleLog);
  webServer.on("/noise", HTTP_GET, handleNoise);
  webServer.on("/unlock", HTTP_POST, handleUnlock);
  webServer.on("/settings", HTTP_POST, handleSettings);
  webServer.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  webServer.on("/revert", HTTP_POST, handleRevert);
  webServer.on("/escrow", HTTP_POST, handleEscrow);
  webServer.on("/flash", HTTP_GET, handleFlashPage);
  webServer.on("/flash-upload", HTTP_POST, handleFlashUploadDone,
               handleFlashUploadData);
  webServer.on("/switch", HTTP_POST, handleSwitch);
  webServer.on("/toys", handleToys);
  webServer.on("/toys-refresh", HTTP_POST, handleToysRefresh);
  webServer.on("/toy-download", HTTP_POST, handleToyDownload);
  webServer.begin();
  Serial.println(F("web dashboard up: http://meshtoy.local"));
}

void setup()
{
  Serial.begin(115200);
  Serial.println(kProtoMarker);
  if (SPIFFS.begin(true))
    Serial.println(F("SPIFFS mounted"));
  else
    Serial.println(F("SPIFFS mount FAILED"));
  delay(300);
  Serial.println();
  Serial.print(F("MeshToy-Scanner-MC v"));
  Serial.println(F(FW_REV));
  Serial.println(F("Receive-only MeshCore scanner. NEVER transmits."));
  loadSettings();
  adoptWifiCreds();
  // Improv: announce state at boot (ESP Web Tools listens ~10 s
  // after install). No credentials -> ready now; with credentials,
  // improvService() announces provisioned once connected, or ready
  // after 8 s if the saved network does not come up.
  if (wifiSsid.length() == 0)
    improvSendState(0x02);
  else {
    improvBootPending = true;
    improvBootDeadlineMs = millis() + 8000;
  }

  led.begin();
  led.setBrightness(48);
  led.clear();
  led.show();
  ledQueueEvent(led.Color(255, 255, 255), 1); // boot: LED alive

  pinMode(SW1_TX, OUTPUT);
  pinMode(SW1_RX, OUTPUT);
  pinMode(SW2_TX, OUTPUT);
  femRx1();
  femRx2();

  radioSPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI);

  char lbl1[64], lbl2[64];
  snprintf(lbl1, sizeof(lbl1), "R1 %s (%.3f / %.1f / SF%u)", sideCfg[0].preset,
           sideCfg[0].freqMHz, sideCfg[0].bwKhz, sideCfg[0].sf);
  snprintf(lbl2, sizeof(lbl2), "R2 %s (%.3f / %.1f / SF%u)", sideCfg[1].preset,
           sideCfg[1].freqMHz, sideCfg[1].bwKhz, sideCfg[1].sf);
  bool ok1 = beginRadio(radio1, sideCfg[0], lbl1);
  bool ok2 = beginRadio(radio2, sideCfg[1], lbl2);
  if (ok1) {
    radio1.setPacketReceivedAction(onRx1);
    startRx(radio1, femRx1, "R1");
  }
  if (ok2) {
    radio2.setPacketReceivedAction(onRx2);
    startRx(radio2, femRx2, "R2");
  }
  printHelp();
  if (wifiSsid.length()) {
    Serial.print(F("WiFi: connecting to "));
    Serial.println(wifiSsid);
    wifiStartAttempt();
  } else {
    Serial.println(F("WiFi: not configured - press 'w' to set it up"));
  }
  lastStatsMs = millis();
}

void loop()
{
  ledService();
  dlService();
  wifiService();
  noiseService();
  scanService();
  if (rebootDueMs && (int32_t)(millis() - rebootDueMs) >= 0)
    ESP.restart();
  if (flag1) {
    flag1 = false;
    if (listen1)
      handleRx(radio1, sideCfg[0], c1, "R1");
    startRx(radio1, femRx1, "R1");
  }
  if (flag2) {
    flag2 = false;
    if (listen2)
      handleRx(radio2, sideCfg[1], c2, "R2");
    startRx(radio2, femRx2, "R2");
  }

  improvService();
  // Drain RX through the Improv parser; non-Improv bytes reach the
  // command/'w'-prompt handler unchanged. Budget keeps a serial
  // flood from starving the radios.
  for (int budget = 128; budget > 0 && Serial.available(); budget--)
    improvFeed((uint8_t)Serial.read());

  if (millis() - lastStatsMs >= 30000) {
    lastStatsMs = millis();
    printStats();
  }
}
