# Dimplex Mapleton 100 (Opti-myst) – ESP32 BLE-to-MQTT Bridge for Home Assistant

Lokale, cloud-freie Einbindung eines **Dimplex Mapleton 100 (`MPT100LS` / `FIxxxx<Dimplex>`)** in **Home Assistant** über einen **M5Stack Atom Lite (ESP32)** mit **NimBLE 2.x** und **MQTT Auto-Discovery**.

👉 **[Zur vollständigen Schritt-für-Schritt-Dokumentation (Web-Guide)](https://<hasel18092811>.github.io/dimplex-mapleton100-homeassistant-ble/)**

## Features in Home Assistant
- **Flammeneffekt (`light`):** Ein/Aus + Flammenhöhe (`1–6`) in einer Kachel. Ausschalten schaltet auch eine laufende Heizung sicher mit ab.
- **Kaminheizung (`climate`):** Natives Thermostat (`Aus` / `Heizen`, Zieltemperatur `15–30 °C`, echte Live-Raumtemperatur auf `0,1 °C` genau, Live-Heizstatus `heating` / `idle`).
- **Knistergeräusch (`number`):** Stufen `0–5` (`0x0074`).
- **Sicherheit & Komfort:** Abschalt-Timer, 45s-Aufwärm-Sensor, 120-Minuten-Heizungs-Watchdog, Koexistenz-Schalter zur Freigabe der Original-Fernbedienung sowie **Web-OTA** (`/update`).

## Verifizierte GATT-Register (Mapleton 100)
| Handle | UUID | Funktion |
| :--- | :--- | :--- |
| `0x0012` / `0x0087` | `0x0106` / `0x2002` | Session-Init Handshake |
| `0x0014` | `0x1001` | Heiz-Betriebsmodus (`06 00..` = Aus, `02 00..` = Heizen) |
| `0x0018` & `0x0034` | `0x1003` & `0x1023` | Zieltemperatur (`15–30 °C`, 2 Bytes LE) |
| `0x0040` | `0x4008` | Hauptmodus (`0x00` = Alles Aus, `0x06` = Nur Flamme, `0x01` = Heizen) |
| `0x0042` | `0x4009` | Flammenhöhe (`1–6`) |
| `0x0055` | `0x0008` | Live-Raumtemperatur (`01 <Grad> <Zehntel>`) |
| `0x005F` | `0x4001` | Heizlüfter-Status (Byte 1 == `0x01` aktiv) |
| `0x0074` | `0x4010` | Knistergeräusch (`0–5`) |

> **⚠️ WICHTIGE WARNUNG:** Die Register `0x0048` (Werkszustand `03`) und `0x0069` (Werkszustand `00`) **nicht** überschreiben – falsche Werte aktivieren die interne Heizsperre (*Disable Heat*)!

## Kurzanleitung
1. `secrets.h.example` zu `secrets.h` kopieren und eigene WLAN-, MQTT- und Kamin-Daten eintragen (bei führender `0` im Passkey in C++ die führende Null weglassen!).
2. Partitionstabelle auf **`min_spiffs.csv`** (2× 1,9 MB App mit OTA) stellen und einmalig per USB flashen.
3. Künftige Updates bequem im Browser unter `http://<ESP32-IP>/` hochladen.

## Haftungsausschluss / Disclaimer
Inoffizielles Open-Source-Community-Projekt zur lokalen Smart-Home-Steuerung eigener Geräte. Keine Verbindung zu Glen Dimplex. Nutzung auf eigene Verantwortung – Heizgeräte niemals unbeaufsichtigt und stets gemäß den Hersteller-Sicherheitshinweisen betreiben.
