# Kids Music Box

A music box for children based on an ESP32-S3 with camera: hold a QR-code plate in front of it
to start a folder of songs, control it by tapping the box.

| Folder | Content |
|---|---|
| [Source](Source/) | PlatformIO firmware (v0.30) — see [Source/README.md](Source/README.md) for usage, building and flashing |
| [Schematic](Schematic/) | EasyEDA schematic, Gerber files, BOM and pick-and-place of the ESP32-S3-CAM WROOM N8R8 board, schematic v1.2.2 |
| [3D-Files](3D-Files/) | Case v4.1: STEP assembly and STL parts for printing |

License: MIT, see [LICENSE](LICENSE). `Source/lib/quirc` is the quirc QR library by Daniel Beer
under its own license.
