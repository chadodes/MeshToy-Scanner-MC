# MeshToy-Scanner-MC — receive-only MeshCore scanner toy (v0.1.1)

A MeshToys toy for the LilyGO T-LoRa Dual: a **receive-only MeshCore
scanner**, forked from MultiPassRelayStation-MC 0.9.0 with everything
that transmits removed — no bridging, no repeating, no adverts, no
web messaging, no MQTT, no Ed25519 identity. The source contains no
transmit call at all.

Toy id `meshcore-scanner`, marker `meshtoy:meshcore-scanner rev:0.1.1`,
type `scanner`, NVS namespace `scannermc`, partition profile
`tlora-dual-1280`. Dashboard at http://meshtoy.local (192.168.0.218 on
Chad's LAN), settings behind the 4-digit code (default 1234).

**Get the board:** [T-LoRa Dual at LilyGO](https://www.lilygo.cc/3cbm9h) — *affiliate link: buying through it supports this project at no extra cost to you.*

**Board docs:** [LilyGO T-LoRa Dual wiki](https://wiki.lilygo.cc/products/t-lora-series/t-lora-dual/) — official pinout, specs, and schematic.

## Scanning

Each radio has its own checklist of profiles to scan (Settings card,
live-applied, no reboot):

| # | Profile | Freq | BW | SF | CR |
|---|---------|------|----|----|----|
| 0 | Canada | 910.525 MHz | 62.5 | 7 | 5 |
| 1 | NEO CR8 | 910.525 MHz | 62.5 | 7 | 8 |
| 2 | SCARCS | 909.000 MHz | 62.5 | 7 | 5 |
| 3 | Private Fast | 918.000 MHz | 250 | 7 | 5 |

(Canada/Manitoba/Edmonton share identical air parameters — a listener
can't hear path-hash conventions, so they collapse into one stop.)

**User presets (v0.1.1):** four extra slots in the Settings card —
name one and give it a frequency (800–1000 MHz), bandwidth, SF (5–12)
and CR (4/5–4/8) and it joins the profile table as a first-class stop
(persisted in NVS, tickable per radio after a page reload). Blank the
name to remove it; removing one a radio is using drops it from that
radio's list and moves the radio on.

Defaults: R1 scans Canada + Private Fast, R2 scans Canada + NEO CR8 +
SCARCS. Dwell 8 s per stop (3–30). On any valid packet the radio
**holds**: 180 s (30–900), refreshed by every further packet, capped
at a 600 s max hold (30–1800) so a busy channel can't pin the radio.

The terminal decodes adverts (name/type) and Public channel texts;
other packet types land as metadata lines. Per-profile heard stats
(count, last heard, RSSI/SNR) show under each radio card, with the
station package's noise-floor history graphs and channel utilisation.

## MeshToys citizenship

Marketplace with direct-to-slot downloads (no SPIFFS staging),
Launch buttons, the §6.9 running-toy update callout, WiFi credential
escrow (§6.7 — adopts its own creds, then the escrow, then the MC
station's, then the MT station's), /flash page (§6.8), meshtoy.local.

## Files

- `meshcore-scanner-v0.1.1-app.bin` — app image (1,277,648 B;
  SHA-256 93c235fb7edda914b7b24f8826edd3c8db5859a5231f88f4c813c122f5d42f74)
- `meshcore-scanner-v0.1.1.bin` — factory image for the web flasher
  (1,343,184 B; SHA-256 194fb3206ec5622f33daf2a5a9784d09f5be39e43dfc9ba25d9534c48af7937d)
- `firmware/` — the PlatformIO project (single src/main.cpp)

