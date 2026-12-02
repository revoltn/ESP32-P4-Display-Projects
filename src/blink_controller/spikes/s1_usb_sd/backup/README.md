# Flash backup of the 10.1" board, taken before the S1 spike

`flash_dump_10in_before_s1.bin` is a full read of the board's 16 MB flash on 2026-11-21, taken
before any blink_controller firmware was flashed. It holds the bedside_clock build that ran on the
board at the time, including its settings in NVS. It is gitignored (`flash_dump*`): it can contain
stored Wi-Fi credentials and keys, so it never leaves this PC.

| Item | Value |
|---|---|
| Board | Guition JC8012P4A1C 10.1", ESP32-P4 rev v1.3, MAC e8:f6:0a:xx:xx:xx, COM4 |
| Size | 16777216 bytes |
| SHA256 | `cfc4981cf8bc369c5caf643b5f6639dbc54d1429fb8819af97c4ba5809023d4a` |
| Partition table in the image | nvs 0xb000, phy_init 0x11000, factory 0x20000 (8 MB), model 0x820000 (4 MB), coredump 0xc20000 |

The ESP32-C6 Wi-Fi coprocessor has its own flash and is not part of this image.

## Restore

From the repository root, with ESP-IDF's environment loaded (`& $env:USERPROFILE\esp\esp-idf\export.ps1`):

```
python -m esptool --chip esp32p4 -p COM4 -b 921600 write_flash 0 src/blink_controller/spikes/s1_usb_sd/backup/flash_dump_10in_before_s1.bin
```

This writes the whole flash back, bootloader and partition table included, so it undoes any spike
firmware completely.
