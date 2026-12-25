# FPS Bypasser 360 – projekt startowy Geode (Android)

## Ważne
To jest **szkielet moda do kompilacji**, a nie gotowy FPS bypass. Po instalacji potwierdzi załadowanie moda w logu Geode. Nie zmienia pętli gry, limitu FPS ani fizyki. Nie obiecuję 360 FPS na Galaxy A55 (ekran ma maks. 120 Hz).

## Docelowa konfiguracja
- Geometry Dash: 2.2081
- Geode: 5.11.2
- Android: `android64` (Galaxy A55 jest urządzeniem ARM64)

## Pliki
- `mod.json` – metadane moda
- `CMakeLists.txt` – konfiguracja CMake/Geode
- `src/main.cpp` – kod startowy

## Budowanie według oficjalnego Geode SDK
Geode dokumentuje budowanie Android modów przez Android NDK, Geode CLI i binaria SDK:
1. Zainstaluj Geode CLI, CMake, Git, Ninja oraz Android NDK.
2. Ustaw `ANDROID_NDK_ROOT` na katalog NDK.
3. Zainstaluj SDK i binaria:
   ```sh
   geode sdk install
   geode sdk install-binaries -p android64
   ```
4. W katalogu projektu uruchom:
   ```sh
   geode build -p android64
   ```
5. Wynik `.geode` powinien znaleźć się w `build-android64`.

## Instalacja na telefonie
Skopiuj wynikowy plik `.geode` do:
`/storage/emulated/0/Android/media/com.geode.launcher/game/geode/mods/`
Następnie uruchom ponownie Geometry Dash przez Geode.

## Android Code Studio
Możesz otworzyć/edytować pliki projektu w Android Code Studio, jeśli obsługuje CMake/C++. Sam edytor nie wystarczy do kompilacji: wymagane są Geode SDK, Geode CLI, CMake, Ninja i Android NDK. Oficjalna dokumentacja Geode opisuje budowanie Androida z CLI; budowanie bezpośrednio na Androidzie nie jest oficjalnie wspierane i może wymagać dodatkowej konfiguracji.

## Następny etap
Aby zamienić ten szkielet w prawdziwy FPS bypass, trzeba dodać i przetestować hooki do odpowiednich funkcji gry dla dokładnej wersji 2.2081. Nie dodano niezweryfikowanych hooków, które mogłyby powodować crash lub uszkodzić instalację.
