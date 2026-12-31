#pragma once
// C++17/C++23 RAII wrapper for libjpeg-turbo 3.2.2 (its TurboJPEG API): info, decode, encode and a lossless
// transform, in memory, 8 bits per sample.
//
// Free functions on purpose. A TurboJPEG handle remembers the last header, scale, crop, color profile and output
// buffer, wants its calls in the right order, and must not be used again after a fatal error. Here every call has a
// new handle, which costs a few microseconds.

#include <turbojpeg.h>

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace turbojpeg {

// Everything up to Bytes is shared by the C++17 and C++23 variants below: one category object, so error codes
// compare equal in a program that mixes both standards.

// TurboJPEG says only how bad an error is (TJERR). The reason is in Error::message.
enum class errc {
    fatal = TJERR_FATAL, // no picture: not a JPEG file, cut in the header, over maxScans, out of memory in C, ...
    damaged = 2,         // TJERR_WARNING: a picture, but not all of it is right. Not the value of C, which is 0: "no error"
    too_many_pixels = 3, // width * height is over Limits::maxPixels
};

} // namespace turbojpeg

template <>
struct std::is_error_code_enum<turbojpeg::errc> : std::true_type {};

namespace turbojpeg {

inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "turbojpeg"; }
        std::string message(int c) const override
        {
            switch (static_cast<errc>(c)) {
            case errc::fatal: return "fatal error";
            case errc::damaged: return "the JPEG data is damaged";
            case errc::too_many_pixels: return "the picture has more pixels than allowed";
            }
            return "unknown error";
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == turbojpeg::errc::damaged, e.code == std::errc::invalid_argument
    std::string message;  // TurboJPEG's own text ("Premature end of JPEG file"), or what the wrapper found
};

// The order of the bytes in memory. JPEG has no alpha: decode() makes it 255 and encode() ignores it.
// CMYK is for CMYK files only: they have no other format, and other files do not have this one. The numbers are those
// in the file, and Adobe programs store them inverted (255 is no ink).
enum class PixelFormat {
    Gray = TJPF_GRAY,
    RGB = TJPF_RGB,
    BGR = TJPF_BGR,
    RGBA = TJPF_RGBA,
    BGRA = TJPF_BGRA,
    CMYK = TJPF_CMYK,
};

constexpr std::size_t bytesPerPixel(PixelFormat f) noexcept
{
    return f == PixelFormat::Gray ? 1 : f == PixelFormat::RGB || f == PixelFormat::BGR ? 3 : 4;
}

// How much of the color is stored: S444 all of it, S422 half, S420 a quarter, Gray none.
enum class Subsampling {
    Unknown = TJSAMP_UNKNOWN, // only from info(): a file with unusual sampling. It decodes, but cannot be cropped
    S444 = TJSAMP_444,
    S422 = TJSAMP_422,
    S420 = TJSAMP_420,
    Gray = TJSAMP_GRAY,
    S440 = TJSAMP_440,
    S411 = TJSAMP_411,
    S441 = TJSAMP_441,
    S410 = TJSAMP_410,
    S24 = TJSAMP_24,
};

// How the file stores its colors.
enum class ColorSpace { RGB = TJCS_RGB, YCbCr = TJCS_YCbCr, Gray = TJCS_GRAY, CMYK = TJCS_CMYK, YCCK = TJCS_YCCK };

using Bytes = std::vector<std::uint8_t>;

struct Info {
    int width;
    int height;
    Subsampling subsampling;
    ColorSpace colorSpace;
    int precision; // bits per sample; decode() takes only 8
    bool lossless; // the rare lossless JPEG, which browsers do not show
    bool progressive;
    Bytes icc;          // the color profile; empty when there is none
    std::string damage; // what is wrong in the header, though it could be read; empty when nothing is
};

struct Rect {
    int x;
    int y;
    int width;
    int height;
};

// Against files that are small but cost a lot of time or memory.
struct Limits {
    std::size_t maxPixels = 100'000'000; // width * height in the file. Besides the output C needs up to 8 bytes a pixel
                                         // for a progressive file, and up to 16 in transform()
    int maxScans = 100;                  // passes over the picture; usual progressive files have about 10. 0: no limit
    int maxMemoryMB = 0;                 // for C besides the output, with progressive files and transform(). 0: no limit.
                                         // At most 2047 where long has 32 bits, as on Windows: C counts bytes in it
};

struct DecodeOptions {
    PixelFormat format = PixelFormat::RGB;
    int scaleEighths = 8;       // the size of the output in eighths, 1..16: 4 is half, 16 is double
    std::optional<Rect> crop;   // in the scaled picture. x must be a multiple of the scaled block width (8, 16 or 32).
                                // Damage below it goes unseen in a usual file, but not in a progressive one: C stops there
    bool acceptDamaged = false; // give the picture also when it is damaged: Image::damage says so
    Limits limits;
};

// The defaults are those of cjpeg.
struct EncodeOptions {
    int quality = 75;                            // 1 (small file) .. 100
    Subsampling subsampling = Subsampling::S420; // pixels in PixelFormat::Gray always give Gray
    bool progressive = false;                    // usually a smaller file, but slower to make and to read
    bool optimize = false;                       // a slightly smaller file, but slower to make
    int restartRows = 0; // a restart marker every so many rows of blocks: damage then stops at the next one. 0: none
};

enum class Operation {
    Keep = TJXOP_NONE,
    FlipHorizontal = TJXOP_HFLIP,
    FlipVertical = TJXOP_VFLIP,
    Transpose = TJXOP_TRANSPOSE,
    Transverse = TJXOP_TRANSVERSE,
    Rotate90 = TJXOP_ROT90, // clockwise
    Rotate180 = TJXOP_ROT180,
    Rotate270 = TJXOP_ROT270,
};

// What transform() copies besides the picture. Without the Exif data a photo also loses its orientation: see there.
enum class Markers {
    Drop = 0,    // nothing: also no color profile, so colors may look different
    Keep = 2,    // Exif, comments, the color profile and all the rest
    IccOnly = 4, // only the color profile: no private data such as the place of a photo
};

struct TransformOptions {
    Operation operation = Operation::Keep;
    bool trim = false;        // drop the edge that cannot be moved; without it a picture with such an edge is an error
    std::optional<Rect> crop; // after the operation and the trim. x and y must be multiples of the block size (8, 16, 32)
    bool gray = false;        // drop the color
    Markers markers = Markers::Keep;
    bool progressive = false; // these three as in EncodeOptions: they are not taken from the file
    bool optimize = false;
    int restartRows = 0;
    Limits limits;
};

} // namespace turbojpeg

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace turbojpeg { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace turbojpeg { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What the functions read: a std::string, std::string_view or literal (without the NUL at its end), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

// A file as text, without a copy, for a stream or a std::string. Valid as long as the bytes.
inline std::string_view asText(span<const std::uint8_t> bytes) noexcept
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// Pixels owned by someone else. Row y starts at pixels[y * stride]; the last row needs no padding after it.
struct ImageView {
    span<const std::uint8_t> pixels;
    int width;
    int height;
    std::size_t stride; // bytes from one row to the next, at least width * bytesPerPixel(format)
    PixelFormat format;
    span<const std::uint8_t> icc = {}; // the color profile: it must be for this kind of pixels, see encode(). Empty: none
};

// A decoded picture that owns its pixels, with no padding between the rows.
struct Image {
    Bytes pixels;
    int width = 0;
    int height = 0;
    std::size_t stride = 0;
    PixelFormat format = PixelFormat::RGB;
    Bytes icc; // the color profile of the file, if it is for this kind of pixels: see decode()
    std::string damage; // only with DecodeOptions::acceptDamaged: what is wrong. Empty for a sound file

    operator ImageView() const { return {pixels, width, height, stride, format, icc}; }
};

namespace detail {

inline unexpected<Error> fail(std::error_code code) { return unexpected<Error>(Error{code, code.message()}); }
inline unexpected<Error> fail(std::error_code code, std::string why) { return unexpected<Error>(Error{code, std::move(why)}); }
inline unexpected<Error> invalid(std::string why)
{
    return fail(std::make_error_code(std::errc::invalid_argument), std::move(why));
}
inline unexpected<Error> noMemory() { return fail(std::make_error_code(std::errc::not_enough_memory)); }

struct Free {
    void operator()(void* h) const noexcept { tj3Destroy(h); }
    void operator()(unsigned char* p) const noexcept { tj3Free(p); }
};
using Handle = std::unique_ptr<void, Free>;
using Buffer = std::unique_ptr<unsigned char, Free>;

// The error of the last call on h.
inline unexpected<Error> failed(tjhandle h)
{
    return fail(tj3GetErrorCode(h) == TJERR_WARNING ? errc::damaged : errc::fatal, tj3GetErrorStr(h));
}

inline bool set(tjhandle h, TJPARAM param, int value) { return tj3Set(h, param, value) == 0; }

inline bool setProfile(tjhandle h, span<const std::uint8_t> icc) // C only copies it
{
    return tj3SetICCProfile(h, const_cast<unsigned char*>(icc.data()), icc.size()) == 0;
}

inline bool inside(const Rect& r, int width, int height) // written so that nothing overflows
{
    return r.x >= 0 && r.y >= 0 && r.width > 0 && r.height > 0 && r.width <= width && r.height <= height &&
           r.x <= width - r.width && r.y <= height - r.height;
}

// A warning is not an error here: it goes to Info::damage.
inline Result<Info> readHeader(tjhandle h, Input data)
{
    if (!h)
        return noMemory();
    if (data.empty())
        return fail(errc::fatal, "the data is empty");
    // C counts the bytes that are left in a long, which has 32 bits on Windows: over 2 GB it can read out of bounds.
    if (data.size() > static_cast<unsigned long>(LONG_MAX))
        return fail(errc::fatal, "the data is over 2 GB");

    const bool ok = tj3DecompressHeader(h, data.data(), data.size()) == 0;
    const bool warned = tj3GetErrorCode(h) == TJERR_WARNING; // also when C returned 0, for a file cut in the header
    Info info{tj3Get(h, TJPARAM_JPEGWIDTH),
              tj3Get(h, TJPARAM_JPEGHEIGHT),
              static_cast<Subsampling>(tj3Get(h, TJPARAM_SUBSAMP)),
              static_cast<ColorSpace>(tj3Get(h, TJPARAM_COLORSPACE)),
              tj3Get(h, TJPARAM_PRECISION),
              tj3Get(h, TJPARAM_LOSSLESS) == 1,
              tj3Get(h, TJPARAM_PROGRESSIVE) == 1,
              {},
              warned ? tj3GetErrorStr(h) : ""};
    if (!ok && !warned)
        return fail(errc::fatal, tj3GetErrorStr(h));
    if (info.width < 1) // C calls it a warning, or even a success, but there is no picture
        return fail(errc::fatal, warned ? info.damage : "the data has no picture, only tables");

    unsigned char* profile = nullptr;
    std::size_t size = 0;
    (void)tj3GetICCProfile(h, &profile, &size); // having no profile is an error in C
    const Buffer owner(profile);
    if (size != 0 && !profile)
        return noMemory();
    info.icc.assign(profile, profile + size);
    return info;
}

inline bool over(const Limits& limits, const Info& info)
{
    return static_cast<std::uint64_t>(info.width) * static_cast<std::uint64_t>(info.height) > limits.maxPixels;
}

inline bool setLimits(tjhandle h, const Limits& limits)
{
    return set(h, TJPARAM_SCANLIMIT, limits.maxScans) && set(h, TJPARAM_MAXMEMORY, limits.maxMemoryMB);
}
inline unexpected<Error> badLimits()
{
    return invalid("maxScans or maxMemoryMB is negative, or maxMemoryMB is over 2047 where long has 32 bits (Windows)");
}

// Is this color profile for such pixels? Bytes 16..19 of a profile say for which it is.
inline bool fits(span<const std::uint8_t> icc, PixelFormat format)
{
    const char* const space = format == PixelFormat::Gray ? "GRAY" : format == PixelFormat::CMYK ? "CMYK" : "RGB ";
    return icc.size() >= 20 && std::memcmp(icc.data() + 16, space, 4) == 0;
}

} // namespace detail

// What the header of a file says, without decoding: what follows can still be cut or damaged.
// Errors: fatal (not a JPEG file, empty, cut before the size is known, ...), std::errc::not_enough_memory.
inline Result<Info> info(Input data)
{
    const detail::Handle h(tj3Init(TJINIT_DECOMPRESS));
    return detail::readHeader(h.get(), data);
}

// Decodes a JPEG file with 8 bits per sample.
//
// A damaged or cut file is the error `damaged`, though TurboJPEG could show a part of it. With acceptDamaged it is
// an Image with the reason in Image::damage. What C could not read is then gray, a wrong color, or black (zeros).
// That can be all of it: C also calls it a warning when a fatal error, even "Memory limit exceeded", follows one.
// JPEG has no checksum: damage often only changes the colors, and nothing can tell.
//
// The size in the header can be forged, so Limits::maxPixels is checked before anything is allocated.
//
// The color profile comes along only when it is for the pixels of the output: one for gray is left out with RGB, one
// for RGB with Gray. info() has it always.
//
// The picture is as it is stored. A photo is often stored on its side, with its orientation in the Exif data, which
// neither this nor encode() looks at.
//
// Errors: as for info(), too_many_pixels, damaged, fatal (also: not 8 bits, over the other limits),
// std::errc::invalid_argument (scale, crop, limits, a format that does not fit a CMYK file). Like any std::vector,
// the output can throw std::bad_alloc.
inline Result<Image> decode(Input data, const DecodeOptions& options = {})
{
    const detail::Handle h(tj3Init(TJINIT_DECOMPRESS));
    Result<Info> info = detail::readHeader(h.get(), data);
    if (!info)
        return unexpected<Error>(info.error());
    if (detail::over(options.limits, *info))
        return detail::fail(errc::too_many_pixels);
    if (!info->damage.empty() && !options.acceptDamaged)
        return detail::fail(errc::damaged, info->damage);
    if (info->precision != 8) // C decodes 2..7 bits, but to samples that are not in 0..255
        return detail::fail(errc::fatal, "the file does not have 8 bits per sample");

    if ((info->colorSpace == ColorSpace::CMYK || info->colorSpace == ColorSpace::YCCK) != (options.format == PixelFormat::CMYK))
        return detail::invalid("a CMYK file can only be decoded to PixelFormat::CMYK, and other files cannot");
    if (options.scaleEighths < 1 || options.scaleEighths > 16)
        return detail::invalid("scaleEighths is not in 1..16");
    if (info->lossless && options.scaleEighths != 8) // C ignores the scale
        return detail::invalid("a lossless JPEG cannot be scaled");
    const int common = std::gcd(options.scaleEighths, 8);
    const tjscalingfactor scale{options.scaleEighths / common, 8 / common}; // C knows 1/2, but not 4/8
    if (tj3SetScalingFactor(h.get(), scale) != 0)
        return detail::invalid(tj3GetErrorStr(h.get()));

    Image image;
    image.width = TJSCALED(info->width, scale);
    image.height = TJSCALED(info->height, scale);
    if (const auto& crop = options.crop) {
        if (!detail::inside(*crop, image.width, image.height))
            return detail::invalid("the crop is empty or not inside the scaled picture");
        if (tj3SetCroppingRegion(h.get(), {crop->x, crop->y, crop->width, crop->height}) != 0)
            return detail::invalid(tj3GetErrorStr(h.get()));
        image.width = crop->width;
        image.height = crop->height;
    }
    if (!detail::setLimits(h.get(), options.limits))
        return detail::badLimits();
    (void)detail::set(h.get(), TJPARAM_STOPONWARNING, !options.acceptDamaged);

    image.format = options.format;
    image.stride = static_cast<std::size_t>(image.width) * bytesPerPixel(options.format);
    if (image.stride > static_cast<std::size_t>(PTRDIFF_MAX) / static_cast<std::size_t>(image.height))
        return detail::fail(errc::too_many_pixels); // only a 32-bit program gets here
    image.pixels.resize(image.stride * static_cast<std::size_t>(image.height));
    if (detail::fits(info->icc, options.format))
        image.icc = std::move(info->icc);
    image.damage = std::move(info->damage);
    if (tj3Decompress8(h.get(), data.data(), data.size(), image.pixels.data(), static_cast<int>(image.stride),
                       static_cast<int>(options.format)) != 0) {
        if (!options.acceptDamaged || tj3GetErrorCode(h.get()) != TJERR_WARNING)
            return detail::failed(h.get());
        image.damage = tj3GetErrorStr(h.get());
    }
    return image;
}

// Encodes one picture into a JPEG file. The same file as from TurboJPEG with these parameters, but a color profile for
// color is left out when Subsampling::Gray makes a gray file from color pixels.
// Errors: std::errc::invalid_argument (Error::message says what is wrong), not_enough_memory, fatal (out of memory
// in C). Like any std::vector, the output can throw std::bad_alloc.
inline Result<Bytes> encode(const ImageView& image, const EncodeOptions& options = {})
{
    constexpr int longestSide = 65500; // JPEG_MAX_DIMENSION in C
    if (image.width < 1 || image.width > longestSide || image.height < 1 || image.height > longestSide)
        return detail::invalid("the width or height is not in 1..65500");
    const std::size_t row = static_cast<std::size_t>(image.width) * bytesPerPixel(image.format);
    const auto rows = static_cast<std::size_t>(image.height);
    if (image.stride < row || image.stride > INT_MAX || image.pixels.size() < row ||
        (image.pixels.size() - row) / image.stride < rows - 1)
        return detail::invalid("the pixel buffer is too small for the width, height, stride and format");
    if (image.icc.size() > 255 * 65519) // 255 markers of 64 KB. C cuts the size to 32 bits before it checks
        return detail::invalid("the color profile is over 16707345 bytes");
    const Subsampling subsampling = image.format == PixelFormat::Gray ? Subsampling::Gray : options.subsampling;
    if (image.format == PixelFormat::CMYK && (subsampling == Subsampling::Gray || subsampling == Subsampling::S410 ||
                                              subsampling == Subsampling::S24))
        return detail::invalid("CMYK cannot be stored with this subsampling");

    const detail::Handle h(tj3Init(TJINIT_COMPRESS));
    if (!h)
        return detail::noMemory();
    if (!detail::set(h.get(), TJPARAM_QUALITY, options.quality))
        return detail::invalid("the quality is not in 1..100");
    if (!detail::set(h.get(), TJPARAM_SUBSAMP, static_cast<int>(subsampling)))
        return detail::invalid("unknown subsampling");
    if (!detail::set(h.get(), TJPARAM_RESTARTROWS, options.restartRows))
        return detail::invalid("restartRows is not in 0..65535");
    (void)detail::set(h.get(), TJPARAM_PROGRESSIVE, options.progressive);
    (void)detail::set(h.get(), TJPARAM_OPTIMIZE, options.optimize);
    const bool dropProfile = subsampling == Subsampling::Gray && image.format != PixelFormat::Gray &&
                             !detail::fits(image.icc, PixelFormat::Gray);
    if (!dropProfile && !detail::setProfile(h.get(), image.icc))
        return detail::noMemory();

    unsigned char* jpeg = nullptr;
    std::size_t size = 0;
    const int status = tj3Compress8(h.get(), image.pixels.data(), image.width, static_cast<int>(image.stride),
                                    image.height, static_cast<int>(image.format), &jpeg, &size);
    const detail::Buffer owner(jpeg); // there can be one also after an error
    if (status != 0)
        return detail::failed(h.get());
    return Bytes(jpeg, jpeg + size);
}

// Rotates, flips, crops or makes gray without decoding, so without any loss of quality.
//
// JPEG is made of blocks (8 or 16 pixels, sometimes 32), and an incomplete block at the right or bottom edge cannot
// be moved to the other side. C then leaves it where it was, as a strip of garbage. Here it is an error, or with trim
// that edge is dropped.
//
// The orientation of a photo is in its Exif data, and transform() does not look at it. Markers::Keep copies it: a
// program that obeys it then rotates the picture again. IccOnly and Drop lose it, and a photo stored on its side stays
// there: read it first, with another library, and give the Operation it asks for.
//
// With gray a color profile for color is left out, if it is before the picture, where it belongs. With Markers::Keep
// so are then all segments with its number, APP2.
//
// Errors: as for info(), too_many_pixels, damaged (always an error here), fatal (also: a lossless file, gray from an
// RGB or CMYK file, over the other limits), std::errc::invalid_argument (an edge without trim, crop, restartRows,
// markers, limits). Like any std::vector, the output can throw std::bad_alloc.
inline Result<Bytes> transform(Input data, const TransformOptions& options = {})
{
    const detail::Handle h(tj3Init(TJINIT_TRANSFORM));
    // Before the header is read: C keeps the markers it has seen, and drops the JFIF header when there is Exif.
    if (h && !detail::set(h.get(), TJPARAM_SAVEMARKERS, static_cast<int>(options.markers)))
        return detail::invalid("unknown markers"); // else C would keep them all
    const Result<Info> info = detail::readHeader(h.get(), data);
    if (!info)
        return unexpected<Error>(info.error());
    if (detail::over(options.limits, *info))
        return detail::fail(errc::too_many_pixels);
    if (!info->damage.empty())
        return detail::fail(errc::damaged, info->damage);

    const Operation op = options.operation;
    const bool swap = op == Operation::Transpose || op == Operation::Transverse || op == Operation::Rotate90 ||
                      op == Operation::Rotate270;
    int width = swap ? info->height : info->width; // of the output
    int height = swap ? info->width : info->height;
    const bool cut = options.trim || options.crop;
    const Subsampling subsampling = options.gray ? Subsampling::Gray : info->subsampling;
    if (subsampling != Subsampling::Unknown) {
        const int i = static_cast<int>(subsampling);
        const int blockWidth = (swap ? tjMCUHeight : tjMCUWidth)[i];
        const int blockHeight = (swap ? tjMCUWidth : tjMCUHeight)[i];
        if (options.crop && (options.crop->x % blockWidth != 0 || options.crop->y % blockHeight != 0))
            return detail::invalid("crop.x must be a multiple of " + std::to_string(blockWidth) + " and crop.y of " +
                                   std::to_string(blockHeight));
        const int right = width % blockWidth; // pixels in the incomplete blocks
        const int bottom = height % blockHeight;
        const bool badRight = right != 0 && (op == Operation::FlipHorizontal || op == Operation::Rotate90 ||
                                             op == Operation::Rotate180 || op == Operation::Transverse);
        const bool badBottom = bottom != 0 && (op == Operation::FlipVertical || op == Operation::Rotate270 ||
                                               op == Operation::Rotate180 || op == Operation::Transverse);
        if (!options.trim && (badRight || badBottom))
            return detail::invalid("the picture has incomplete blocks at an edge that would move: set trim to drop them");
        width -= badRight ? right : 0; // 0 when the picture is smaller than one block: C would keep the garbage then
        height -= badBottom ? bottom : 0;
    } else if (cut) {
        return detail::invalid("a file with unusual subsampling cannot be cropped or trimmed");
    }
    const Rect region = options.crop.value_or(Rect{0, 0, width, height});
    if (!detail::inside(region, width, height)) // C makes a picture bigger when the crop is
        return detail::invalid("nothing is left after the trim, or the crop is empty or not inside the picture");

    if (!detail::setLimits(h.get(), options.limits))
        return detail::badLimits();
    if (!detail::set(h.get(), TJPARAM_RESTARTROWS, options.restartRows))
        return detail::invalid("restartRows is not in 0..65535");
    (void)detail::set(h.get(), TJPARAM_STOPONWARNING, 1);
    // Reading the header set these two to those of the file, and C would take them for what is wanted.
    (void)detail::set(h.get(), TJPARAM_PROGRESSIVE, options.progressive);
    (void)detail::set(h.get(), TJPARAM_ARITHMETIC, 0);
    const bool dropProfile = options.gray && !info->icc.empty() && !detail::fits(info->icc, PixelFormat::Gray);
    if (options.markers == Markers::IccOnly) { // C would copy every APP2 segment, also those that are not the profile
        (void)detail::set(h.get(), TJPARAM_SAVEMARKERS, 0);
        if (!dropProfile && !detail::setProfile(h.get(), info->icc))
            return detail::noMemory();
    } else if (options.markers == Markers::Keep && dropProfile) {
        (void)detail::set(h.get(), TJPARAM_SAVEMARKERS, 3); // all but APP2
    }

    tjtransform t{};
    t.op = static_cast<int>(op);
    t.options = (options.trim ? TJXOPT_TRIM : TJXOPT_PERFECT) | (cut ? TJXOPT_CROP : 0) |
                (options.gray ? TJXOPT_GRAY : 0) | (options.optimize ? TJXOPT_OPTIMIZE : 0);
    if (cut)
        t.r = {region.x, region.y, region.width, region.height};
    unsigned char* jpeg = nullptr;
    std::size_t size = 0;
    const int status = tj3Transform(h.get(), data.data(), data.size(), 1, &jpeg, &size, &t);
    const detail::Buffer owner(jpeg); // there can be one also after an error
    if (status != 0)
        return detail::failed(h.get());
    // A file with 4:4:4 stored in an unusual way has bigger blocks than tjMCUWidth says. C then moves the edges.
    if (cut && (tj3DecompressHeader(h.get(), jpeg, size) != 0 || tj3Get(h.get(), TJPARAM_JPEGWIDTH) != region.width ||
                tj3Get(h.get(), TJPARAM_JPEGHEIGHT) != region.height))
        return detail::fail(errc::fatal, "this file has bigger blocks than usual and cannot be cropped or trimmed here");
    return Bytes(jpeg, jpeg + size);
}

}} // namespace turbojpeg::cxx23 or turbojpeg::cxx17
