# MeshCore Scanner — a MeshToys toy

**Rev 0.1.6** · Toy id `meshcore-scanner` · Marker `meshtoy:meshcore-scanner rev:0.1.6`

A **receive-only** MeshCore scanning listener for the LilyGO
T-LoRa Dual (ESP32-PICO-D4 + two LR1121 radios), forked from
MultiPassRelayStation-MC 0.9.0 with everything that transmits
removed — no bridging, no repeating, no adverts, no web messaging,
no MQTT, no Ed25519 identity. The source contains no transmit call
at all. Check the MeshCore profiles you want to watch; each radio
hops between its own list, decodes adverts and Public-channel
traffic into a live terminal, and parks on a busy profile for a
few minutes before resuming the scan.

Firmware project: [firmware/](firmware/) (PlatformIO, `pio run`).

**Get the board:** [T-LoRa Dual at LilyGO](https://www.lilygo.cc/3cbm9h) — *affiliate link: buying through it supports this project at no extra cost to you.*

**Board docs:** [LilyGO T-LoRa Dual wiki](https://wiki.lilygo.cc/products/t-lora-series/t-lora-dual/) — official pinout, specs, and schematic.

<!-- TODO screenshot: docs/images/dashboard-28-stop-checklist.png
     Exact shot: dashboard at http://meshtoy.local, Settings unlocked,
     showing the per-radio profile checklists with the full 28-stop
     list (24 built-in profiles, plus any defined user presets),
     a few profiles checked per radio and differing between radios,
     and the live state lines (SCANNING/HOLD) on both radio cards.
     No SSID, LAN IP, or settings code in frame. -->
![Dashboard: per-radio checklists covering all 28 scan stops](docs/images/dashboard-28-stop-checklist.png)

## Deliverables

| File | What |
|---|---|
| `meshcore-scanner-v0.1.6-app.bin` | App image (1,285,360 B) — OTA / /flash / marketplace installs |
| `meshcore-scanner-v0.1.6.bin` | Factory image (1,350,896 B) — serial first install / recovery, web flasher |

SHA-256:
- app: `35a2272822ed8761c3f6951cd510e5e174b05d3e72aa5e79ac30a827fc5ce7f7`
- factory: `102dd9d68182d6d1a5e1e7ab4c7fe859abeaa64989a788ee2bb99571194ede92`

Partition profile `tlora-dual-1280` — identical to the Multipass
stations, so the MeshToys switcher works across all of them.

## Scanning behaviour

**28 scan stops:** 24 built-in profiles plus 4 user-defined
preset slots. The built-ins fold in the MeshCore community preset
list — 27 named presets deduped to one stop per identical set of
air parameters (aliases share a stop, since a listener can't hear
path-hash conventions or region scopes) — alongside the original
Canada / NEO CR8 / SCARCS / Private Fast stops.

| Profile | Freq (MHz) | BW (kHz) | SF | CR |
|---|---|---|---|---|
| Canada (incl. USA) | 910.525 | 62.5 | 7 | 4/5 |
| NEO CR8 | 910.525 | 62.5 | 7 | 4/8 |
| SCARCS | 909.000 | 62.5 | 7 | 4/5 |
| Private Fast | 918.000 | 250 | 7 | 4/5 |
| Australia | 915.800 | 250 | 10 | 4/5 |
| Australia (Narrow) | 916.575 | 62.5 | 7 | 4/7 |
| Australia (Mid) | 915.075 | 125 | 9 | 4/5 |
| Australia: SA, WA / Brazil | 923.125 | 62.5 | 8 | 4/8 |
| Australia: QLD | 923.125 | 62.5 | 8 | 4/5 |
| Costa Rica | 910.525 | 125 | 11 | 4/5 |
| EU/UK (Narrow) / Switzerland / Limburg | 869.618 | 62.5 | 8 | 4/8 |
| EU/UK (Deprecated) | 869.525 | 250 | 11 | 4/5 |
| Czech Republic (Narrow) | 869.432 | 62.5 | 7 | 4/5 |
| EU 433MHz (Long Range) | 433.650 | 250 | 11 | 4/5 |
| EU 433MHz (Narrow) | 433.650 | 62.5 | 8 | 4/8 |
| Hungary / Netherlands / Slovakia | 869.618 | 62.5 | 7 | 4/5 |
| New Zealand (Narrow) | 917.375 | 62.5 | 7 | 4/5 |
| New Zealand (Gisborne) | 917.375 | 250 | 11 | 4/5 |
| Portugal 433 | 433.375 | 62.5 | 9 | 4/6 |
| Portugal 868 | 869.618 | 62.5 | 7 | 4/6 |
| Thailand | 921.000 | 62.5 | 7 | 4/5 |
| USA - Southern California | 927.875 | 62.5 | 7 | 4/5 |
| Vietnam (Narrow) | 920.250 | 62.5 | 8 | 4/5 |
| Vietnam (Deprecated) | 920.250 | 250 | 11 | 4/5 |

**433 / 868 MHz stops are safe to scan:** this firmware is
receive-only and never transmits, so listening on the EU 433 and
868/869 MHz presets can't put energy into the wrong band. The
board's antennas are 915 MHz parts, though — expect reduced
sensitivity (antenna mismatch) on the 433 MHz stops especially,
and somewhat less on 868.

**User presets:** four extra slots in the Settings card — name
one and give it a frequency (800–1000 MHz), bandwidth, SF (5–12)
and CR (4/5–4/8) and it joins the profile table as a first-class
stop (persisted in NVS, tickable per radio after a page reload).
Blank the name to remove it; removing one a radio is using drops
it from that radio's list and moves the radio on.

- **Two radios, two scan lists.** Each radio has its own checked
  list of profiles and scans independently — one radio holding on
  a busy profile never stops the other scanning. Defaults:
  Radio 1 = Canada + Private Fast, Radio 2 = Canada + NEO CR8 +
  SCARCS.
- **Dwell:** 8 s per profile while scanning (settings range 3–30 s).
- **Hold:** any valid received packet parks the radio on the
  current profile for 180 s (range 30–900 s). Every further
  packet refreshes the hold; a continuous hold is capped at
  600 s (range 30–1800 s) so a busy channel can't pin the radio,
  then scanning resumes.
- **Decode:** adverts (name/type) and Public-channel texts are
  decoded into the live terminal, tagged by radio and profile;
  other packet types land as metadata lines. Per-profile heard
  stats (packets heard, last heard, last RSSI/SNR) show under
  each radio card, with the station package's noise-floor history
  graphs and channel utilisation. Stats and the terminal are
  open on the LAN.

## Dashboard — http://meshtoy.local

- **Radio cards (one per radio):** live state line
  (scanning/holding, current profile), noise floor with history
  graph, channel utilisation, and the profile checklist grid
  with per-profile heard stats.
- **Live Traffic terminal:** decoded adverts and Public-channel
  messages tagged by radio/profile; metadata lines for the rest.
- **Settings card** (4-digit code, default `1234`): the scan-list
  checkboxes, dwell / hold / max-hold seconds, the four user
  presets, optional new code. **Everything applies live; no
  reboot.**
- **Firmware Switch + Marketplace cards:** the MeshToys catalog
  client with verified direct-to-slot downloads (no SPIFFS
  staging), Launch buttons for installed toys, the running-toy
  update callout with one-click Update, and the offline Switch
  to whatever firmware sits in the other app slot. These actions
  need Settings unlocked, and Switch/Update first check the WiFi
  credential escrow (below); the marketplace/flash endpoints
  refuse while locked.

<!-- TODO screenshot: docs/images/terminal-decoding.png
     Exact shot: Live Traffic terminal with decoded lines visible —
     at least one advert (name/type) and one Public-channel text,
     tagged by radio/profile, ideally with a metadata-only line for
     contrast, and a radio card showing HOLD state. Redact/avoid any
     node names, locations, or message text you don't want public;
     no SSID, LAN IP, or settings code in frame. -->
![Live terminal decoding adverts and Public-channel traffic](docs/images/terminal-decoding.png)

All scanner settings and the WiFi credentials live in NVS
namespace **`scannermc`**.

**Credential escrow (MeshToys SPEC §6.7):** on first boot with no
creds of its own, the scanner adopts from the shared `meshtoy`
escrow, then the MeshCore station's namespace, then the
Meshtastic station's, saving into `scannermc`. Once connected it
mirrors its creds into the escrow (once per boot), so whatever
firmware is switched in next can adopt them.

## Serial console (115200 baud)

| Key | Action |
|---|---|
| `1` / `2` / `b` | Listen toggles: Radio 1 only / Radio 2 only / both |
| `s` | Print scan state + counters + per-profile heard counts |
| `c` | Clear the seen-table (dedup) |
| `w` | WiFi setup: scan-and-pick list, or type an SSID (saved only after a successful connect — see below) |
| `h` | Help |

**Improv Wi-Fi serial provisioning** is also accepted on the same
wire (hand-rolled): the MeshToys web flasher's Connect dialog can
scan, provision, and Visit Device. Since 0.1.5 **both** provisioning
paths — Improv and the serial `w` prompt — try the new credentials
first and save them (NVS + escrow) only after a successful connect;
a wrong password restores and reconnects the previous credentials,
and nothing bad is persisted (on first boot, nothing is persisted).
The single-char commands and the `w` prompt keep working alongside
Improv.

## Flash routes

- **First install / recovery:** the MeshToys web flasher at
  [meshtoys.shop/flash.html](https://meshtoys.shop/flash.html)
  (this toy is catalogued there; Improv provisioning runs right
  after flashing), or the factory bin over serial (esptool at
  `0x0`).
- **App updates:** the dashboard **/flash** back-door page
  (settings-code gated) writes an app image straight into the idle
  slot; boot it with **Switch**.
- **Marketplace:** listed in the MeshToys catalog (`toys.json`);
  any MeshToys firmware (stations, companion, scanners,
  repeater+companion) can download, verify and install it over
  the air, fully offline after the download.

## Scope

- **Scan engine:** per-radio profile lists over all 28 stops,
  dwell/hold timers, terminal decode with radio/profile tags,
  per-profile heard stats.
- **Dashboard:** checklist cards, live state, noise/utilisation,
  settings (dwell, hold, max-hold, user presets) behind the PIN.
- **MeshToys citizenship:** marketplace with direct-to-slot
  downloads, running-toy callout, §6.7 credential escrow, §6.8
  /flash page, `meshtoy.local` hostname, offline Switch, Improv +
  serial WiFi provisioning with save-after-connect.

Deliberately not included: transmitting of any kind (no adverts,
no repeating, no identity), private-channel decode,
MQTT/Home Assistant. For Meshtastic traffic there is a sibling
toy, the Meshtastic Scanner.

## Changes in 0.1.6

- Enter submits the PIN unlock in the dashboard.

## Changes in 0.1.5

- **Save-after-connect WiFi provisioning:** credentials from
  either Improv or the serial `w` prompt are tried first and
  saved (NVS + `meshtoy` escrow) only after a successful
  connect. A wrong password restores and reconnects the previous
  credentials; nothing bad is persisted. App 1,285,280 B
  (14,720 B under the 1,300,000 B cap).

## Changes in 0.1.4

- **Terminal line-break fix:** decoded terminal lines no longer
  break/mangle across line boundaries in the dashboard terminal.

## Changes in 0.1.3

- **Community presets:** the MeshCore community preset list joins
  the scan table — 27 named presets deduped by identical air
  parameters (aliases named in the stop), taking the scanner to
  28 stops with the original four profiles and the four user
  slots. Existing checked profiles survive the upgrade (scan
  masks widened, old masks honoured). The 433/868 MHz stops are
  receive-only safe; sensitivity is limited by the 915 MHz
  antennas.
- **Improv Wi-Fi serial provisioning + `w` scan-and-pick:** the
  web flasher's Connect dialog can scan, provision, and Visit
  Device over Improv, and serial `w` scans and lists networks
  (number to pick, typed SSID for hidden networks, empty to
  cancel, password masked).

## Building

PlatformIO project in `firmware/` (single `src/main.cpp`).
RadioLib 7.8.1 is vendored under `firmware/lib/` in the author's
tree and is not redistributed here — place a copy of RadioLib
7.8.1 in `lib/` before building.
