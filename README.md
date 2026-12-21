# CXAndroidEmulator

Run Dalvik bytecode from DEX and APK files. The GUI displays guest text, log output and supported Android views.

## Run

```sh
CXAndroidEmulator app.apk
```

Use `CXAndroidEmulatorTUI` for the terminal interface or `CXAndroidEmulatorGUI` for the desktop interface. Use `--entry` to choose a Dalvik entry point. The Windows GUI uses the bundled Roboto font.

## Build and package

Initialize the pinned dependencies under `dep/`. The Linux GUI requires GTK 3 development headers.

```sh
git submodule update --init --recursive
cmake -S . -B build -DBUILD_TESTING=OFF
cmake --build build --config Release
```

The maintained layout also works with a sibling `_mylibs/` directory and CXEmulator beside this checkout.

The maintained checkout uses the sibling XAPKEmul host sources. The GitHub export includes the required host files.

Run `bash packaging/linux.sh` on Linux or `packaging\windows.cmd` on Windows. The archive is written to `release/`.
