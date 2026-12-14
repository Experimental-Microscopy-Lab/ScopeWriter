<p align="center">
  <img src="resources/ScopeWriter_Icon.svg" alt="ScopeWriter logo" width="180">
</p>

<h1 align="center">ScopeWriter</h1>

<p align="center">
  <a href="https://github.com/Experimental-Microscopy-Lab/ScopeWriter/actions/workflows/windows-ci.yml"><img src="https://github.com/Experimental-Microscopy-Lab/ScopeWriter/actions/workflows/windows-ci.yml/badge.svg" alt="Compile Check"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-20-blue?style=flat-square" alt="C++20">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-BSD--3--Clause-green?style=flat-square" alt="BSD 3-Clause License"></a>
</p>

**ScopeWriter** is a standalone C++20 library for writing high-throughput microscopy image streams, developed for [ScopeOne](https://github.com/Experimental-Microscopy-Lab/ScopeOne) with no Qt dependency.

ScopeWriter builds on the open standards maintained by the [Open Microscopy Environment (OME)](https://www.openmicroscopy.org/) community, whose work on OME-TIFF and OME-NGFF (OME-Zarr) makes shared bioimaging data possible. We follow those specifications strictly so recordings open reliably in Fiji, Bio-Formats, OMERO, napari, Neuroglancer, and Python analysis tools. It also writes plain TIFF and raw binary for tools that do not read OME metadata.

---

## Formats

| Format | Output | Compression |
| --- | --- | --- |
| OME-TIFF | BigTIFF with OME-XML | Deflate or none |
| OME-Zarr | OME-NGFF 0.5 on Zarr V3 | Zstd or none |
| TIFF | Multi-page BigTIFF with per-frame JSON metadata | Deflate or none |
| Binary | Raw frames with a CSV index | None |

Supports monochrome frames of `UInt8`, `UInt16`, `UInt32`, `Int8`, `Int16`, `Int32`, `Float32`, and `Float64`, TCZP coordinates, physical metadata, unbounded time series, and row strides. A zero stride means tightly packed rows; zero `significantBits` uses the pixel type width. Frames are written in host byte order (little endian).

| Pixel type | OME-XML | Zarr V3 | TIFF |
| --- | --- | --- | --- |
| `UInt8`, `UInt16`, `UInt32` | `uint8`, `uint16`, `uint32` | same | unsigned integer |
| `Int8`, `Int16`, `Int32` | `int8`, `int16`, `int32` | same | signed integer |
| `Float32`, `Float64` | `float`, `double` | `float32`, `float64` | IEEE floating point |

- **Resolution pyramids (OME-Zarr):** Set `zarrPyramidLevels` to the desired level count, or to `0` to halve X and Y until the image fits in one chunk. Each level averages 2x2 blocks (integers round half up) and is listed in `multiscales` with its physical scale for fast viewing in napari and Neuroglancer. The default of `1` writes full resolution only.
- **Multi-position OME-Zarr:** Follows the `bioformats2raw.layout` container specification, with one group per position named by its index and an `OME` group listing the series alongside `METADATA.ome.xml`.

---

## Quick Start

### CMake integration

From source (the parent project provides the same dependencies, for example via `vcpkg.json`):

```cmake
add_subdirectory(ScopeWriter)
target_link_libraries(my_application PRIVATE ScopeWriter::ScopeWriter)
```

From an installed package:

```cmake
find_package(ScopeWriter CONFIG REQUIRED)
target_link_libraries(my_application PRIVATE ScopeWriter::ScopeWriter)
```

### C++ usage

```cpp
#include <scopewriter/ScopeWriter.h>
#include <stdexcept>

scopewriter::WriterSettings settings;
settings.format = scopewriter::Format::OmeTiff;
settings.outputPath = "image.ome.tiff";
settings.width = 512;
settings.height = 512;
settings.pixelType = scopewriter::PixelType::UInt16;

scopewriter::Writer writer;
if (!writer.open(settings))
    throw std::runtime_error(writer.lastError());
if (!writer.append(frame.data(), frame.size() * sizeof(std::uint16_t)))
    throw std::runtime_error(writer.lastError());
if (!writer.close())
    throw std::runtime_error(writer.lastError());
```

See [`ScopeWriter.h`](include/scopewriter/ScopeWriter.h) for the complete API.

---

## Standards Compliance and Validation

To ensure strict compatibility with the wider open-source microscopy ecosystem, CI validates every change with independent readers in [`tests/validate_outputs.py`](tests/validate_outputs.py):

- **OME-XML schema validation:** Verified against the official OME schema using `ome-types`.
- **OME-Zarr validation:** Checked against the OME-NGFF 0.5 models using `ome-zarr-models`, and opened with `ome-zarr-py` (the reader behind napari) to verify axes, resolution levels, and pixels.
- **Pixel round-trip verification:** Confirmed across every format with `tifffile` and `zarr`.
- **Bio-Formats verification:** Every TIFF and OME-TIFF output is opened with Bio-Formats (the reader behind Fiji and OMERO), verifying identical pixel data and unchanged OME-XML metadata (requires Java 11 or newer).

```bash
build/ScopeWriterTests outputs
pip install -r tests/requirements.txt
curl -LO https://downloads.openmicroscopy.org/bio-formats/8.5.0/artifacts/bioformats_package.jar
python tests/validate_outputs.py outputs bioformats_package.jar
```

---

## Build

Requires **CMake 3.23+** and a **C++20** compiler. `libtiff`, `zlib`, `zstd`, and `crc32c` are declared in [`vcpkg.json`](vcpkg.json) and installed automatically when using the vcpkg toolchain.

Windows (PowerShell):

```powershell
cmake -S . -B build "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix install
```

Linux and macOS:

```bash
cmake -S . -B build "-DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix install
```

---

## License

BSD-3-Clause. See [`LICENSE`](LICENSE) for ScopeWriter and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for bundled dependencies and derived code.
