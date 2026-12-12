// mxl-replay-harness: compares two PPM frames on their luma (PSNR, SSIM; exits 0 from 40 dB). It rendered the
// CPU port of the interpolation too, until that was removed in 1.8.7-lm.40 (IMPLEMENTATION_PLAN.md deviation 96):
// the interpolation runs on the GPU only.

#include <cmath>
#include <cstddef>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace
{
struct Luma
{
    int width = 0;
    int height = 0;
    std::vector<float> y; // 0..1
};

Luma loadPpm(std::string const& path)
{
    std::ifstream in(path, std::ios::binary);
    std::string magic;
    int width = 0;
    int height = 0;
    int maxValue = 0;
    in >> magic >> width >> height >> maxValue;
    in.get();
    Luma frame;
    if (!in || magic != "P6" || width <= 0 || height <= 0)
    {
        return frame;
    }
    frame.width = width;
    frame.height = height;
    frame.y.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (auto& sample : frame.y)
    {
        unsigned char rgb[3] = {};
        in.read(reinterpret_cast<char*>(rgb), 3);
        sample = (0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]) / 255.f;
    }
    return frame;
}

// 8-bit PSNR on the luma.
double psnr(Luma const& a, Luma const& b)
{
    double mse = 0.0;
    for (std::size_t i = 0; i < a.y.size(); ++i)
    {
        double const d = (static_cast<double>(a.y[i]) - static_cast<double>(b.y[i])) * 255.0;
        mse += d * d;
    }
    mse /= static_cast<double>(a.y.size());
    return mse <= 1e-12 ? 99.0 : 10.0 * std::log10((255.0 * 255.0) / mse);
}

// Mean SSIM over 8×8 windows of the luma.
double ssim(Luma const& a, Luma const& b)
{
    constexpr int kWindow = 8;
    double sum = 0.0;
    int windows = 0;
    for (int y = 0; y + kWindow <= a.height; y += kWindow)
    {
        for (int x = 0; x + kWindow <= a.width; x += kWindow)
        {
            auto at = [&](Luma const& f, int xx, int yy) { return static_cast<double>(f.y[static_cast<std::size_t>((y + yy) * f.width + x + xx)]); };
            double muA = 0.0;
            double muB = 0.0;
            constexpr int count = kWindow * kWindow;
            for (int yy = 0; yy < kWindow; ++yy)
            {
                for (int xx = 0; xx < kWindow; ++xx)
                {
                    muA += at(a, xx, yy);
                    muB += at(b, xx, yy);
                }
            }
            muA /= count;
            muB /= count;
            double varA = 0.0;
            double varB = 0.0;
            double cov = 0.0;
            for (int yy = 0; yy < kWindow; ++yy)
            {
                for (int xx = 0; xx < kWindow; ++xx)
                {
                    double const da = at(a, xx, yy) - muA;
                    double const db = at(b, xx, yy) - muB;
                    varA += da * da;
                    varB += db * db;
                    cov += da * db;
                }
            }
            varA /= count;
            varB /= count;
            cov /= count;
            constexpr double c1 = 0.01 * 0.01;
            constexpr double c2 = 0.03 * 0.03;
            sum += ((2.0 * muA * muB + c1) * (2.0 * cov + c2)) / ((muA * muA + muB * muB + c1) * (varA + varB + c2));
            ++windows;
        }
    }
    return windows > 0 ? sum / static_cast<double>(windows) : 0.0;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 4 || std::string(argv[1]) != "--compare")
    {
        std::cerr << "usage: mxl-replay-harness --compare <a.ppm> <b.ppm>\n";
        return 2;
    }
    auto const a = loadPpm(argv[2]);
    auto const b = loadPpm(argv[3]);
    if (a.y.empty() || a.width != b.width || a.height != b.height)
    {
        std::cerr << "the frames must be P6 PPM files of the same size\n";
        return 2;
    }
    double const p = psnr(a, b);
    std::cout << "psnr " << p << "\nssim " << ssim(a, b) << "\n";
    return p >= 40.0 ? 0 : 1;
}
