# ESP32 Metronome (ESP-IDF)

Minimal metronome firmware for the **DOIT ESP32 DevKit V1 (30-pin)** built with ESP-IDF and FreeRTOS.

## Features

- Passive buzzer driven through a transistor switch (`GPIO 25`, `LEDC` PWM) with accent and beat frequencies
- Separate beat and accent LEDs (`GPIO 2`, `GPIO 26`)
- Tempo control via a potentiometer on `ADC1` (`GPIO 34`, `ADC_CHANNEL_6`, averaged in a task)
- Start/Stop button (`GPIO 27`) and time-signature cycling button (`GPIO 14`) using an ISR-to-queue event pipeline and software debouncing
- Periodic `esp_timer` beat scheduling decoupled from logging and ADC polling

## Hardware Wiring

- **Buzzer driver:** `GPIO 25` -> `1 kOhm` resistor -> `2N3904` base; emitter to `GND`; collector through the passive buzzer to supply (with a flyback diode if inductive)
- **Beat LED:** `GPIO 2` -> `220-330 Ohm` resistor -> LED anode, cathode to `GND`
- **Accent LED:** `GPIO 26` -> `220-330 Ohm` resistor -> LED anode, cathode to `GND`
- **Potentiometer:** outer legs to `3.3 V` and `GND`, wiper to `GPIO 34` (`ADC1_CH6`)
- **Buttons:** `GPIO 27` (Start/Stop) and `GPIO 14` (meter) wired to `GND` with internal pull-ups enabled

## Roadmap

1. **Stage 1 — Breadboard MVP (current):** Passive piezo via `2N3904` + `LEDC`, two LEDs, `ADC1` potentiometer, two debounced buttons, `esp_timer` beat loop, serial logs only.
2. **Stage 2 — Timing & Controls Polish:** Replace noisy pot jumps with hysteresis/EMA filtering or a rotary encoder, add tap-tempo calculation from queue timestamps, and capture `LEDC` vs. button edge jitter with a 24 MHz logic analyzer.
3. **Stage 3 — OLED UI (I2C):** Add an SSD1306 display on a dedicated low-priority UI task rendering BPM, meter (`2/4`, `3/4`, `4/4`, subdivisions), beat indicator, and run/stop state without blocking `metronome_task`.
4. **Stage 4 — Amplified Speaker Audio:** Replace the piezo click with an I2S DAC/amp (e.g., `MAX98357A` + speaker) or clean analog line stage, playing short PCM woodblock/rimshot samples and separate accent transients from a DMA/audio task.
5. **Stage 5 — Poly-Meter, Presets & Enclosure:** Support subdivisions/polyrhythms, NVS preset storage, battery/power-rail monitoring, and a final PCB/panel enclosure.

## Build & Flash

Run from an ASCII-only path on a host with ESP-IDF v6.1.x exported:

```bash
idf.py set-target esp32
idf.py build
idf.py -p COMx flash monitor 
