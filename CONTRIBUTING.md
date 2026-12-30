# Contributing to ESP32 Metronome

Contributions, hardware notes, timing measurements, and bug fixes are welcome.

## Setup

1. Fork the repository and clone your fork into an ASCII-only path (e.g. `~/esp32-metronome` or `C:\esp_work\esp32-metronome`).
2. Keep `sdkconfig.defaults` and `.clangd` clean; do not commit generated `build/` or `sdkconfig` files.
3. Target **ESP-IDF v6.1.x** on `esp32` (DOIT ESP32 DevKit V1, 30-pin).

## Coding & Hardware Guidelines

- Keep ISRs minimal (`IRAM_ATTR`, no logging or blocking calls; communicate via FreeRTOS queues).
- Use `esp_timer` / hardware timers for beat scheduling instead of `vTaskDelay` loops.
- Document pin changes and electrical notes (resistors, flyback diodes, ADC1 attenuation, pull-ups) in your PR description.
- Verify compilation (`idf.py build`) and check `clangd` diagnostics before opening a PR.

## Pull Requests

- Keep changes focused on one feature, fix, or hardware stage.
- Include serial logs or logic-analyzer observations when modifying timing, debouncing, or audio output.

