# L042 CD Player

ESP32-S3 / ESP-IDF project for a USB optical-disc audio player.

The initial project layer is extracted from `tiny386hen`:

- native ESP32-S3 USB Host Library event task and asynchronous client;
- USB descriptor inspection with mass-storage-interface detection;
- direct Bulk-Only Transport SCSI `INQUIRY` and CD/DVD type detection;
- SCSI/MMC `READ TOC` audio-track parsing and `READ CD` streaming;
- automatic playback of every CD-DA track in TOC order;
- software output volume set to 10% before I2S playback;
- I2S uses MSB/left-justified alignment (selected by microphone A/B test);
- USB producer and I2S consumer run as separate pinned FreeRTOS tasks;
- 48 PSRAM audio blocks provide about 5.1 seconds of read-ahead buffering;
- playback starts after a 24-block (about 2.6 second) prefill;
- new ESP-IDF I2S standard driver (`driver/i2s_std.h`);
- 44.1 kHz, signed 16-bit stereo output suitable for CD audio;

## Wiring

The I2S pins match `tiny386hen/src/esp/main/board_ili9341.h`.

| Signal | ESP32-S3 GPIO |
|---|---:|
| BCLK | 41 |
| WS / LRCLK | 42 |
| DOUT | 40 |
| MCLK | not used |

Use the ESP32-S3 native USB D+/D- port in host mode. The optical drive must
have an adequate external 5 V supply; do not power a desktop USB drive from
the ESP32-S3 board.

## Build

```powershell
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

On boot the project initializes I2S without emitting a test tone, starts USB
Host, and logs the descriptors of the first attached device. A USB
mass-storage interface is reported as a CD-ROM candidate.

## Current boundary

USB Host enumeration, SCSI optical-drive detection, TOC parsing, little-endian
CD-DA sector reading, and I2S playback are implemented. Playback starts
automatically at the first audio track and continues through all audio tracks;
data tracks on mixed-mode discs are skipped.
