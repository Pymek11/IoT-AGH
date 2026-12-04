# Konfiguracja serwera ThingsBoard

Eksport konfiguracji serwera ThingsBoard używanego w projekcie (ThingsBoard Community Edition 4.2.1,
eksport z 4 grudnia 2026 r.). Pliki pozwalają odtworzyć łańcuch reguł, profile, widżet i pulpit na
nowym serwerze. Opis działania systemu jest w `docs/architecture/lora-thingsboard.md`.

## Zawartość

| Plik | Co zawiera | Import w panelu |
|---|---|---|
| `rule_chain_sensors.json` | łańcuch reguł `Sensors` (zapis danych, stan alarmów w atrybutach, generatory danych demo) | tak |
| `device_profile_sensor.json` | profil urządzenia `Sensor` z regułami alarmów `ATV detected` i `Low battery` | tak |
| `asset_profile_forest_compartment.json` | profil zasobu `Forest compartment` | tak |
| `widget_forest_atv_detections_heatmap.json` | własny widżet mapy cieplnej wykryć (dzień tygodnia × godzina) | tak |
| `dashboard_forest_atv_detection.json` | pulpit `Forest ATV Detection` | tak |
| `assets_forest_compartments.json` | oddziały leśne `Compartment 101` i `Compartment 102` z atrybutami (wielokąt `perimeter`) | nie, dane do ręcznego utworzenia |
| `devices.json` | bramka `lopy` i czujniki z atrybutami położenia | nie, dane do ręcznego utworzenia |

Pliki nie zawierają tokenów dostępu. W łańcuchu reguł tokeny czujników demonstracyjnych zastąpiono
napisami `<TOKEN_SENSOR_5>` i `<TOKEN_SENSOR_6>`. Prawdziwych tokenów nie należy commitować, bo
repozytorium jest publiczne.

## Odtworzenie serwera

Kolejność ma znaczenie, bo profil wskazuje łańcuch reguł, a pulpit korzysta z własnego widżetu.

1. Zaimportuj łańcuch reguł: Rule chains → `+` → Import rule chain → `rule_chain_sensors.json`. Przed
   zapisaniem otwórz oba węzły `Demo heartbeat sensor-5/6`, wybierz jako originator urządzenie
   `sensor-5` lub `sensor-6` i wpisz jego access token w miejsce `<TOKEN_SENSOR_5>` /
   `<TOKEN_SENSOR_6>`. Jeśli czujniki demonstracyjne nie są potrzebne, usuń oba generatory i węzeł
   `Post heartbeat to device API`.
2. Zaimportuj profil urządzenia: Profiles → Device profiles → `+` → Import device profile →
   `device_profile_sensor.json`. Potem edytuj profil i ustaw Default rule chain na `Sensors`.
3. Zaimportuj profil zasobu: Profiles → Asset profiles → `+` → Import asset profile →
   `asset_profile_forest_compartment.json`.
4. Zaimportuj widżet: Resources → Widgets library → Widgets → `+` → Import widget →
   `widget_forest_atv_detections_heatmap.json`.
5. Zaimportuj pulpit: Dashboards → `+` → Import dashboard → `dashboard_forest_atv_detection.json`.
   W ustawieniach aliasów (Entity aliases) popraw alias `Selected sensor`: domyślne urządzenie
   wskazuje identyfikator czujnika ze starego serwera. Żeby pulpit był stroną startową, wybierz go
   w Settings → Home settings.
6. Utwórz bramkę: Entities → Devices → `+`, nazwa `lopy`, etykieta `LoRa gateway`, profil `default`,
   zaznaczone `Is gateway`. Access token z zakładki Credentials wpisz do
   `receiver_lopy/include/secrets.h`.
7. Utwórz oddziały leśne: Entities → Assets → `+`. Dla każdej pozycji z
   `assets_forest_compartments.json` utwórz zasób z profilem `Forest compartment` i dodaj atrybuty
   serwerowe (`perimeter` jako JSON, `notes`, `areaHa`).
8. Czujniki: urządzenie `sensor-<id>` z profilem `Sensor` tworzy bramka po pierwszym pakiecie
   od czujnika. Położenie i opis (`latitude`, `longitude`, `locationName`, `notes`) ustawia się
   w pulpicie, w widoku czujnika (formularz „Sensor info”). Atrybut `inactivityTimeout` (ms) ustawia
   się w zakładce Attributes urządzenia; wartości są w `devices.json`. Czujniki demonstracyjne
   `sensor-5` i `sensor-6` trzeba utworzyć ręcznie (przed krokiem 1, jeśli mają działać generatory).

## Aktualizacja eksportu

Po zmianach na serwerze wyeksportuj zmienione elementy przyciskiem eksportu w panelu (w wierszu na
liście łańcuchów, profili, widżetów lub pulpitów) i podmień pliki. Przed commitem sprawdź, czy
w łańcuchu reguł nie ma prawdziwych tokenów:

```bash
grep -n "token" rule_chain_sensors.json
```
