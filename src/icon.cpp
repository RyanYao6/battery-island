#include "icon.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace {

/// 以 16px 为设计基准；绘制时按 size/16 放大 4 倍再缩回去做抗锯齿。
constexpr float kBase = 16.0f;
constexpr int kSuperSample = 4;

struct Canvas {
    int w = 0;
    int h = 0;
    std::vector<unsigned char> data;

    Canvas(int width, int height) : w(width), h(height), data(size_t(width) * height * 4, 0) {}

    void Blend(int x, int y, const unsigned char c[4]) {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        const size_t i = (size_t(y) * w + x) * 4;
        if (c[3] == 0) return;
        const float a = c[3] / 255.0f;
        for (int k = 0; k < 3; ++k) {
            data[i + k] = static_cast<unsigned char>(c[k] * a + data[i + k] * (1.0f - a));
        }
        data[i + 3] = (std::max)(data[i + 3], c[3]);
    }

    /// 圆角矩形，边界按像素中心判断，画出来是硬边 —— 缩小后会自然变柔和。
    void RoundRect(float x0, float y0, float x1, float y1, float radius,
                   const unsigned char c[4]) {
        const int ix0 = static_cast<int>(x0);
        const int iy0 = static_cast<int>(y0);
        const int ix1 = static_cast<int>(x1 + 0.5f);
        const int iy1 = static_cast<int>(y1 + 0.5f);
        for (int y = iy0; y < iy1; ++y) {
            for (int x = ix0; x < ix1; ++x) {
                const float px = x + 0.5f;
                const float py = y + 0.5f;
                const float cx = (std::min)((std::max)(px, x0 + radius), x1 - radius);
                const float cy = (std::min)((std::max)(py, y0 + radius), y1 - radius);
                const float dx = px - cx;
                const float dy = py - cy;
                if (dx * dx + dy * dy <= radius * radius) Blend(x, y, c);
            }
        }
    }

    void Disc(float cx, float cy, float radius, const unsigned char c[4]) {
        for (int y = static_cast<int>(cy - radius); y <= static_cast<int>(cy + radius); ++y) {
            for (int x = static_cast<int>(cx - radius); x <= static_cast<int>(cx + radius); ++x) {
                const float dx = x + 0.5f - cx;
                const float dy = y + 0.5f - cy;
                if (dx * dx + dy * dy <= radius * radius) Blend(x, y, c);
            }
        }
    }
};

void BatteryColor(int percent, unsigned char out[4]) {
    if (percent < 20) {
        out[0] = 229; out[1] = 77; out[2] = 66;
    } else if (percent < 40) {
        out[0] = 236; out[1] = 154; out[2] = 44;
    } else {
        out[0] = 22; out[1] = 160; out[2] = 118;
    }
    out[3] = 255;
}

/// 4 倍图 → 目标尺寸，按 alpha 加权平均，避免透明边缘发黑。
std::vector<unsigned char> Downsample(const Canvas& src, int size) {
    std::vector<unsigned char> out(size_t(size) * size * 4, 0);
    const int block = kSuperSample;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            float r = 0, g = 0, b = 0, a = 0;
            for (int by = 0; by < block; ++by) {
                for (int bx = 0; bx < block; ++bx) {
                    const int sx = x * block + bx;
                    const int sy = y * block + by;
                    const size_t i = (size_t(sy) * src.w + sx) * 4;
                    const float alpha = src.data[i + 3] / 255.0f;
                    r += src.data[i + 0] * alpha;
                    g += src.data[i + 1] * alpha;
                    b += src.data[i + 2] * alpha;
                    a += alpha;
                }
            }
            const size_t o = (size_t(y) * size + x) * 4;
            if (a > 0.0001f) {
                out[o + 0] = static_cast<unsigned char>(r / a);
                out[o + 1] = static_cast<unsigned char>(g / a);
                out[o + 2] = static_cast<unsigned char>(b / a);
            }
            out[o + 3] = static_cast<unsigned char>((std::min)(255.0f, a * 255.0f / (block * block)));
        }
    }
    return out;
}

std::vector<unsigned char> RenderBattery(int percent, int size) {
    const int big = size * kSuperSample;
    const float k = big / kBase;  // 16px 设计 → 超采样画布
    auto S = [k](float v) { return v * k; };

    Canvas canvas(big, big);
    const unsigned char rim[4] = {122, 136, 155, 255};
    const unsigned char inner[4] = {250, 251, 253, 255};

    // 正极帽 + 外壳 + 内底
    canvas.RoundRect(S(13.0f), S(6.4f), S(15.0f), S(9.6f), S(0.9f), rim);
    canvas.RoundRect(S(1.0f), S(4.0f), S(13.0f), S(12.0f), S(2.0f), rim);
    canvas.RoundRect(S(2.5f), S(5.5f), S(11.5f), S(10.5f), S(1.2f), inner);

    if (percent < 0) {
        const unsigned char dot[4] = {186, 196, 208, 255};
        canvas.Disc(S(7.0f), S(8.0f), S(1.6f), dot);
    } else {
        const int p = (std::min)(percent, 100);
        const float left = 3.4f;
        const float width = 7.2f;
        const float filled = width * p / 100.0f;
        if (filled > 0.1f) {
            unsigned char color[4];
            BatteryColor(p, color);
            canvas.RoundRect(S(left), S(6.3f), S(left + filled), S(9.7f),
                             S((std::min)(0.8f, filled / 2)), color);
        }
    }
    return Downsample(canvas, size);
}

}  // namespace

HICON CreateBatteryIcon(int percent, int size) {
    if (size <= 0) size = 16;
    const std::vector<unsigned char> rgba = RenderBattery(percent, size);

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;  // 负高度 = 自上而下
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!color || !bits) {
        if (color) DeleteObject(color);
        return nullptr;
    }

    auto* dst = static_cast<unsigned char*>(bits);
    for (int i = 0; i < size * size; ++i) {
        dst[i * 4 + 0] = rgba[size_t(i) * 4 + 2];
        dst[i * 4 + 1] = rgba[size_t(i) * 4 + 1];
        dst[i * 4 + 2] = rgba[size_t(i) * 4 + 0];
        dst[i * 4 + 3] = rgba[size_t(i) * 4 + 3];
    }

    const int stride = (size + 15) / 16 * 2;
    std::vector<unsigned char> mask(size_t(stride) * size, 0);
    HBITMAP mask_bitmap = CreateBitmap(size, size, 1, 1, mask.data());

    ICONINFO icon_info{};
    icon_info.fIcon = TRUE;
    icon_info.hbmMask = mask_bitmap;
    icon_info.hbmColor = color;
    HICON icon = CreateIconIndirect(&icon_info);

    DeleteObject(color);
    if (mask_bitmap) DeleteObject(mask_bitmap);
    return icon;
}
