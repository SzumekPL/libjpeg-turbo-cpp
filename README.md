<p align="center">
  <img width="700" src="docs/logo.svg" alt="libjpeg-turbo-cpp: jpeg images for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-f43f5e?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/libjpeg--turbo-3.2.2-fbbf24?style=flat-square" alt="libjpeg-turbo 3.2.2">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 22 lines in C, 3 with libjpeg-turbo-cpp">

**The libjpeg-turbo you know, without the pain of C.**

A small C++17/C++23 wrapper for [libjpeg-turbo](https://github.com/libjpeg-turbo/libjpeg-turbo) 3.2.2 (the TurboJPEG 3 API), the C library that reads and writes JPEG files.

- **Easy:** four functions, images and files in a `std::vector`.
- **Safe:** limits for the size and the number of scans are always on, and every buffer is checked.
- **Clear:** errors are values (`std::expected`), or exceptions with `turbojpeg::orThrow`.
- **Small:** one header, C++17 or C++23.
- **Tested:** more than 37 thousand cases compared with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(libjpeg-turbo-cpp)
target_link_libraries(my_app PRIVATE libjpeg_turbo_cpp::libjpeg_turbo_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(libjpeg_turbo_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE libjpeg_turbo_cpp::libjpeg_turbo_cpp)
```

The install puts `turbojpeg.h`, the library and the two C++17 headers in `libjpeg_turbo_cpp` subfolders, so it does not overwrite the files of a system libjpeg-turbo.

</details>

### Step 2. Use it

```cpp
#include <turbojpeg.hpp>
#include <cstdint>
#include <cstdio>
#include <vector>

int main()
{
    int width = 100, height = 50;
    const auto format = turbojpeg::PixelFormat::RGB;
    const std::size_t stride = width * turbojpeg::bytesPerPixel(format); // one row after another
    const std::vector<std::uint8_t> pixels(height * stride, 200);

    auto file = turbojpeg::encode({pixels, width, height, stride, format}); // quality 75
    if (!file) {
        std::fprintf(stderr, "encode: %s\n", file.error().message.c_str());
        return 1;
    }
    auto image = turbojpeg::decode(*file);
    if (!image) {
        std::fprintf(stderr, "decode: %s\n", image.error().message.c_str());
        return 1;
    }
    std::printf("%zu bytes, %d x %d\n", file->size(), image->width, image->height);
}
```

A thumbnail, a rotation without losing quality and a damaged file, here with exceptions (`orThrow` throws `std::system_error`):

```cpp
turbojpeg::DecodeOptions half;
half.scaleEighths = 4; // 4/8, so half; faster than decoding all of it and making it smaller
turbojpeg::Image thumbnail = turbojpeg::orThrow(turbojpeg::decode(file, half));

turbojpeg::TransformOptions turn;
turn.operation = turbojpeg::Operation::Rotate90;
turn.trim = true;                              // cut the edge that cannot be rotated (up to 7, 15 or 31 pixels)
turn.markers = turbojpeg::Markers::IccOnly;    // without Exif: without the place of the photo, but also without the orientation
turbojpeg::Bytes turned = turbojpeg::orThrow(turbojpeg::transform(file, turn));

turbojpeg::DecodeOptions rescue;
rescue.acceptDamaged = true;
turbojpeg::Image partial = turbojpeg::orThrow(turbojpeg::decode(cutFile, rescue));
if (!partial.damage.empty())
    std::printf("incomplete image: %s\n", partial.damage.c_str()); // "Premature end of JPEG file"
```

## ⚡ Speed: you need NASM

On x86 processors the fast code of libjpeg-turbo is in assembler, and building it needs the program [NASM](https://www.nasm.us). **Without NASM the library works the same, but in plain C, several times slower.** CMake tells you this with the warning `NASM not found, so it is built WITHOUT SIMD`. Install NASM (`winget install NASM.NASM`, `apt install nasm`) so that it is in `PATH` or in the environment variable `ASM_NASM`, and configure the project in a new folder. On ARM you do not need to install anything.

## 📖 API

Everything is in the namespace `turbojpeg`. `Result<T>` is `std::expected<T, turbojpeg::Error>`, `Bytes` is `std::vector<std::uint8_t>`.

| Function | What it does |
|---|---|
| `info(data)` | reads only the header: `width`, `height`, `subsampling`, `colorSpace`, `precision`, `lossless`, `progressive`, `icc`, `damage` |
| `decode(data, options = {})` | decodes to an `Image`: `pixels`, `width`, `height`, `stride`, `format`, `icc`, `damage` |
| `encode(image, options = {})` | writes an `ImageView` or an `Image` as a JPEG file, together with the `icc` profile |
| `transform(data, options = {})` | rotates, flips, crops or removes the color of a file without decoding, so without losing quality |

| Options | Fields and default values |
|---|---|
| `DecodeOptions` | `format = RGB`, `scaleEighths = 8` (1–16, in eighths: 4 is half), `crop` (`std::optional<Rect>`), `acceptDamaged = false`, `limits` |
| `EncodeOptions` | `quality = 75` (1–100), `subsampling = S420`, `progressive = false`, `optimize = false`, `restartRows = 0` |
| `TransformOptions` | `operation = Keep`, `trim = false`, `crop`, `gray = false`, `markers = Keep`, `progressive = false`, `optimize = false`, `restartRows = 0`, `limits` |
| `Limits` | `maxPixels = 100'000'000`, `maxScans = 100`, `maxMemoryMB = 0` (0: without a limit; on Windows at most 2047, because C counts bytes in a 32-bit `long`) |

<details>
<summary><b>Good to know: pixel formats, crop, rotation, color profiles</b></summary>
<br>

- `PixelFormat`: `Gray`, `RGB`, `BGR`, `RGBA`, `BGRA`, `CMYK`, so the order of bytes in memory. JPEG has no alpha: `decode` writes 255, and `encode` skips it. `CMYK` is only for CMYK files and the other way round; Adobe programs write inverted values in them (255 is no ink), and the wrapper gives the numbers from the file.
- The input is a `std::string`, `std::string_view`, `std::vector`, `std::array` or `span` of bytes, without a cast. A plain `char*` does not compile: use `std::string_view(p, n)`. `asText(bytes)` shows the result as text.
- `crop` in `decode`: `x` must be a multiple of the block width (8, 16 or 32 pixels times the scale), the rest is free. `crop` in `transform`: `x` and `y` must be multiples of the sides of a block. If not, there is an error, and its text says how much this is.
- Rotating and flipping in `transform` move whole blocks. When a side that must move cannot be divided by the block, there is an error or, with `trim`, this edge disappears.
- **The orientation of a photo.** A phone often saves a photo on its side and says in Exif how to rotate it. The wrapper does not read this. `Markers::Keep` copies the orientation, so after a rotation a program that follows it rotates the image a second time. `IccOnly` and `Drop` lose it, and so do `decode` and `encode`, and such a photo stays on its side. Read it before with another library and give the right `Operation`.
- **A color profile** (`icc`) goes to the `Image` only when it is for such pixels: a GRAY profile disappears when you read to RGB, and an RGB profile when you read to `Gray` and in `transform` with `gray`. If not, programs with color support could not convert the saved file. `info` always gives the profile. `encode` writes the profile that it gets. The exception: color pixels with `Subsampling::Gray` give a gray file, so an RGB profile is then skipped.
- The functions have no shared state, so you can use them in many threads at the same time. Each call creates its own C handle, which takes a few microseconds.

</details>

## 🚨 Errors

`Error` has a `code` (`std::error_code`) and a `message`, which is the text from TurboJPEG or a reason found by the wrapper.

| Code | When |
|---|---|
| `turbojpeg::errc::fatal` | there is no image: this is not a JPEG, the data is empty or cut in the header, a precision other than 8 bits, over `maxScans` or `maxMemoryMB`, no memory in C |
| `turbojpeg::errc::damaged` | the file is cut or damaged, but a part of the image is there |
| `turbojpeg::errc::too_many_pixels` | `width * height` in the file is over `maxPixels` |
| `std::errc::invalid_argument` | a wrong option, a CMYK file read in another format (or the other way round), a size outside 1–65500, a too small buffer, a `crop` outside the image, an ICC profile over 16 MB |
| `std::errc::not_enough_memory` | C did not get memory for the handle or the profile |

TurboJPEG only says if an error is a warning or the end (`TJERR`), and the reason is in the text. `TJERR_WARNING` has the value 0 in C, which in `std::error_code` means "no error", so `damaged` is 2.

**A damaged file** is an error by default. With `acceptDamaged` you get the image, and the reason in `Image::damage`. What C did not read is gray, in a wrong color or black, in the worst case all of it. JPEG has no checksum, so damage often changes only the colors, and nobody finds it: in the test 1711 of 8340 changes of one byte. With `crop`, damage below the cut part is not seen in a normal file, because C does not read the rest; in a progressive one it is. The pixels of the cut part are then good.

## 🔍 Differences from the C API

The test compares the wrapper with C on more than 37 thousand cases, byte by byte and with the text of the error; more than half are errors: files cut in every place, every byte damaged in three ways, false sizes, wrong options. The differences are there on purpose:

<details>
<summary><b>Show all 12 differences</b></summary>
<br>

1. A file cut in the header is `fatal`. `tj3DecompressHeader` can return 0 and leave the width −1.
2. A damaged file is an error, unless you set `acceptDamaged`. C returns the same −1 as when there is no image.
3. `maxPixels` and `maxScans` work from the start. In C you must turn them on.
4. A too small buffer in `encode` is an error. C does not know the size of the buffer and reads outside it.
5. `Gray` pixels are written without setting `subsampling`, and the scale can be 4/8. In C both are an error.
6. A scale for a lossless file is an error. C ignores it. A CMYK file read as RGB is an error also with `acceptDamaged`; C then gives a black image with a warning.
7. A precision below 8 bits is an error. C gives samples that do not use 0–255 (with 4 bits white is 15).
8. An edge that cannot be moved is an error or a cut. C leaves garbage there and says "OK", for images smaller than a block also with `TJXOPT_TRIM`.
9. A `crop` in `transform` bigger than the image is an error. C makes the image bigger.
10. `Markers::IccOnly` copies only the profile. C copies all APP2 segments, also other data from phones. A profile that does not match the pixels of the result is skipped; C always gives it.
11. The result of `transform` is progressive only when you ask for it. In C it depends on whether the same handle read the header.
12. On Windows data over 2 GB is an error. C counts it in a 32-bit `long` and can read outside the buffer.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer, a C++17 compiler (MSVC 2022, GCC, Clang), Git, and NASM for speed. CMake downloads libjpeg-turbo (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`). Its authors do not allow `add_subdirectory`, so `ExternalProject_Add` builds it during the build, only as a static library, with the same compiler, C flags and MSVC runtime library. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer libjpeg-turbo release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow). Be careful: beta versions have tags of the same shape (`3.1.90` is a beta of 3.2), and the script skips fixes with four numbers (`3.1.4.1`).

</details>

## 🚧 Limits

- Only 8 bits per sample. `decode` does not read 12-bit and 16-bit files, and `transform` accepts 12-bit ones.
- Not supported: writing lossless JPEG, YUV planes, arithmetic coding (reading works), the DPI resolution, reading and writing Exif, decoding in parts and into your own buffer, the old libjpeg API.
- `transform` does not accept damaged files. You can read them with `acceptDamaged` and write them again.
- Besides the result, C takes up to 8 bytes per pixel for progressive files, and up to 16 in `transform`.
- The result is a normal `std::vector`: when there is no memory for it, it throws `std::bad_alloc`.

## 📄 License

The wrapper itself uses the MIT license (file `LICENSE`). libjpeg-turbo is linked statically here and has three licenses: IJG, BSD with three conditions, and zlib. **Who distributes a program with this library must do this in its documentation:**

1. write: "This software is based in part on the work of the Independent JPEG Group.",
2. add the text of the BSD license from the file `LICENSE.md` of libjpeg-turbo.

Both license files (`LICENSE.md` and `README.ijg`) are installed in `share/licenses/libjpeg_turbo_cpp`. Do not use the names IJG and libjpeg-turbo in advertising. The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
