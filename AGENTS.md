# Projet : app photo RAW (Expo SDK 57 + module natif Camera2/C++)

## Matériel cible

- Xiaomi Redmi Note 14, capteur Samsung ISOCELL HM6, caméra arrière cameraId "0".
- RAW 4000x3000, Bayer GBRG, noir = 64, blanc = 1023, ISO [50 6400].
- Valeurs dynamiques noir/blanc = 0 → NE PAS les utiliser.

## Structure

- `modules/raw-camera` = cœur du projet :
  - Kotlin : `RawCameraModule.kt` (capture rafale 8 images), `RawCameraPreviewView.kt` (aperçu TextureView)
  - C++ `src/main/cpp` → `librawfusion.so` : `raw_fusion.cpp` (fusion), `develop.cpp` (développement), `demosaic_rcd.cpp` (seul dématriçage)
- Interface : `src/app/index.tsx` (un seul écran).
- `android/` est généré : ne le modifier que si c'est demandé.

## Chaîne d'image (ordre obligatoire)

noir/blanc → gains COLOR_CORRECTION_GAINS → dématriçage RCD → matrice COLOR_CORRECTION_TRANSFORM
(lignes de somme 1) → courbe de tons → gamma sRGB → 8 bits → JPEG qualité 95 dans « MonApp ».

## Exposition

- Aperçu et AF/AE : AE automatique.
- Rafale : AE OFF, même ISO, temps = a\*t avec a = max(1.0, min(1.5, 33.0 / t_ms)).

## Build (Windows / PowerShell, pas d'EAS)

```
cd android
.\gradlew app:assembleRelease -x lint -x test --console=plain
```

Installation : `npx expo run:android --variant release --device`.
Ne jamais lancer `expo prebuild --clean` (efface `reactNativeArchitectures=arm64-v8a`).

## Logs (tags existants, à réutiliser)

`RAW_TIMING` (temps en ms), `DEVELOP` (valeurs couleur), `DEMOSAIC_SELFTEST`.

## Règles obligatoires

- Code COMPLET : pas de squelette, pas de TODO, pas de fonction vide, pas de fausse implémentation.
- Ne touche qu'aux fichiers nécessaires. Ne change rien qui n'est pas demandé.
- N'écris jamais d'explication inventée dans les logs ou les commentaires.
- Si une valeur est inconnue, logge-la au lieu de la deviner.
- Build jusqu'à `BUILD SUCCESSFUL`, puis ne modifie plus rien.
- Termine toujours par : fichiers modifiés, dernière ligne du build,
  liste « corrigé / pas corrigé » pour chaque point demandé.
- API Expo : vérifier https://docs.expo.dev/versions/v57.0.0/ (pas de mémoire).
- Ajouter un paquet : `npx expo install <paquet>`.

## Objectifs de vitesse (plus tard)

Dématriçage < 200 ms, développement < 300 ms (threads, LUT pour le gamma).
