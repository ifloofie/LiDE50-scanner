# LiDE50 Scan

A portable scanning app for the **Canon CanoScan LiDE 50** on 64-bit Windows 10 and 11.
The scanner driver is built into the program, so there is no driver package to install:
download, unzip, run.

| Light | Dark |
|---|---|
| ![LiDE50 Scan in light mode](docs/screenshot-light.png) | ![LiDE50 Scan in dark mode](docs/screenshot-dark.png) |

## Why this exists

Canon's last driver for the LiDE 50 (`lide50vst7133a`) is a 32-bit Windows XP/Vista
driver. 64-bit Windows can't load it, and Canon no longer updates it. LiDE50 Scan works
the way VueScan does: it talks to the scanner's Genesys GL841 chip directly over USB. It
uses the open-source LiDE 50 support from the [SANE](http://www.sane-project.org/)
project, reduced to this one scanner.

On first use, the app asks Windows once for permission and assigns Windows' own built-in
**WinUSB** driver to the scanner. No third-party driver is installed.

## Features

- Preview of the whole glass, then drag on it to choose what to scan. There are also
  page and photo size presets, plus automatic page detection.
- Color, grayscale and black & white, at 75 to 2400 dpi.
- The scan appears live, line by line, as it comes in.
- Adjustments update live and can still be changed after scanning: brightness,
  contrast, saturation, midtones, sharpness, noise reduction, black & white threshold,
  auto levels, invert, rotate and mirror.
- Multiple scans in one session, which you can reorder.
- Saves as **PDF, Word (.docx), PNG, JPEG, TIFF and BMP**, with multi-page PDF, Word
  and TIFF.
- The scanner's own buttons start a scan.
- Optional LiDE 60 settings (**⋯ → Try LiDE 60 settings**) for a LiDE 50 that grinds or gives
  stretched scans: the near-identical LiDE 60's sensor timing and gentler motor settings.
- A glass-style interface with light and dark mode.
- Fully portable: settings and calibration are stored next to the exe.
- Problems are explained in plain language with numbered steps to fix them, a
  one-click fix where there is one, and "Copy details" for bug reports.
- An activity log (`LiDE50Scan-log.txt`) next to the exe, with crash reports.
  Run `LiDE50Scan.exe --log` for a full USB trace.

The full user guide is in [README.txt](README.txt). If something goes wrong, the
**[troubleshooting guide](TROUBLESHOOTING.md)** shows each common problem with pictures. It's also in the
download as `Troubleshooting.html` and opens from the app's **⋯ → Troubleshooting guide**.

## Download

Get `LiDE50Scan-<version>-portable-win64.zip` from the
[Releases](../../releases) page. Unzip it and run `LiDE50Scan.exe`.

## Building

LiDE50 Scan is cross-compiled from Linux with MinGW-w64. On Ubuntu 24.04:

```sh
sudo apt install g++-mingw-w64-x86-64-posix gcc-mingw-w64-x86-64-posix autoconf automake libtool

# clone with --recursive: libusb is a submodule linked to the official repository
git clone --recursive https://github.com/ifloofie/LiDE50-scanner.git
cd LiDE50-scanner
# (already cloned without --recursive? run: git submodule update --init)

# static libusb
cd third_party/libusb
./bootstrap.sh
./configure --host=x86_64-w64-mingw32 --enable-static --disable-shared --prefix=$PWD/../../deps
make && make install
cd ../..

make core app        # produces dist/LiDE50Scan.exe
```

The result is a single statically linked exe. It depends only on DLLs that ship with
Windows. See [BUILDING.txt](BUILDING.txt) for the source layout.

GitHub's **Download ZIP** button leaves out submodules, so it won't include libusb. To
build, use `git clone --recursive`, or use the complete source archive
(`LiDE50Scan-source.zip`) inside each [release](../../releases) download.

### Testing without a scanner

- `LiDE50Scan.exe --simulate` runs the whole app against a virtual LiDE 50 that scans
  a test page.
- `LiDE50Scan.exe --fake-usb` runs the real-hardware driver code against a built-in
  fake GL841 chip.

## Project layout

| Path | Contents |
|---|---|
| `app/` | Windows app: user interface (Direct2D), scanner engine, image adjustments, file writers, WinUSB setup, logging |
| `app/ui/` | Drawing layer and glass widget toolkit |
| `core/genesys/` | SANE 1.2.1 genesys backend, reduced to the GL841 / Canon LiDE 50. Five files differ from SANE 1.2.1 (`genesys.cpp`, `low.cpp`, `tables_model.cpp`, `device.h`, `error.h`); each lists its changes with dates in its header. The other chips' `.cpp` files are left out. |
| `core/shim/` | Windows replacements for SANE's USB, configuration and debug helpers (libusb/WinUSB) |
| `third_party/libusb/` | libusb 1.0.30 (submodule linked to the official repository) |
| `tests/` | Tests for the file writers, image adjustments and save progress (`make test`, runs on the build machine) |
| `docs/troubleshooting/` | Pictures for [TROUBLESHOOTING.md](TROUBLESHOOTING.md); `art.py` draws the illustrations, `build_html.py` makes `Troubleshooting.html` (`make guide`) |
| `third_party/` | miniz and stb_image_write |

## Credits

LiDE50 Scan is built on these open-source projects:

| Project | Version | Used for | License |
|---|---|---|---|
| [SANE backends](https://gitlab.com/sane-project/backends) ([sane-project.org](http://www.sane-project.org/)) | [1.2.1](https://gitlab.com/sane-project/backends/-/tree/1.2.1/backend/genesys) | The scanner driver: the `genesys` backend's GL841 / Canon LiDE 50 support. **Modified:** reduced to this one scanner, adapted to Windows, and the LED calibration made safe (the changed files carry dated notices; see `core/`). | GPL-2.0-or-later |
| [libusb](https://github.com/libusb/libusb) | [v1.0.30](https://github.com/libusb/libusb/releases/tag/v1.0.30) | USB communication with the scanner through Windows' WinUSB driver. Included unmodified as a submodule. | LGPL-2.1-or-later |
| [miniz](https://github.com/richgel999/miniz) | [3.0.2](https://github.com/richgel999/miniz/releases/tag/3.0.2) | Compression for PNG, PDF and Word (.docx) files. Single-file amalgamated build, unmodified. | MIT |
| [stb](https://github.com/nothings/stb) | [stb_image_write v1.16](https://github.com/nothings/stb/blob/master/stb_image_write.h) | JPEG and BMP encoding. Unmodified. | Public domain / MIT |

Background:

- [Canon's original LiDE 50 driver](https://sg.canon/en/support/0900313105) (version 7.1.3.3a) is
  32-bit only for Windows XP/Vista/2000 and can't load on 64-bit Windows. That's why this
  project exists. None of Canon's code is used.

## License

LiDE50 Scan is free software under the **GNU General Public License v2 or later**
(see [COPYING](COPYING)), because it contains code from the SANE genesys backend. The
third-party components keep their own licenses, listed under [Credits](#credits).

Canon and CanoScan are trademarks of Canon Inc. This project is not affiliated with or
endorsed by Canon.
