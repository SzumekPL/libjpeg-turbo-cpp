#undef NDEBUG // keep asserts in Release builds
#include <turbojpeg.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif

// The wrapper must behave exactly like the C API, above all on bad input: the same bytes, the same pixels, or the
// same error with the same text. TurboJPEG does not use errno.
// Deliberate differences (fixes):
//  1. A file cut in its header, or with tables only, is `fatal`. tj3DecompressHeader returns 0, or calls it a warning,
//     and leaves -1 as the width.
//  2. A damaged file is an error unless acceptDamaged. C returns -1 with the picture and the code TJERR_WARNING.
//  3. More pixels than maxPixels: too_many_pixels, before any allocation.
//  4. A view whose pixels are too few for its width, height and stride is refused. C cannot know, and reads past the end.
//  5. Gray pixels are encoded as Gray whatever the subsampling. C fails with "Unsupported color conversion request".
//  6. A file that has fewer than 8 bits per sample is `fatal`. C gives samples that are not in 0..255.
//  7. Scaling a lossless file is an error. C ignores the scale. So is a CMYK file asked as RGB, or the other way: C has
//     that error too, but calls it a warning in a damaged file, and gives a black picture.
//  8. transform: an edge that cannot be moved is an error or, with trim, dropped. C leaves it as garbage and says OK,
//     with TJXOPT_TRIM too when the picture is smaller than one block.
//  9. transform: a crop bigger than the picture is an error. C makes the picture bigger, or overflows an int.
// 10. transform: a file with 4:4:4 stored with factors other than 1x1 cannot be cropped or trimmed. C moves the edges.
// 11. Over 2 GB of data on Windows is `fatal`. C can read out of bounds: skip_input_data() counts it in a long.
// 12. transform gives a plain file unless asked otherwise. C does too, but not when the same handle has read the header:
//     then the output is progressive or arithmetic like the input.
// 13. A scale of 4/8 works. C knows only 1/2.
// 14. Markers::IccOnly copies only the profile. C copies every APP2 segment.
// 15. A color profile that is not for the pixels of the output is left out (decode to Gray or from gray, transform to
//     gray, encode of color pixels as Gray). The C API hands over the profile it has, whatever the pixels are.
// 16. Wrong arguments are std::errc::invalid_argument. C has the same code as for a bad file.

// Every C++ allocation goes through here: to see the biggest one, and to make big ones fail.
#if defined(__GNUC__) && !defined(__clang__) // GCC inlines only one of the pair and takes free() for a mismatch
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
std::atomic<std::size_t> largest{0}, failOver{SIZE_MAX};
void* operator new(std::size_t n)
{
    if (n > largest)
        largest = n;
    void* const p = n > failOver ? nullptr : std::malloc(n ? n : 1);
    if (!p)
        throw std::bad_alloc();
    return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {

using namespace turbojpeg;

int compared = 0, errors = 0, damaged = 0, damagedButOk = 0;

bool is(const Error& e, errc code, const std::string& text) { return e.code == code && e.message == text; }
bool isInvalid(const Error& e) { return e.code == std::errc::invalid_argument && !e.message.empty(); }

// --- The same through the C API --------------------------------------------------------------------------------------

struct C {
    int status = 0;
    int code = 0; // TJERR
    std::string text;
    int width = -1;
    int height = -1;
    bool refused = false; // the crop
    Bytes out;

    void result(tjhandle h, int s)
    {
        status = s;
        code = tj3GetErrorCode(h);
        text = tj3GetErrorStr(h);
    }
};

C cHeader(const Bytes& file)
{
    C c;
    const tjhandle h = tj3Init(TJINIT_DECOMPRESS);
    c.result(h, tj3DecompressHeader(h, file.data(), file.size()));
    c.width = tj3Get(h, TJPARAM_JPEGWIDTH);
    c.height = tj3Get(h, TJPARAM_JPEGHEIGHT);
    tj3Destroy(h);
    return c;
}

tjscalingfactor cScale(int eighths)
{
    int count = 0;
    const tjscalingfactor* known = tj3GetScalingFactors(&count);
    while (known->num * 8 != eighths * known->denom)
        ++known;
    return *known;
}

C cDecode(const Bytes& file, const DecodeOptions& o)
{
    C c;
    const tjscalingfactor scale = cScale(o.scaleEighths);
    const tjhandle h = tj3Init(TJINIT_DECOMPRESS);
    (void)tj3DecompressHeader(h, file.data(), file.size());
    c.result(h, tj3SetScalingFactor(h, scale));
    c.width = TJSCALED(tj3Get(h, TJPARAM_JPEGWIDTH), scale);
    c.height = TJSCALED(tj3Get(h, TJPARAM_JPEGHEIGHT), scale);
    if (c.status == 0 && o.crop) {
        c.result(h, tj3SetCroppingRegion(h, tjregion{o.crop->x, o.crop->y, o.crop->width, o.crop->height}));
        c.refused = c.status != 0;
        c.width = o.crop->width;
        c.height = o.crop->height;
    }
    tj3Set(h, TJPARAM_STOPONWARNING, o.acceptDamaged ? 0 : 1);
    tj3Set(h, TJPARAM_SCANLIMIT, o.limits.maxScans);
    tj3Set(h, TJPARAM_MAXMEMORY, o.limits.maxMemoryMB);
    if (c.status == 0) {
        c.out.resize(static_cast<std::size_t>(c.width) * static_cast<std::size_t>(c.height) *
                     static_cast<std::size_t>(tjPixelSize[static_cast<int>(o.format)]));
        c.result(h, tj3Decompress8(h, file.data(), file.size(), c.out.data(), 0, static_cast<int>(o.format)));
    }
    tj3Destroy(h);
    return c;
}

// With a buffer of the worst size and no reallocation: another way than the wrapper's.
C cEncode(const ImageView& i, const EncodeOptions& o, bool lossless = false, int precision = 8)
{
    C c;
    const tjhandle h = tj3Init(TJINIT_COMPRESS);
    const int subsampling = i.format == PixelFormat::Gray ? TJSAMP_GRAY : static_cast<int>(o.subsampling);
    tj3Set(h, TJPARAM_NOREALLOC, 1);
    tj3Set(h, TJPARAM_QUALITY, o.quality);
    tj3Set(h, TJPARAM_SUBSAMP, subsampling);
    tj3Set(h, TJPARAM_PROGRESSIVE, o.progressive);
    tj3Set(h, TJPARAM_OPTIMIZE, o.optimize);
    tj3Set(h, TJPARAM_RESTARTROWS, o.restartRows);
    tj3Set(h, TJPARAM_LOSSLESS, lossless);
    tj3Set(h, TJPARAM_PRECISION, precision);
    Bytes icc(i.icc.begin(), i.icc.end());
    tj3SetICCProfile(h, icc.data(), icc.size());
    std::size_t size = tj3JPEGBufSize(i.width, i.height, lossless ? TJSAMP_444 : subsampling) + icc.size() + 5000;
    auto* buffer = static_cast<unsigned char*>(tj3Alloc(size));
    c.result(h, tj3Compress8(h, i.pixels.data(), i.width, static_cast<int>(i.stride), i.height, static_cast<int>(i.format), &buffer, &size));
    if (c.status == 0)
        c.out.assign(buffer, buffer + size);
    tj3Free(buffer);
    tj3Destroy(h);
    return c;
}

// As in C: no crop for a trim.
C cTransform(const Bytes& file, const TransformOptions& o)
{
    C c;
    const tjhandle h = tj3Init(TJINIT_TRANSFORM);
    tj3Set(h, TJPARAM_STOPONWARNING, 1);
    tj3Set(h, TJPARAM_SCANLIMIT, o.limits.maxScans);
    tj3Set(h, TJPARAM_MAXMEMORY, o.limits.maxMemoryMB);
    tj3Set(h, TJPARAM_RESTARTROWS, o.restartRows);
    tj3Set(h, TJPARAM_PROGRESSIVE, o.progressive);
    tj3Set(h, TJPARAM_OPTIMIZE, o.optimize);
    tj3Set(h, TJPARAM_SAVEMARKERS, static_cast<int>(o.markers));
    tjtransform t{};
    t.op = static_cast<int>(o.operation);
    t.options = (o.trim ? TJXOPT_TRIM : 0) | (o.gray ? TJXOPT_GRAY : 0) | (o.crop ? TJXOPT_CROP : 0);
    if (o.crop)
        t.r = tjregion{o.crop->x, o.crop->y, o.crop->width, o.crop->height};
    unsigned char* buffer = nullptr;
    std::size_t size = 0;
    c.result(h, tj3Transform(h, file.data(), file.size(), 1, &buffer, &size, &t));
    if (c.status == 0)
        c.out.assign(buffer, buffer + size);
    tj3Free(buffer);
    tj3Destroy(h);
    return c;
}

// --- Pictures and files ----------------------------------------------------------------------------------------------

Image picture(int width, int height, PixelFormat format = PixelFormat::RGB, std::size_t padding = 0)
{
    Image i;
    i.width = width;
    i.height = height;
    i.format = format;
    i.stride = static_cast<std::size_t>(width) * bytesPerPixel(format) + padding;
    i.pixels.resize(i.stride * static_cast<std::size_t>(height) - padding); // none after the last row
    std::uint32_t seed = 1;
    for (std::size_t n = 0; n < i.pixels.size(); ++n) {
        seed = seed * 1664525u + 1013904223u;
        const std::size_t x = n % i.stride, y = n / i.stride;
        i.pixels[n] = static_cast<std::uint8_t>(x * 3 + y * 5 + (x * y) / 16 + (seed >> 28));
    }
    return i;
}

EncodeOptions with(Subsampling s, int quality = 75, bool progressive = false)
{
    EncodeOptions o;
    o.subsampling = s;
    o.quality = quality;
    o.progressive = progressive;
    return o;
}

Bytes readFile(const char* name)
{
    std::ifstream f(std::string(TESTIMAGES "/") + name, std::ios::binary);
    Bytes b{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    assert(b.size() > 1000);
    return b;
}

// What the wrapper looks at in a color profile: for which pixels it is.
Bytes profile(std::string_view space)
{
    Bytes b(132, 7);
    std::copy(space.begin(), space.end(), b.begin() + 16);
    return b;
}

Bytes cut(const Bytes& b, std::size_t n) { return Bytes(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n)); }

// Puts a marker segment right after SOI.
Bytes withMarker(const Bytes& file, int marker, std::string_view data)
{
    Bytes b = cut(file, 2);
    const std::size_t size = data.size() + 2;
    for (const std::size_t v : {std::size_t{0xFF}, static_cast<std::size_t>(marker), size >> 8, size & 0xFF})
        b.push_back(static_cast<std::uint8_t>(v));
    b.insert(b.end(), data.begin(), data.end());
    b.insert(b.end(), file.begin() + 2, file.end());
    return b;
}
bool contains(const Bytes& b, std::string_view text) { return asText(b).find(text) != std::string_view::npos; }

// Where the frame header (SOF) of a file is; its height is at +5 and its width at +7.
std::size_t frameHeader(const Bytes& b)
{
    for (std::size_t i = 2; i + 9 < b.size(); i += 2 + (static_cast<std::size_t>(b[i + 2]) << 8 | b[i + 3])) {
        assert(b[i] == 0xFF);
        if (b[i + 1] >= 0xC0 && b[i + 1] <= 0xC3)
            return i;
    }
    assert(!"no SOF");
    return 0;
}
Bytes withSize(Bytes b, int width, int height)
{
    const std::size_t i = frameHeader(b);
    b[i + 5] = static_cast<std::uint8_t>(height >> 8);
    b[i + 6] = static_cast<std::uint8_t>(height);
    b[i + 7] = static_cast<std::uint8_t>(width >> 8);
    b[i + 8] = static_cast<std::uint8_t>(width);
    return b;
}

// --- Encoding --------------------------------------------------------------------------------------------------------

Bytes sameEncode(const ImageView& i, const EncodeOptions& o = {})
{
    const C c = cEncode(i, o);
    const auto w = encode(i, o);
    assert(c.status == 0 && w && *w == c.out);
    ++compared;
    return *w;
}

void encoding()
{
    const int sizes[][2] = {{1, 1}, {1, 40}, {40, 1}, {8, 8}, {17, 9}, {65, 33}};
    const PixelFormat formats[] = {PixelFormat::Gray, PixelFormat::RGB, PixelFormat::BGR, PixelFormat::RGBA, PixelFormat::BGRA, PixelFormat::CMYK};
    for (const auto& size : sizes)
        for (const PixelFormat format : formats)
            for (int s = 0; s < TJ_NUMSAMP; ++s) {
                const auto subsampling = static_cast<Subsampling>(s);
                const Image i = picture(size[0], size[1], format, format == PixelFormat::RGB ? 5 : 0);
                if (format == PixelFormat::CMYK && (s == TJSAMP_GRAY || s == TJSAMP_410 || s == TJSAMP_24)) {
                    assert(isInvalid(encode(i, with(subsampling)).error()) && cEncode(i, with(subsampling)).status == -1);
                    ++errors;
                    continue;
                }
                sameEncode(i, with(subsampling));
                sameEncode(i, with(subsampling, 1, true));
                EncodeOptions o = with(subsampling, 100);
                o.optimize = true;
                o.restartRows = 1;
                sameEncode(i, o);
            }

    // Every option does something.
    const Image i = picture(65, 33);
    const Bytes plain = sameEncode(i);
    EncodeOptions optimize, restart;
    optimize.optimize = true;
    restart.restartRows = 1;
    for (const Bytes& other : {sameEncode(i, with(Subsampling::S444)), sameEncode(i, with(Subsampling::S420, 76)),
                               sameEncode(i, with(Subsampling::S420, 75, true)), sameEncode(i, optimize), sameEncode(i, restart)})
        assert(other != plain);
    assert(sameEncode(i, optimize).size() < plain.size());
    assert(*encode(picture(65, 33, PixelFormat::RGB, 7)) != Bytes() && picture(65, 33, PixelFormat::RGB, 7).pixels.size() == 202 * 33 - 7);

    // Wrong arguments. C reports those it can see; it never sees the size of the buffer.
    const auto bad = [&](auto change) {
        ImageView v = i;
        EncodeOptions o;
        change(v, o);
        const auto r = encode(v, o);
        ++errors;
        return !r && isInvalid(r.error());
    };
    using V = ImageView&;
    using O = EncodeOptions&;
    for (const int n : {0, -1, INT_MIN, 65501, 65536, INT_MAX}) {
        assert(bad([&](V v, O) { v.width = n; }));
        assert(bad([&](V v, O) { v.height = n; }));
        assert(bad([&](V v, O) { v.width = v.height = n; }));
    }
    assert(bad([&](V v, O) { v.pixels = v.pixels.first(v.pixels.size() - 1); })); // one byte short
    assert(bad([&](V v, O) { v.pixels = {}; }));
    assert(bad([&](V v, O) { v.height = 34; }));
    assert(bad([&](V v, O) { v.width = 66; }));
    assert(bad([&](V v, O) { v.stride -= 1; }));
    assert(bad([&](V v, O) { v.stride += 1; }));
    assert(bad([&](V v, O) { v.stride = 0; })); // in C the same as no padding
    assert(bad([&](V v, O) { v.stride = SIZE_MAX; }));
    assert(bad([&](V v, O) { v.height = 1, v.stride = std::size_t{INT_MAX} + 1; })); // would be negative in C
    assert(bad([&](V v, O) { v.format = PixelFormat::RGBA; }));
    for (const int n : {0, -1, 101, INT_MAX, INT_MIN})
        assert(bad([&](V, O o) { o.quality = n; }));
    for (const int n : {-1, TJ_NUMSAMP, 99})
        assert(bad([&](V, O o) { o.subsampling = static_cast<Subsampling>(n); }));
    for (const int n : {-1, 65536})
        assert(bad([&](V, O o) { o.restartRows = n; }));
    assert(bad([&](V v, O o) { v.width = -5, v.pixels = {}, o.quality = 1000; }));

    // The biggest side is allowed, one more is not (above).
    const Image wide = picture(65500, 1, PixelFormat::Gray), high = picture(1, 65500, PixelFormat::Gray);
    assert(info(sameEncode(wide))->width == 65500 && info(sameEncode(high))->height == 65500);
}

// --- Decoding --------------------------------------------------------------------------------------------------------

constexpr std::size_t kMaxPixels = 1 << 16; // for damaged headers

// info() and decode(), with and without acceptDamaged, do what C does.
void sameDecode(const Bytes& file, DecodeOptions o = {})
{
    const C header = cHeader(file);
    const auto i = info(file);
    ++compared;
    if (header.width < 1 || (header.status == -1 && header.code == TJERR_FATAL)) {
        ++errors;
        assert(!i && i.error().code == errc::fatal && !i.error().message.empty());
        if (header.status == -1 && !file.empty())
            assert(i.error().message == header.text);
        for (const bool accept : {false, true}) {
            o.acceptDamaged = accept;
            const auto r = decode(file, o);
            assert(!r && is(r.error(), errc::fatal, i.error().message));
        }
        return;
    }
    const std::string headerDamage = header.status == -1 ? header.text : "";
    assert(i && i->width == header.width && i->height == header.height && i->damage == headerDamage);

    o.limits.maxPixels = kMaxPixels;
    for (const bool accept : {false, true}) {
        o.acceptDamaged = accept;
        largest = 0;
        const auto r = decode(file, o);
        if (static_cast<std::size_t>(header.width) * static_cast<std::size_t>(header.height) > kMaxPixels) {
            assert(!r && is(r.error(), errc::too_many_pixels, "the picture has more pixels than allowed"));
            assert(largest <= file.size() + 1000); // the profile and texts: nothing of the size in the header
            continue;
        }
        if (!headerDamage.empty() && !accept) {
            assert(!r && is(r.error(), errc::damaged, headerDamage));
            continue;
        }
        if (i->precision != 8) {
            assert(!r && r.error().code == errc::fatal);
            continue;
        }
        const C c = cDecode(file, o);
        const bool cmyk = (i->colorSpace == ColorSpace::CMYK || i->colorSpace == ColorSpace::YCCK) != (o.format == PixelFormat::CMYK);
        if (cmyk || c.refused || (i->lossless && o.scaleEighths != 8)) {
            assert(!r && isInvalid(r.error()));
            assert(!cmyk || c.refused || (c.status == -1 && c.text == "Unsupported color conversion request"));
            ++errors;
            continue;
        }
        if (c.status == 0 || (accept && c.code == TJERR_WARNING)) {
            assert(r && r->pixels == c.out && r->width == c.width && r->height == c.height && r->format == o.format);
            assert(r->stride == static_cast<std::size_t>(c.width) * bytesPerPixel(o.format));
            const char* const space = o.format == PixelFormat::Gray ? "GRAY" : o.format == PixelFormat::CMYK ? "CMYK" : "RGB ";
            assert(r->icc == (i->icc.size() >= 20 && asText(i->icc).substr(16, 4) == space ? i->icc : Bytes()));
            assert(r->damage == (c.status == 0 ? headerDamage : c.text));
        } else {
            ++errors;
            assert(!r && is(r.error(), c.code == TJERR_WARNING ? errc::damaged : errc::fatal, c.text));
        }
    }
}

Bytes losslessFile(const Image& i, int precision = 8)
{
    const C c = cEncode(i, {}, true, precision);
    assert(c.status == 0);
    return c.out;
}

void decoding()
{
    const Bytes photo = readFile("testorig.jpg"), arithmetic = readFile("testimgari.jpg"), photo12 = readFile("monkey12.jpg");
    const PixelFormat formats[] = {PixelFormat::Gray, PixelFormat::RGB, PixelFormat::BGR, PixelFormat::RGBA, PixelFormat::BGRA, PixelFormat::CMYK};

    // Every kind of file in every format. Those that do not fit are errors, the same as in C.
    std::vector<Bytes> files = {photo, arithmetic, photo12, readFile("testimgint.jpg"), losslessFile(picture(33, 17))};
    for (int s = 0; s < TJ_NUMSAMP; ++s) {
        files.push_back(sameEncode(picture(35, 37), with(static_cast<Subsampling>(s))));
        files.push_back(sameEncode(picture(35, 37), with(static_cast<Subsampling>(s), 90, true)));
    }
    files.push_back(sameEncode(picture(35, 37, PixelFormat::CMYK)));
    files.push_back(sameEncode(picture(35, 37, PixelFormat::Gray)));
    files.push_back(sameEncode(picture(1, 1)));
    for (const Bytes& file : files)
        for (const PixelFormat format : formats) {
            DecodeOptions o;
            o.format = format;
            sameDecode(file, o);
        }

    const Info i = *info(photo);
    assert(i.width == 227 && i.height == 149 && i.subsampling == Subsampling::S420 && i.colorSpace == ColorSpace::YCbCr);
    assert(i.precision == 8 && !i.lossless && !i.progressive && i.icc.empty() && i.damage.empty());
    assert(info(photo12)->precision == 12 && decode(photo12).error().code == errc::fatal);
    assert(info(sameEncode(picture(9, 9), with(Subsampling::S444, 75, true)))->progressive);
    assert(info(sameEncode(picture(9, 9, PixelFormat::CMYK)))->colorSpace == ColorSpace::YCCK);

    // CMYK asked as RGB is an error, also in a damaged file. C calls that a warning, and leaves the picture black.
    Bytes cmyk = sameEncode(picture(9, 9, PixelFormat::CMYK));
    cmyk.insert(cmyk.begin() + 2, 3, std::uint8_t{0});
    DecodeOptions accept;
    accept.acceptDamaged = true;
    assert(isInvalid(decode(cmyk, accept).error()) && cDecode(cmyk, accept).code == TJERR_WARNING);
    accept.format = PixelFormat::CMYK;
    assert(decode(cmyk, accept)->damage == "Corrupt JPEG data: 3 extraneous bytes before marker 0xee");

    // Lossless files give back the very same pixels, but not when there are fewer bits.
    const Image exact = picture(33, 17);
    assert(info(losslessFile(exact))->lossless && decode(losslessFile(exact))->pixels == exact.pixels);
    Image dark = exact;
    for (auto& p : dark.pixels)
        p &= 15;
    const Bytes fourBits = losslessFile(dark, 4);
    assert(cDecode(fourBits, {}).out == dark.pixels && info(fourBits)->precision == 4); // C: white is 15
    assert(decode(fourBits).error().code == errc::fatal);

    // All scales against all those of C.
    int count = 0;
    const tjscalingfactor* const known = tj3GetScalingFactors(&count);
    assert(count == 16);
    for (const Bytes& file : files) {
        if (info(file)->precision != 8 || info(file)->colorSpace == ColorSpace::YCCK)
            continue;
        for (int k = 0; k < count; ++k) {
            DecodeOptions o;
            o.scaleEighths = known[k].num * 8 / known[k].denom;
            const auto r = decode(file, o);
            if (info(file)->lossless && o.scaleEighths != 8) {
                assert(isInvalid(r.error()));
                continue;
            }
            const C c = cDecode(file, o);
            assert(c.status == 0 && r && r->pixels == c.out && r->width == c.width && r->height == c.height);
            ++compared;
        }
    }
    for (const int n : {0, -1, -8, 17, INT_MAX, INT_MIN}) {
        DecodeOptions o;
        o.scaleEighths = n;
        assert(isInvalid(decode(photo, o).error()));
    }

    // Crops: the same pixels, or an error where C has one.
    for (const Bytes& file : files) {
        const Info f = *info(file);
        if (f.precision != 8 || f.colorSpace == ColorSpace::YCCK)
            continue;
        for (const int eighths : {8, 4, 3, 16}) {
            const tjscalingfactor scale = cScale(eighths);
            const int width = TJSCALED(f.width, scale), height = TJSCALED(f.height, scale);
            const Rect rects[] = {{0, 0, width, height}, {0, 0, 1, 1}, {0, 5, width, 1}, {16, 3, width - 16, height - 3}, {32, 0, 3, 7},
                                  {8, 1, 5, 2}, {4, 0, 4, 4}, {1, 0, 2, 2}, {3, 0, 2, 2}, {width - 1, height - 1, 1, 1}};
            for (const Rect& rect : rects) {
                if (rect.x + rect.width > width || rect.y + rect.height > height || rect.width < 1 || rect.height < 1)
                    continue;
                DecodeOptions o;
                o.scaleEighths = eighths;
                o.crop = rect;
                const auto r = decode(file, o);
                if (f.lossless) {
                    assert(isInvalid(r.error()));
                    continue;
                }
                const C c = cDecode(file, o);
                ++compared;
                if (c.status == 0) {
                    assert(r && r->pixels == c.out && r->width == rect.width && r->height == rect.height);
                } else { // not at a multiple of the scaled block
                    ++errors;
                    assert(!r && isInvalid(r.error()) && r.error().message == c.text);
                }
            }
        }
    }
    const Rect outside[] = {{0, 0, 0, 0}, {0, 0, 0, 5}, {0, 0, 5, 0}, {0, 0, 228, 149}, {0, 0, 227, 150}, {16, 0, 212, 5}, {0, 1, 5, 149},
                            {-16, 0, 16, 16}, {0, -1, 5, 5}, {0, 0, -1, 5}, {0, 0, 5, -1}, {240, 0, 1, 1}, {16, 0, INT_MAX, 5},
                            {0, 16, 5, INT_MAX}, {INT_MAX, INT_MAX, INT_MAX, INT_MAX}, {INT_MIN, INT_MIN, INT_MIN, INT_MIN}};
    for (const Rect& rect : outside) {
        DecodeOptions o;
        o.crop = rect;
        assert(isInvalid(decode(photo, o).error()));
        TransformOptions t;
        t.crop = rect;
        assert(isInvalid(transform(photo, t).error()));
        errors += 2;
    }
}

// --- Bad files -------------------------------------------------------------------------------------------------------

void badFiles()
{
    sameDecode({});
    sameDecode(readFile("testorig.png"));
    sameDecode(Bytes(5000, 0));
    sameDecode(Bytes(5000, 0xFF));
    sameDecode({0xFF});
    sameDecode({0xFF, 0xD8});
    assert(info({}).error().message == "the data is empty");
    assert(info(readFile("testorig.png")).error().message == "Not a JPEG file: starts with 0x89 0x50");

    // C says OK to these two.
    const Bytes file = sameEncode(picture(33, 17));
    assert(cHeader(cut(file, 3)).status == 0 && cHeader(cut(file, 3)).width == -1);
    assert(is(info(cut(file, 3)).error(), errc::fatal, "Premature end of JPEG file"));
    const Bytes tables = {0xFF, 0xD8, 0xFF, 0xD9};
    assert(cHeader(tables).status == 0 && is(decode(tables).error(), errc::fatal, "the data has no picture, only tables"));

    // Cut at every byte, and every byte damaged in three ways.
    EncodeOptions restart = with(Subsampling::S422);
    restart.restartRows = 1;
    Image small = picture(24, 18);
    small.icc = profile("RGB ");
    DecodeOptions cropped, scaled;
    cropped.crop = Rect{16, 2, 8, 9};
    scaled.scaleEighths = 4;
    for (const EncodeOptions& o : {with(Subsampling::S420), with(Subsampling::S444, 50, true), restart}) {
        const Bytes good = sameEncode(small, o);
        for (std::size_t n = 0; n < good.size(); ++n) {
            const Bytes part = cut(good, n);
            for (const DecodeOptions& how : {DecodeOptions(), cropped, scaled})
                sameDecode(part, how);
            assert(!decode(part) || n >= good.size() - 2); // never a cut picture without an error
            assert(!transform(part) || n >= good.size() - 2);
            for (const int flip : {0xFF, 0x01, 0x80}) {
                Bytes bad = good;
                bad[n] = static_cast<std::uint8_t>(bad[n] ^ flip);
                for (const DecodeOptions& how : {DecodeOptions(), cropped, scaled})
                    sameDecode(bad, how);
                ++damaged;
                const auto r = decode(bad);
                if (r && r->pixels != decode(good)->pixels)
                    ++damagedButOk;
            }
        }
    }

    // One cut file, seen from both sides; then a good one, which must not remember anything.
    const Bytes photo = readFile("testorig.jpg"), half = cut(photo, photo.size() / 2);
    DecodeOptions accept;
    accept.acceptDamaged = true;
    assert(is(decode(half).error(), errc::damaged, "Premature end of JPEG file"));
    const Image whole = *decode(photo), upper = *decode(half, accept);
    assert(whole.damage.empty() && upper.damage == "Premature end of JPEG file" && upper.pixels.size() == whole.pixels.size());
    assert(std::memcmp(upper.pixels.data(), whole.pixels.data(), whole.stride * 30) == 0 && upper.pixels != whole.pixels);
    assert(decode(photo, accept)->pixels == whole.pixels && decode(photo, accept)->damage.empty());

    // What lies below a crop is not read, so damage there is not seen; the pixels are right. A progressive file is
    // always read to its end.
    DecodeOptions top;
    top.crop = Rect{0, 0, 227, 16};
    assert(decode(half, top)->pixels == decode(photo, top)->pixels && decode(half, top)->damage.empty());
    const Bytes progressive = sameEncode(whole, with(Subsampling::S420, 75, true));
    assert(is(decode(cut(progressive, progressive.size() / 2), top).error(), errc::damaged, "Premature end of JPEG file"));

    // A fatal error after a warning is still a warning for C. In the header that is no picture at all.
    Bytes both = {0xFF, 0xD8, 0, 0, 0xFF, 0xC5, 0, 2};
    assert(cHeader(both).status == -1 && cHeader(both).code == TJERR_WARNING && cHeader(both).width == -1);
    sameDecode(both);

    // The same after the header: a warning (three zeros before a marker), then a marker that ends it all. C calls that
    // a picture, and so it is one with acceptDamaged, but all black.
    Bytes black = sameEncode(picture(64, 64), with(Subsampling::S420, 75, true));
    std::size_t scan = frameHeader(black);
    for (int seen = 0; seen < 3; seen += black[scan] == 0xFF && black[scan + 1] == 0xDA)
        ++scan;
    black[scan + 1] = 0xC5;
    black.insert(black.begin() + static_cast<std::ptrdiff_t>(scan), 3, std::uint8_t{0});
    sameDecode(black);
    assert(decode(black).error().code == errc::damaged && decode(black, accept)->pixels == Bytes(64 * 64 * 3));
    assert(decode(black, accept)->damage == "Unsupported JPEG process: SOF type 0xc5");
    assert(is(transform(black).error(), errc::damaged, cTransform(black, {}).text)); // stops at the warning

    // Forged sizes. The defaults stop the biggest one; nothing is allocated for it.
    const Bytes bomb = withSize(file, 65500, 65500);
    largest = 0;
    assert(decode(bomb).error().code == errc::too_many_pixels && transform(bomb).error().code == errc::too_many_pixels);
    assert(largest < 1000 && info(bomb)->width == 65500);
    sameDecode(withSize(file, 65501, 1));
    sameDecode(withSize(file, 65535, 65535));
    sameDecode(withSize(file, 0, 17));
    sameDecode(withSize(file, 33, 0));
    sameDecode(withSize(file, 300, 200)); // more than there is

    if constexpr (sizeof(long) < sizeof(std::size_t)) // not read: there is no such memory behind it
        assert(info({file.data(), static_cast<std::size_t>(LONG_MAX) + 1}).error().message == "the data is over 2 GB");
}

void limits()
{
    const Bytes progressive = sameEncode(picture(40, 30), with(Subsampling::S420, 75, true));
    DecodeOptions o;
    TransformOptions t;
    o.limits.maxPixels = t.limits.maxPixels = 40 * 30;
    assert(decode(progressive, o) && transform(progressive, t));
    o.limits.maxPixels = t.limits.maxPixels = 40 * 30 - 1;
    assert(decode(progressive, o).error().code == errc::too_many_pixels);
    assert(transform(progressive, t).error().code == errc::too_many_pixels);

    o = {};
    t = {};
    int scans = 1;
    for (;; ++scans) { // how many the file has
        o.limits.maxScans = t.limits.maxScans = scans;
        const C c = cDecode(progressive, o);
        const auto r = decode(progressive, o);
        const auto turned = transform(progressive, t);
        if (c.status == 0) {
            assert(r && r->pixels == c.out && turned);
            break;
        }
        assert(is(r.error(), errc::fatal, c.text) && is(turned.error(), errc::fatal, c.text));
        assert(c.text == "Progressive JPEG image has more than " + std::to_string(scans) + " scans");
    }
    assert(scans == 10);

    const Bytes big = sameEncode(picture(1000, 800), with(Subsampling::S444, 75, true)); // 4.8 MB of coefficients
    o = {};
    t = {};
    o.limits.maxMemoryMB = t.limits.maxMemoryMB = 1;
    assert(is(decode(big, o).error(), errc::fatal, cDecode(big, o).text) && cDecode(big, o).status == -1);
    assert(is(transform(big, t).error(), errc::fatal, cTransform(big, t).text));
    o.limits.maxMemoryMB = t.limits.maxMemoryMB = 20;
    assert(decode(big, o) && transform(big, t));

    // C counts it in bytes in a long.
    o.limits.maxMemoryMB = t.limits.maxMemoryMB = 2047;
    assert(decode(progressive, o) && transform(progressive, t));
    o.limits.maxMemoryMB = t.limits.maxMemoryMB = 2048;
    if constexpr (LONG_MAX / 1048576 < INT_MAX) { // Windows
        for (const Error& e : {decode(progressive, o).error(), transform(progressive, t).error()})
            assert(isInvalid(e) && e.message.find("over 2047 where long has 32 bits") != e.message.npos);
    } else {
        assert(decode(progressive, o) && transform(progressive, t));
    }

    // Who sets nothing is protected too.
    assert(Limits().maxPixels == 100'000'000 && Limits().maxScans == 100 && Limits().maxMemoryMB == 0);
    assert(decode(withSize(progressive, 10000, 10001)).error().code == errc::too_many_pixels);
    std::size_t last = progressive.size() - 2; // the last scan, 100 times more
    while (progressive[last] != 0xFF || progressive[last + 1] != 0xDA)
        --last;
    Bytes scansBomb = cut(progressive, progressive.size() - 2);
    for (int n = 0; n < 100; ++n)
        scansBomb.insert(scansBomb.end(), progressive.begin() + static_cast<std::ptrdiff_t>(last), progressive.end() - 2);
    scansBomb.insert(scansBomb.end(), progressive.end() - 2, progressive.end());
    o = {};
    o.acceptDamaged = true; // a scan that repeats another is damage
    assert(is(decode(scansBomb, o).error(), errc::fatal, "Progressive JPEG image has more than 100 scans"));
    o.limits.maxScans = 0;
    assert(decode(scansBomb, o) && !decode(scansBomb, o)->damage.empty());

    for (const int n : {-1, INT_MIN}) {
        for (int Limits::*const field : {&Limits::maxScans, &Limits::maxMemoryMB}) {
            o = {};
            t = {};
            o.limits.*field = t.limits.*field = n;
            assert(isInvalid(decode(progressive, o).error()) && isInvalid(transform(progressive, t).error()));
        }
    }
}

// --- Transform -------------------------------------------------------------------------------------------------------

constexpr Operation kOperations[] = {Operation::Keep, Operation::FlipHorizontal, Operation::FlipVertical, Operation::Transpose,
                                     Operation::Transverse, Operation::Rotate90, Operation::Rotate180, Operation::Rotate270};

Bytes sameTransform(const Bytes& file, const TransformOptions& o)
{
    const C c = cTransform(file, o);
    const auto w = transform(file, o);
    assert(c.status == 0 && w && *w == c.out);
    ++compared;
    return *w;
}

// 4:4:4 with the factors 2x1 for all three components, 32x8 pixels of one color, made by hand. The Huffman codes are
// those of the standard: 00 is "the same as before", then 1010 (Y) or 00 (Cb, Cr) ends the block.
Bytes unusual444(int width)
{
    Bytes b = *encode(ImageView{Bytes(1536, 128), width, 8, 96, PixelFormat::RGB}, with(Subsampling::S444));
    const std::size_t frame = frameHeader(b);
    for (const std::size_t component : {0, 1, 2})
        b[frame + 11 + 3 * component] = 0x21;
    std::size_t scan = frame;
    while (b[scan + 1] != 0xDA)
        scan += 2 + (static_cast<std::size_t>(b[scan + 2]) << 8 | b[scan + 3]);
    b.resize(scan + 14);
    std::string bits;
    for (int mcu = 0; mcu < (width + 15) / 16; ++mcu)
        bits += "0010100010100000000000000000"; // Y Y Cb Cb Cr Cr
    bits.resize((bits.size() + 7) / 8 * 8, '1');
    for (std::size_t n = 0; n < bits.size(); n += 8)
        b.push_back(static_cast<std::uint8_t>(std::stoi(bits.substr(n, 8), nullptr, 2)));
    b.push_back(0xFF);
    b.push_back(0xD9);
    return b;
}

void transforms()
{
    for (const auto& size : {std::array<int, 2>{64, 96}, {70, 75}, {33, 64}, {64, 33}})
        for (int s = 0; s < TJ_NUMSAMP; ++s)
            for (const Operation op : kOperations)
                for (const bool gray : {false, true}) {
                    const Bytes file = sameEncode(picture(size[0], size[1]), with(static_cast<Subsampling>(s)));
                    const bool swap = op == Operation::Transpose || op == Operation::Transverse || op == Operation::Rotate90 || op == Operation::Rotate270;
                    const int blockWidth = gray ? 8 : tjMCUWidth[s], blockHeight = gray ? 8 : tjMCUHeight[s];
                    const bool xMoves = op == Operation::FlipHorizontal || op == Operation::Rotate180 || op == Operation::Rotate270 || op == Operation::Transverse;
                    const bool yMoves = op == Operation::FlipVertical || op == Operation::Rotate180 || op == Operation::Rotate90 || op == Operation::Transverse;
                    const bool perfect = !(xMoves && size[0] % blockWidth) && !(yMoves && size[1] % blockHeight);
                    TransformOptions o;
                    o.operation = op;
                    o.gray = gray;
                    if (perfect) {
                        const Info turned = *info(sameTransform(file, o));
                        assert(turned.width == size[swap] && turned.height == size[!swap]);
                        assert((turned.subsampling == Subsampling::Gray) == (gray || s == TJSAMP_GRAY));
                    } else { // C leaves garbage at the edge
                        assert(isInvalid(transform(file, o).error()) && cTransform(file, o).status == 0);
                        ++errors;
                    }
                    o.trim = true; // the same file as with C's TJXOPT_TRIM
                    const Info trimmed = *info(sameTransform(file, o));
                    const int width = xMoves ? size[0] / blockWidth * blockWidth : size[0];
                    const int height = yMoves ? size[1] / blockHeight * blockHeight : size[1];
                    assert(trimmed.width == (swap ? height : width) && trimmed.height == (swap ? width : height));

                    // A crop, at the blocks of the turned picture. One pixel off is an error, in C too.
                    const int stepX = swap ? blockHeight : blockWidth, stepY = swap ? blockWidth : blockHeight;
                    o.crop = Rect{stepX, stepY, trimmed.width - stepX, trimmed.height - stepY};
                    if (o.crop->width > 0 && o.crop->height > 0) {
                        const Info part = *info(sameTransform(file, o));
                        assert(part.width == o.crop->width && part.height == o.crop->height);
                        for (int Rect::*const start : {&Rect::x, &Rect::y}) {
                            TransformOptions off = o;
                            (*off.crop).*start -= 1;
                            assert(isInvalid(transform(file, off).error()) && cTransform(file, off).status == -1);
                            ++errors;
                        }
                    }
                }

    // Other options, and other kinds of files.
    const Bytes photo = readFile("testorig.jpg");
    TransformOptions progressive, optimize, restart;
    progressive.progressive = optimize.optimize = true;
    restart.restartRows = 2;
    const Bytes plain = sameTransform(photo, {});
    for (const TransformOptions& o : {progressive, optimize, restart})
        assert(sameTransform(photo, o) != plain && decode(sameTransform(photo, o))->pixels == decode(photo)->pixels);
    assert(info(sameTransform(photo, progressive))->progressive);
    assert(!info(sameTransform(sameTransform(photo, progressive), {}))->progressive); // not taken from the file
    sameTransform(readFile("testimgari.jpg"), {});
    sameTransform(readFile("monkey12.jpg"), {});
    sameTransform(sameEncode(picture(48, 48, PixelFormat::CMYK)), {});
    restart.restartRows = 65536;
    assert(isInvalid(transform(photo, restart).error()));

    TransformOptions o;
    for (const Bytes& file : {losslessFile(picture(16, 16)), readFile("testorig.png"), Bytes{}, cut(photo, 3000)}) {
        const C c = cTransform(file, o);
        const auto r = transform(file, o);
        assert(c.status == -1 && !r && r.error().code == (file.size() == 3000 ? errc::damaged : errc::fatal));
        assert(file.empty() || r.error().message == c.text);
        ++errors;
    }
    o.gray = true; // not from CMYK
    const Bytes cmyk = sameEncode(picture(48, 48, PixelFormat::CMYK));
    assert(is(transform(cmyk, o).error(), errc::fatal, cTransform(cmyk, o).text) && cTransform(cmyk, o).status == -1);

    // Smaller than one block: C trims nothing, flips nothing, and says OK.
    o = {};
    o.operation = Operation::FlipHorizontal;
    o.trim = true;
    const Bytes narrow = sameEncode(picture(7, 40));
    assert(cTransform(narrow, o).status == 0 && info(cTransform(narrow, o).out)->width == 7);
    assert(isInvalid(transform(narrow, o).error()));

    // Bigger than the picture: C makes a bigger one.
    o = {};
    o.crop = Rect{0, 0, 48, 48};
    const Bytes tiny = sameEncode(picture(32, 32));
    assert(info(cTransform(tiny, o).out)->width == 48 && isInvalid(transform(tiny, o).error()));

    // 4:4:4 with blocks of 16 pixels, which looks like 4:4:4 with blocks of 8.
    const Bytes odd = unusual444(32);
    assert(decode(odd) && info(odd)->subsampling == Subsampling::S444);
    sameTransform(odd, {});
    o.crop = Rect{8, 0, 8, 8};
    assert(info(cTransform(odd, o).out)->width == 16 && transform(odd, o).error().code == errc::fatal);
    o.crop = Rect{16, 0, 16, 8};
    sameTransform(odd, o);
    o = {};
    o.operation = Operation::FlipHorizontal;
    o.trim = true;
    assert(transform(unusual444(24), o).error().code == errc::fatal); // 24 is 3 blocks of 8, but 1.5 of 16
    o.trim = false;
    assert(is(transform(unusual444(24), o).error(), errc::fatal, "tj3Transform(): Transform is not perfect"));
}

// --- Color profiles and other markers --------------------------------------------------------------------------------

void profiles()
{
    Image i;
    for (const bool cmyk : {false, true}) { // 28 KB for RGB, and 557 KB in 9 markers for CMYK
        DecodeOptions same;
        same.format = cmyk ? PixelFormat::CMYK : PixelFormat::RGB;
        i = picture(33, 17, same.format);
        i.icc = readFile(cmyk ? "test1.icc" : "test3.icc");
        const Bytes file = sameEncode(i);
        assert(info(file)->icc == i.icc && decode(file, same)->icc == i.icc);
        assert(info(*encode(*decode(file, same)))->icc == i.icc); // goes along by itself
        TransformOptions o;
        for (const Markers m : {Markers::Keep, Markers::IccOnly, Markers::Drop}) {
            o.markers = m;
            assert(info(sameTransform(file, o))->icc == (m == Markers::Drop ? Bytes() : i.icc));
        }
    }

    // A profile stays only with the kind of pixels it is for: another program could not use it with others.
    const Bytes rgb = profile("RGB "), gray = profile("GRAY");
    Image color = picture(33, 17), dark = picture(33, 17, PixelFormat::Gray);
    color.icc = rgb;
    dark.icc = gray;
    const Bytes colorFile = sameEncode(color), darkFile = sameEncode(dark);
    for (const PixelFormat format : {PixelFormat::Gray, PixelFormat::RGB, PixelFormat::BGR, PixelFormat::RGBA, PixelFormat::BGRA}) {
        DecodeOptions d;
        d.format = format;
        assert(decode(colorFile, d)->icc == (format == PixelFormat::Gray ? Bytes() : rgb) && info(colorFile)->icc == rgb);
        assert(decode(darkFile, d)->icc == (format == PixelFormat::Gray ? gray : Bytes()) && info(darkFile)->icc == gray);
    }
    for (const PixelFormat format : {PixelFormat::RGB, PixelFormat::BGRA}) { // a gray file from color pixels
        Image from = picture(33, 17, format);
        const Bytes noProfile = sameEncode(from, with(Subsampling::Gray));
        from.icc = rgb;
        assert(contains(cEncode(from, with(Subsampling::Gray)).out, "ICC_PROFILE"));
        assert(*encode(from, with(Subsampling::Gray)) == noProfile);
        from.icc = gray;
        assert(info(sameEncode(from, with(Subsampling::Gray)))->icc == gray);
    }
    dark.icc = rgb; // gray pixels with a wrong profile: the caller's choice, stored as it is
    assert(info(sameEncode(dark))->icc == rgb);
    color.icc = cut(rgb, 19); // too short to say
    assert(decode(sameEncode(color))->icc.empty());
    TransformOptions toGray;
    toGray.gray = true;
    for (const Markers m : {Markers::Keep, Markers::IccOnly, Markers::Drop}) {
        toGray.markers = m;
        const Bytes tagged = withMarker(withMarker(colorFile, 0xE1, std::string("Exif\0\0private", 13)), 0xFE, "a comment");
        const Bytes out = *transform(tagged, toGray);
        assert(info(out)->icc.empty() && info(out)->colorSpace == ColorSpace::Gray);
        assert(contains(out, "private") == (m == Markers::Keep) && contains(out, "a comment") == (m == Markers::Keep));
        TransformOptions reference = toGray;
        if (m == Markers::Keep)
            reference.markers = static_cast<Markers>(3); // in C: all but the profile
        else
            reference.markers = Markers::Drop;
        assert(out == cTransform(tagged, reference).out);
        assert(info(sameTransform(darkFile, toGray))->icc == (m == Markers::Drop ? Bytes() : gray));
        toGray.gray = false;
        assert(info(sameTransform(colorFile, toGray))->icc == (m == Markers::Drop ? Bytes() : rgb));
        toGray.gray = true;
    }
    const Bytes phoneGray = withMarker(sameEncode(picture(33, 17)), 0xE2, std::string_view("MPF\0more", 8));
    toGray.markers = Markers::Keep;
    assert(contains(sameTransform(phoneGray, toGray), "MPF")); // no profile: nothing is left out

    i = picture(33, 17);
    i.icc.assign(255 * 65519, 5); // the most there can be
    assert(info(*encode(i))->icc == i.icc);
    i.icc.push_back(5);
    assert(isInvalid(encode(i).error()) && cEncode(i, {}).status == -1);

    const Bytes plain = sameEncode(picture(33, 17));
    const Bytes tagged = withMarker(withMarker(plain, 0xE1, std::string("Exif\0\0private", 13)), 0xFE, "a comment");
    TransformOptions o;
    const Bytes kept = sameTransform(tagged, o);
    assert(contains(kept, "private") && contains(kept, "a comment"));
    o.markers = Markers::IccOnly;
    const Bytes dropped = sameTransform(tagged, o);
    assert(!contains(dropped, "private") && !contains(dropped, "a comment"));

    // Exif first, as in a photo. Dropping it must not drop the JFIF header, which has the resolution.
    const Bytes photo = withMarker(plain, 0xE1, std::string("Exif\0\0private", 13));
    for (const Markers m : {Markers::Keep, Markers::IccOnly, Markers::Drop}) {
        o.markers = m;
        assert(contains(sameTransform(photo, o), "JFIF"));
    }

    // Other segments can have the number of the profile. C copies them with it.
    const Bytes phone = withMarker(plain, 0xE2, std::string_view("MPF\0more", 8));
    o.markers = Markers::IccOnly;
    assert(contains(cTransform(phone, o).out, "MPF") && *transform(phone, o) == plain);
    o.markers = static_cast<Markers>(5);
    assert(isInvalid(transform(plain, o).error()));

    // A broken profile (the second of three markers, alone): the picture is fine, but the profile is lost.
    const Bytes broken = withMarker(plain, 0xE2, std::string_view("ICC_PROFILE\0\2\3data", 18));
    sameDecode(broken);
    DecodeOptions accept;
    accept.acceptDamaged = true;
    const std::string why = info(broken)->damage;
    assert(!why.empty() && is(decode(broken).error(), errc::damaged, why) && is(transform(broken).error(), errc::damaged, why));
    o.markers = Markers::Drop; // then nobody needs the profile
    assert(sameTransform(broken, o) == plain);
    const Image image = *decode(broken, accept);
    assert(image.damage == why && image.icc.empty() && image.pixels == decode(plain)->pixels);
}

// --- C++ -------------------------------------------------------------------------------------------------------------

void cplusplus()
{
    static_assert(std::is_error_code_enum_v<errc>);
    assert(std::string_view(category().name()) == "turbojpeg");
    for (const errc e : {errc::fatal, errc::damaged, errc::too_many_pixels}) {
        const std::error_code code = e;
        assert(code && code == e && code.message() != "unknown error"); // C's TJERR_WARNING is 0, which would be "no error"
    }
    assert(category().message(99) == "unknown error");
    try {
        orThrow(info("not a JPEG file"));
        assert(false);
    } catch (const std::system_error& e) {
        assert(e.code() == errc::fatal && std::strstr(e.what(), "Not a JPEG file: starts with 0x6e 0x6f"));
    }

    // Plain std types in, without casts.
    const Bytes file = *encode(picture(9, 9));
    const std::string text(asText(file));
    assert(info(text)->width == 9 && info(std::string_view(text))->width == 9);
    assert(info({file.data(), file.size()})->width == 9 && info(span<const std::uint8_t>(file))->width == 9);
    static_assert(!std::is_constructible_v<Input, const char*> && !std::is_constructible_v<Input, char (&)[8]>);
    static_assert(!std::is_constructible_v<Input, std::nullptr_t> && !std::is_constructible_v<Input, std::vector<int>>);

    // No leak when a std::vector gets no memory (the leak checker in CI watches).
    const Bytes big = *encode(picture(200, 200));
    int thrown = 0;
    failOver = 5000;
    for (int n = 0; n < 3; ++n)
        try {
            if (n == 0)
                (void)decode(big);
            else if (n == 1)
                (void)transform(big);
            else
                (void)encode({big, 80, 60, 80, PixelFormat::Gray}, with(Subsampling::Gray, 100));
        } catch (const std::bad_alloc&) {
            ++thrown;
        }
    failOver = SIZE_MAX;
    assert(big.size() > 5000 && thrown >= 2);

    // Many threads at once; each call has its own handle.
    const Bytes expected = cEncode(picture(65, 33), {}).out;
    std::atomic<int> right{0};
    std::vector<std::thread> pool;
    for (int n = 0; n < 4; ++n)
        pool.emplace_back([&] {
            for (int k = 0; k < 50; ++k)
                right += *encode(picture(65, 33)) == expected && info("bad").error().message == "Not a JPEG file: starts with 0x62 0x61";
        });
    for (std::thread& t : pool)
        t.join();
    assert(right == 200);
}

} // namespace

int main()
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    cplusplus();
    encoding();
    std::printf("encode same as C API: %d cases (%d errors)\n", compared, errors);
    decoding();
    limits();
    std::printf("and info, decode: %d cases (%d errors)\n", compared, errors);
    badFiles();
    std::printf("and bad files: %d cases (%d errors); %d of %d damaged files decode to other pixels without an error\n", compared, errors, damagedButOk, damaged);
    transforms();
    profiles();
    std::printf("and transform: %d cases (%d errors)\nall tests passed\n", compared, errors);
}
