# IoT-AGH — leśny czujnik akustyczny

Prototyp baterycznego systemu do wykrywania przejazdów pojazdów spalinowych, takich jak quady i motocykle crossowe, na terenach leśnych. Czujnik analizuje dźwięk lokalnie i przesyła informację o wykrytym zdarzeniu, nie surowe nagranie audio.

## Jak działa system

1. Mikrofon MEMS INMP441 rejestruje dźwięk otoczenia.
2. Mikrokontroler Seeed XIAO ESP32-S3 analizuje sygnał, wykorzystując filtrację oraz cechy sygnału i jego widma, by wykrywać dźwięki pojazdów.
3. Moduł drgań 801S ma wspierać wybudzanie urządzenia, a pomiar napięcia baterii pozwala monitorować jej stan.
4. Po wykryciu zdarzenia węzeł przesyła komunikat przez LoRa 868 MHz do bramki Pycom LoPy.
5. Bramka przekazuje dane przez Wi-Fi i MQTT do ThingsBoard, gdzie można przeglądać zdarzenia i alarmy.

## Główne elementy

- **Węzeł czujnika:** Seeed XIAO ESP32-S3, mikrofon INMP441, moduł drgań 801S i moduł LoRa Wio-SX1262.
- **Bramka:** Pycom LoPy odbierający komunikaty LoRa i przekazujący je do serwera.
- **Wizualizacja:** ThingsBoard — podgląd danych i alarmy.

## Struktura repozytorium

- `node_xiao_arduino/` — firmware węzła czujnika.
- `receiver_lopy/` — oprogramowanie bramki.
- `docs/` — dokumentacja projektu.

## Status projektu

System jest prototypem wymagającym dalszych testów i strojenia. Testy terenowe nie potwierdziły niezawodnego działania modułu drgań jako sposobu wybudzania przy przejazdach z odległości. Skuteczność detekcji akustycznej również wymaga dalszej weryfikacji.
