# WUA Packer for Android

A lightweight Android app that packs Wii U game folders (Base Game, Updates, and DLC) into `.wua` archives directly on your Android handheld or phone—no PC required.

## Features
- **Built-in folder browser** — works with both internal storage and microSD cards.
- **Live progress bar & ETA** — shows percentage, GB processed, and estimated time remaining.
- **Safe Cancel button** — stops compression immediately and removes the incomplete `.wua` file without touching your original game.
- **Optional "Delete old files" toggle** — only deletes the source folder after the `.wua` archive finishes successfully.
- **Fast mobile compression** — compiled with `-O3 -flto`, 4 MB read/write buffers, and Zstd level 3.

## How to Use
1. Download the latest `.apk` from the **Releases** section on the right and install it on your Android device.
2. Open the app and grant **All Files Access** when prompted.
3. Tap **Browse** and select the folder containing your Wii U title folders (`titleId_vVersion` format, including base game, updates, and DLC).
4. *(Optional)* Toggle **Delete old files** if you want the app to automatically remove the unpacked folder once finished.
5. Tap **Pack into .WUA** and wait for it to finish. The `.wua` file will be saved right next to your selected folder.

## Credits
- Built with assistance from **Gemini** W's to Neon
- Uses [Exzap/ZArchive](https://github.com/Exzap/ZArchive) for `.wua` archive creation
- Uses [facebook/zstd](https://github.com/facebook/zstd) for Zstandard compression
