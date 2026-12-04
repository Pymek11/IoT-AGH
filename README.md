# IoT-AGH

Prototyp bateryjnego czujnika wykrywającego przejazdy pojazdów spalinowych, takich jak quady i motocykle crossowe, na terenach leśnych. Dźwięk jest analizowany lokalnie, a system przesyła informację o zdarzeniu, nie nagranie audio.

## Jak działa

Mikrofon INMP441 rejestruje dźwięk, a Seeed XIAO ESP32-S3 analizuje go w celu wykrycia przejazdu. Zdarzenie trafia przez LoRa 868 MHz do bramki Pycom LoPy, która przekazuje je przez Wi-Fi i MQTT do ThingsBoard.

## Elementy systemu

- **Czujnik:** Seeed XIAO ESP32-S3, mikrofon INMP441 i moduł LoRa Wio-SX1262.
- **Bramka:** Pycom LoPy odbierający komunikaty LoRa.
- **Podgląd:** ThingsBoard — pulpit i alarmy wykrytych zdarzeń.

Projekt ma charakter prototypowy; skuteczność detekcji i wybudzania urządzenia wymaga dalszych testów i strojenia.
