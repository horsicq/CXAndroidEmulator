# CXAndroidEmulator

Run Dalvik bytecode from DEX and APK files. The GUI displays guest text, log output and supported Android views.

## Run

```sh
CXAndroidEmulator app.apk
```

Use `CXAndroidEmulatorTUI` for the terminal interface or `CXAndroidEmulatorGUI` for the desktop interface. Use `--entry` to choose a Dalvik entry point. The Windows GUI uses the bundled Roboto font.

## Build and package

Keep the required libraries in a sibling `_mylibs/` directory (`cdisasm`, `xxbyte`, `xxemul`, `xxfclib`, `xxwidgets`, `xxdebugscript`, and `xxdebug`). Keep [CXEmulator](https://github.com/horsicq/CXEmulator) beside this checkout. The Linux GUI requires GTK 3 development headers. The maintained checkout uses the sibling XAPKEmul host sources. The GitHub export includes the required host files.

```sh
cmake -S . -B build -DBUILD_TESTING=OFF
cmake --build build --config Release
```

Run `bash packaging/linux.sh` on Linux or `packaging\windows.cmd` on Windows. The archive is written to `release/`.
