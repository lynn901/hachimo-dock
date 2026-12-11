# app_dock_ui

Portable ESP-GSP 1.5.1 UI controller and scene (`ui/main.json`) for HachimoDock
on ESP-Mosaico.

- Runs identically in PC `sim_bridge` (`host/`) and on ESP32-S31 (`480x480`
  RGB565 R60 display).
- Owns 5 screens (`PET`, `FOCUS`, `MUYU`, `PC`, `ASK`), Westie puppy animation
  state machine, and interactive `APPROVAL NEEDED` overlay modal.
- Free of FreeRTOS/ESP-IDF device headers; hardware and RPC layers drive it
  through `include/app_dock_ui.h`.
