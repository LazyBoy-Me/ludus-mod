# ludus-mod

Mod menu for **Ludus — Merge Arena** (`com.studion.mergearena`) v1.39.5, Unity IL2CPP arm64.

## Layout

- `.github/workflows/dump.yml` — runs Il2CppDumper in Actions on the game files from the `inputs` release and publishes `dump.cs`, `script.json`, `il2cpp.h` to the `dump` release.
- `tools/` — helper scripts used in CI (kept tiny).

## Pipeline

1. `inputs` release: `libil2cpp.so`, `global-metadata.dat` from the 1.39.5 APKS.
2. `dump.yml` (workflow_dispatch): dumps metadata, publishes `dump` release + summary of target classes.
3. `build.yml` (to be added): builds the mod menu overlay APK and publishes to `build` release.
