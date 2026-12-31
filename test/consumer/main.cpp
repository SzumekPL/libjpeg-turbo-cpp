#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break turbojpeg.hpp
#endif
#include <turbojpeg.hpp>

int main()
{
    const turbojpeg::Bytes white(16 * 8 * 3, 255);
    const auto file = turbojpeg::encode({white, 16, 8, 16 * 3, turbojpeg::PixelFormat::RGB});
    if (!file)
        return 1;
    turbojpeg::TransformOptions turn;
    turn.operation = turbojpeg::Operation::Rotate90;
    turn.gray = true;
    const auto turned = turbojpeg::transform(*file, turn);
    if (!turned)
        return 1;
    const auto image = turbojpeg::decode(*turned);
    return image && image->width == 8 && image->height == 16 && image->pixels == white ? 0 : 1;
}
