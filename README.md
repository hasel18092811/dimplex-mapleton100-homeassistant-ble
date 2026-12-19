# Dimplex Mapleton 100 (Opti-myst) – ESP32 BLE-to-MQTT Bridge for Home Assistant

Lokale, cloud-freie Einbindung eines **Dimplex Mapleton 100 (`MPT100LS` / `FIxxxx<Dimplex>`, Firmware `EP4120`)** in **Home Assistant** über einen **M5Stack Atom Lite (ESP32)** mit **NimBLE 2.x** und **MQTT Auto-Discovery**.

👉 **[Zur vollständigen Schritt-für-Schritt-Dokumentation (Web-Guide)](https://hasel18092811.github.io/dimplex-mapleton100-homeassistant-ble/)**

## Features in Home Assistant
- **Flammeneffekt (`light`):** Ein/Aus + Flammenhöhe (`1–6`) in einer Kachel. Ausschalten schaltet auch eine laufende Heizung sicher mit ab.
- **Kaminheizung (`climate`):** Natives Thermostat (`Aus` / `Heizen`, Zieltemperatur `15–30 °C`, interne Live-Temperatur auf `0,1 °C` genau, Live-Heizstatus `heating` / `idle`).
- **Knistergeräusch (`number`):** Stufen `0–5` (`0x0074`).
- **Sicherheit & Komfort:** Abschalt-Timer, 45s-Aufwärm-Sensor, 120-Minuten-Heizungs-Watchdog, Koexistenz-Schalter (HA, Web-UI & Atom-Taster) zur Freigabe der Original-Fernbedienung sowie **Web-OTA** (`/update`).

## Verifizierte GATT-Register (Mapleton 100)
| Handle | UUID | Funktion |
| :--- | :--- | :--- |
| `0x0012` / `0x0087` | `0x0106` / `0x2002` | Session-Init Handshake |
| `0x0014` | `0x1001` | Heiz-Betriebsmodus (`06 00..` = Aus, `02 00..` = Heizen) |
| `0x0018` & `0x0034` | `0x1003` & `0x1023` | Zieltemperatur (`15–30 °C`, 2 Bytes LE) |
| `0x0040` | `0x4008` | Hauptmodus (`0x00` = Alles Aus, `0x06` = Nur Flamme, `0x01` = Heizen) |
| `0x0042` | `0x4009` | Flammenhöhe (`1–6`) |
| `0x0055` | `0x0008` | Interne Live-Temperatur (`01 <Grad> <Zehntel>`) |
| `0x005F` | `0x4001` | Heizlüfter-Status (Byte 1 == `0x01` aktiv) |
| `0x0074` | `0x4010` | Knistergeräusch (`0–5`) |

> **⚠️ WICHTIGE WARNUNG:** Die Register `0x0048` (Werkszustand `03`) und `0x0069` (Werkszustand `00`) **nicht** überschreiben – falsche Werte aktivieren die interne Heizsperre (*Disable Heat*)!

## Kurzanleitung (Arduino IDE)
1. `secrets.h.example` als `secrets.h` im selben Sketch-Ordner speichern und eigene WLAN-, MQTT- und Kamin-Daten eintragen *(bei führender `0` im Passkey in C++ die führende Null weglassen!)*.
2. In der Arduino IDE unter *Werkzeuge → Partition Scheme* auf **`Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)`** (`min_spiffs.csv`) stellen und einmalig per USB flashen.
3. Künftige Updates bequem im Browser unter `http://<ESP32-IP>/` hochladen.

## Abgrenzung & Hinweis zum Temperatursensor
- **Home-Assistant-First (schlanke Bridge):** Dieses Projekt verzichtet bewusst auf eigene Zeitpläne oder eine komplexe Standalone-Regelung auf dem ESP32 und übergibt alle Automationen, Zeitpläne und Visualisierungen direkt an Home Assistant – über native **`light`**- (Flamme + Höhe) und **`climate`**-Entitäten (Thermostat), Web-OTA sowie direkte Unterstützung für Status-LED und Taster des **M5Stack Atom Lite**.
- **Interner Temperatursensor (`0x0055`):** Der über Handle `0x0055` ausgelesene Wert stammt vom internen Sensor *im* Kamin (nicht von einem freien Raumthermostat). Während des Heizbetriebs steigt dieser Wert spürbar schneller an als die tatsächliche Raumtemperatur und kühlt nach dem Abschalten träge wieder ab – für präzise Raumregelungen empfiehlt sich in Home Assistant ggf. ein externer Raumtemperatursensor.
- **Modell & Firmware:** Getestet und verifiziert auf einem **Dimplex Mapleton 100 (`MPT100LS`, Firmware `EP4120`)**.

## Credits & verwandte Projekte
Dieses Projekt entstand aus eigenen Register-Dumps und Live-Tests am Mapleton 100 und profitiert von der Open-Source-Vorarbeit der Community:

- **[Lammerink/Dimplex-Optimyst-BLE](https://github.com/Lammerink/Dimplex-Optimyst-BLE):** Ursprüngliche BLE-Grundlagen und Session-Handshake (entwickelt für die reine Opti-myst-Kassette `CAS400LNH` ohne Heizung).
- **[JeroenLind/Dimplex-Control](https://github.com/JeroenLind/Dimplex-Control):** Sehr umfangreiche Alternative für die **Dimplex Engine 56/600 (`ENG56-600`, Firmware `EP4120`)** mit eigenem Wochenprogramm, Low-Water-Überwachung (`0x003c`), externer MQTT-Hysterese-Regelung und WiFiManager-Web-App – ideal, wenn du eine eigenständige Steuerung unabhängig von Home Assistant suchst.

## Entstehung
Firmware und Dokumentation wurden auf Basis eigener BLE-Mitschnitte, GATT-Register-Dumps und praktischer Tests am eigenen Kamin mit KI-Unterstützung erstellt und verifiziert. Bitte prüfe den Code vor dem Einsatz an einem elektrischen Heizgerät stets eigenständig.

## Haftungsausschluss / Disclaimer
Inoffizielles Open-Source-Community-Projekt zur lokalen Smart-Home-Steuerung eigener Geräte. Keine Verbindung zu Glen Dimplex. Alle Markennamen gehören ihren jeweiligen Rechteinhabern. Nutzung auf eigene Verantwortung – elektrische Heizgeräte niemals unbeaufsichtigt und stets gemäß den Hersteller-Sicherheitshinweisen betreiben.
