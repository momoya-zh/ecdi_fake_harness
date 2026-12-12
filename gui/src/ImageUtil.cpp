#include "ImageUtil.h"

#include "AppInternal.h"
#include "ECDI/Decode/ImageDecoder.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <wincodec.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>

namespace harness::img {

namespace {

void FixZeroAlphaInPlace(std::vector<uint8_t>& bgra, int w, int h) {
    if (w <= 0 || h <= 0) return;
    const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (bgra.size() < pxCount * 4) return;
    bool anyAlpha = false;
    for (size_t i = 0; i < pxCount; ++i) {
        if (bgra[i * 4 + 3] != 0) {
            anyAlpha = true;
            break;
        }
    }
    if (!anyAlpha) {
        for (size_t i = 0; i < pxCount; ++i) {
            bgra[i * 4 + 3] = 255;
        }
    }
}

struct ScopedComInit {
    HRESULT hr = E_FAIL;
    bool shouldUninit = false;
    ScopedComInit() {
        hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            shouldUninit = true;
        }
    }
    ~ScopedComInit() {
        if (shouldUninit) {
            CoUninitialize();
        }
    }
    bool ok() const { return SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE; }
};

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ~ComPtr() {
        if (ptr) ptr->Release();
    }
    T** put() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
        return &ptr;
    }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

}  // namespace

bool IsImageExtension(const std::string& extUtf8) {
    std::string lower;
    lower.reserve(extUtf8.size());
    for (unsigned char c : extUtf8) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    return lower == ".png" || lower == ".jpg" || lower == ".jpeg" ||
           lower == ".gif" || lower == ".webp" || lower == ".bmp";
}

bool ProbeImageDimensions(const std::filesystem::path& path,
                          uint32_t& outW,
                          uint32_t& outH,
                          std::string& errOut) {
    outW = 0;
    outH = 0;
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        errOut = "无法打开图片文件";
        return false;
    }
    std::vector<uint8_t> buf(65536);
    f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    buf.resize(static_cast<size_t>(f.gcount()));
    if (buf.size() < 10) {
        errOut = "图片文件过小或已损坏";
        return false;
    }

    // PNG: 8-byte signature + IHDR (width/height big-endian at 16..23)
    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (buf.size() >= 24 && std::memcmp(buf.data(), kPngSig, 8) == 0 &&
        std::memcmp(buf.data() + 12, "IHDR", 4) == 0) {
        outW = (uint32_t(buf[16]) << 24) | (uint32_t(buf[17]) << 16) |
               (uint32_t(buf[18]) << 8) | uint32_t(buf[19]);
        outH = (uint32_t(buf[20]) << 24) | (uint32_t(buf[21]) << 16) |
               (uint32_t(buf[22]) << 8) | uint32_t(buf[23]);
        return outW > 0 && outH > 0;
    }

    // GIF: GIF87a / GIF89a + little-endian uint16 width/height at 6..9
    if (buf.size() >= 10 &&
        (std::memcmp(buf.data(), "GIF87a", 6) == 0 || std::memcmp(buf.data(), "GIF89a", 6) == 0)) {
        outW = uint32_t(buf[6]) | (uint32_t(buf[7]) << 8);
        outH = uint32_t(buf[8]) | (uint32_t(buf[9]) << 8);
        return outW > 0 && outH > 0;
    }

    // BMP: 'BM' + DIB header
    if (buf.size() >= 26 && buf[0] == 'B' && buf[1] == 'M') {
        const uint32_t dibSize = uint32_t(buf[14]) | (uint32_t(buf[15]) << 8) |
                                 (uint32_t(buf[16]) << 16) | (uint32_t(buf[17]) << 24);
        if (dibSize >= 40) {
            const int32_t w = static_cast<int32_t>(
                uint32_t(buf[18]) | (uint32_t(buf[19]) << 8) |
                (uint32_t(buf[20]) << 16) | (uint32_t(buf[21]) << 24));
            const int32_t h = static_cast<int32_t>(
                uint32_t(buf[22]) | (uint32_t(buf[23]) << 8) |
                (uint32_t(buf[24]) << 16) | (uint32_t(buf[25]) << 24));
            if (w > 0 && h != 0) {
                outW = static_cast<uint32_t>(w);
                outH = static_cast<uint32_t>(h < 0 ? -int64_t(h) : int64_t(h));
                return true;
            }
        } else if (dibSize == 12 && buf.size() >= 22) {
            outW = uint32_t(buf[18]) | (uint32_t(buf[19]) << 8);
            outH = uint32_t(buf[20]) | (uint32_t(buf[21]) << 8);
            return outW > 0 && outH > 0;
        }
    }

    // WebP: RIFF....WEBP
    if (buf.size() >= 25 && std::memcmp(buf.data(), "RIFF", 4) == 0 &&
        std::memcmp(buf.data() + 8, "WEBP", 4) == 0) {
        if (std::memcmp(buf.data() + 12, "VP8 ", 4) == 0 && buf.size() >= 30 &&
            buf[23] == 0x9D && buf[24] == 0x01 && buf[25] == 0x2A) {
            outW = uint32_t(buf[26]) | (uint32_t(buf[27] & 0x3F) << 8);
            outH = uint32_t(buf[28]) | (uint32_t(buf[29] & 0x3F) << 8);
            return outW > 0 && outH > 0;
        }
        if (std::memcmp(buf.data() + 12, "VP8L", 4) == 0 && buf[20] == 0x2F) {
            const uint32_t bits = uint32_t(buf[21]) | (uint32_t(buf[22]) << 8) |
                                  (uint32_t(buf[23]) << 16) | (uint32_t(buf[24]) << 24);
            outW = (bits & 0x3FFFU) + 1U;
            outH = ((bits >> 14) & 0x3FFFU) + 1U;
            return outW > 0 && outH > 0;
        }
        if (std::memcmp(buf.data() + 12, "VP8X", 4) == 0 && buf.size() >= 30) {
            outW = (uint32_t(buf[24]) | (uint32_t(buf[25]) << 8) | (uint32_t(buf[26]) << 16)) + 1U;
            outH = (uint32_t(buf[27]) | (uint32_t(buf[28]) << 8) | (uint32_t(buf[29]) << 16)) + 1U;
            return outW > 0 && outH > 0;
        }
    }

    // JPEG: FF D8 -> walk markers
    if (buf[0] == 0xFF && buf[1] == 0xD8) {
        size_t pos = 2;
        while (pos + 4 <= buf.size()) {
            if (buf[pos] != 0xFF) {
                ++pos;
                continue;
            }
            while (pos < buf.size() && buf[pos] == 0xFF) ++pos;
            if (pos >= buf.size()) break;
            const uint8_t marker = buf[pos++];
            if (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD9) || marker == 0x01) {
                if (marker == 0xD9 || marker == 0xDA) break;
                continue;
            }
            if (pos + 2 > buf.size()) break;
            const uint16_t segLen = (uint16_t(buf[pos]) << 8) | uint16_t(buf[pos + 1]);
            if (segLen < 2 || pos + segLen > buf.size()) break;
            const bool isSof = (marker >= 0xC0 && marker <= 0xC3) ||
                               (marker >= 0xC5 && marker <= 0xC7) ||
                               (marker >= 0xC9 && marker <= 0xCB) ||
                               (marker >= 0xCD && marker <= 0xCF);
            if (isSof && segLen >= 7) {
                outH = (uint32_t(buf[pos + 3]) << 8) | uint32_t(buf[pos + 4]);
                outW = (uint32_t(buf[pos + 5]) << 8) | uint32_t(buf[pos + 6]);
                return outW > 0 && outH > 0;
            }
            pos += segLen;
        }
    }

    // Fallback: WIC metadata-only decode (zero pixel allocation)
    ScopedComInit com;
    if (com.ok()) {
        ComPtr<IWICImagingFactory> factory;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(factory.put()))) && factory) {
            ComPtr<IWICBitmapDecoder> decoder;
            const std::wstring wpath = path.wstring();
            if (SUCCEEDED(factory->CreateDecoderFromFilename(
                    wpath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder.put())) &&
                decoder) {
                ComPtr<IWICBitmapFrameDecode> frame;
                if (SUCCEEDED(decoder->GetFrame(0, frame.put())) && frame) {
                    UINT w = 0, h = 0;
                    if (SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0) {
                        outW = static_cast<uint32_t>(w);
                        outH = static_cast<uint32_t>(h);
                        return true;
                    }
                }
            }
        }
    }

    errOut = "无法识别图片尺寸或格式不受支持";
    return false;
}

ECDI::Image DecodeImageFileSafe(const std::filesystem::path& path,
                                uint64_t maxBytes,
                                uint64_t maxPixels,
                                std::string& errOut) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || !std::filesystem::is_regular_file(path, ec)) {
        errOut = "图片文件不存在或不是常规文件";
        return {};
    }
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz == 0 || sz > maxBytes) {
        errOut = "图片为空或超过体积上限";
        return {};
    }
    uint32_t w = 0, h = 0;
    if (!ProbeImageDimensions(path, w, h, errOut)) {
        if (errOut.empty()) errOut = "无法读取图片尺寸";
        return {};
    }
    const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    if (pixels == 0 || pixels > maxPixels) {
        errOut = "图片分辨率过大（" + std::to_string(w) + "×" + std::to_string(h) +
                 "，超过 40MP 解码上限）";
        return {};
    }
    ECDI::Image img = ECDI::Decode::DecodeFile(harness::internal::PathToUtf8(path));
    if (img.width <= 0 || img.height <= 0 || img.pixels.empty()) {
        errOut = "图片解码失败";
        return {};
    }
    return img;
}

ECDI::Image DownscaleImageToFit(const ECDI::Image& src, int maxW, int maxH) {
    if (src.width <= 0 || src.height <= 0 || src.stride < src.width * 4 ||
        src.pixels.size() < static_cast<size_t>(src.stride) * static_cast<size_t>(src.height)) {
        return {};
    }
    if (maxW <= 0 || maxH <= 0) return {};
    if (src.width <= maxW && src.height <= maxH) {
        return src;
    }

    const double sx = static_cast<double>(maxW) / static_cast<double>(src.width);
    const double sy = static_cast<double>(maxH) / static_cast<double>(src.height);
    const double scale = std::min(sx, sy);
    const int dstW = std::max(1, static_cast<int>(std::round(src.width * scale)));
    const int dstH = std::max(1, static_cast<int>(std::round(src.height * scale)));

    ECDI::Image dst;
    dst.width = dstW;
    dst.height = dstH;
    dst.stride = dstW * 4;
    dst.pixels.resize(static_cast<size_t>(dst.stride) * static_cast<size_t>(dstH));

    const double invScaleX = static_cast<double>(src.width) / static_cast<double>(dstW);
    const double invScaleY = static_cast<double>(src.height) / static_cast<double>(dstH);

    for (int dy = 0; dy < dstH; ++dy) {
        const int y0 = std::clamp(static_cast<int>(std::floor(dy * invScaleY)), 0, src.height - 1);
        const int y1 = std::clamp(static_cast<int>(std::ceil((dy + 1) * invScaleY)) - 1, y0, src.height - 1);
        for (int dx = 0; dx < dstW; ++dx) {
            const int x0 = std::clamp(static_cast<int>(std::floor(dx * invScaleX)), 0, src.width - 1);
            const int x1 = std::clamp(static_cast<int>(std::ceil((dx + 1) * invScaleX)) - 1, x0, src.width - 1);

            uint64_t sumB = 0, sumG = 0, sumR = 0, sumA = 0, count = 0;
            for (int syIdx = y0; syIdx <= y1; ++syIdx) {
                const uint8_t* row = src.pixels.data() + static_cast<size_t>(syIdx) * src.stride;
                for (int sxIdx = x0; sxIdx <= x1; ++sxIdx) {
                    const uint8_t* p = row + static_cast<size_t>(sxIdx) * 4;
                    sumB += p[0];
                    sumG += p[1];
                    sumR += p[2];
                    sumA += p[3];
                    ++count;
                }
            }
            if (count == 0) count = 1;
            uint8_t* out = dst.pixels.data() + static_cast<size_t>(dy) * dst.stride + static_cast<size_t>(dx) * 4;
            out[0] = static_cast<uint8_t>(sumB / count);
            out[1] = static_cast<uint8_t>(sumG / count);
            out[2] = static_cast<uint8_t>(sumR / count);
            out[3] = static_cast<uint8_t>(sumA / count);
        }
    }
    return dst;
}

ECDI::Image MakePremultipliedImageFromBgra(const uint8_t* bgra, int w, int h) {
    if (!bgra || w <= 0 || h <= 0) return {};
    const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uint8_t> buf(bgra, bgra + pxCount * 4);
    FixZeroAlphaInPlace(buf, w, h);

    ECDI::Image img;
    img.width = w;
    img.height = h;
    img.stride = w * 4;
    img.pixels.resize(pxCount * 4);
    for (size_t i = 0; i < pxCount; ++i) {
        const uint8_t b = buf[i * 4 + 0];
        const uint8_t g = buf[i * 4 + 1];
        const uint8_t r = buf[i * 4 + 2];
        const uint8_t a = buf[i * 4 + 3];
        if (a == 255) {
            img.pixels[i * 4 + 0] = b;
            img.pixels[i * 4 + 1] = g;
            img.pixels[i * 4 + 2] = r;
            img.pixels[i * 4 + 3] = 255;
        } else if (a == 0) {
            img.pixels[i * 4 + 0] = 0;
            img.pixels[i * 4 + 1] = 0;
            img.pixels[i * 4 + 2] = 0;
            img.pixels[i * 4 + 3] = 0;
        } else {
            img.pixels[i * 4 + 0] = static_cast<uint8_t>((static_cast<uint16_t>(b) * a + 127) / 255);
            img.pixels[i * 4 + 1] = static_cast<uint8_t>((static_cast<uint16_t>(g) * a + 127) / 255);
            img.pixels[i * 4 + 2] = static_cast<uint8_t>((static_cast<uint16_t>(r) * a + 127) / 255);
            img.pixels[i * 4 + 3] = a;
        }
    }
    return img;
}

bool EncodeBgraToPngFile(const uint8_t* bgraTopDown,
                         int width,
                         int height,
                         const std::filesystem::path& outPath,
                         std::string& errOut) {
    if (!bgraTopDown || width <= 0 || height <= 0) {
        errOut = "无效的图像尺寸或像素缓冲区";
        return false;
    }
    const size_t pxCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<uint8_t> buf(bgraTopDown, bgraTopDown + pxCount * 4);
    FixZeroAlphaInPlace(buf, width, height);

    ScopedComInit com;
    if (!com.ok()) {
        errOut = "COM 初始化失败";
        return false;
    }

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(factory.put()));
    if (FAILED(hr) || !factory) {
        errOut = "创建 WIC 工厂失败";
        return false;
    }

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(stream.put());
    if (FAILED(hr) || !stream) {
        errOut = "创建 WIC 流失败";
        return false;
    }

    const std::wstring wpath = outPath.wstring();
    hr = stream->InitializeFromFilename(wpath.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        errOut = "打开输出 PNG 文件失败";
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put());
    if (FAILED(hr) || !encoder) {
        errOut = "创建 PNG 编码器失败";
        return false;
    }

    hr = encoder->Initialize(stream.ptr, WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        errOut = "初始化 PNG 编码器失败";
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(frame.put(), nullptr);
    if (FAILED(hr) || !frame) {
        errOut = "创建 PNG 帧失败";
        return false;
    }

    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) {
        errOut = "初始化 PNG 帧失败";
        return false;
    }

    hr = frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height));
    if (FAILED(hr)) {
        errOut = "设置 PNG 尺寸失败";
        return false;
    }

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&fmt);
    if (FAILED(hr)) {
        errOut = "设置 PNG 像素格式失败";
        return false;
    }

    const UINT stride = static_cast<UINT>(width * 4);
    const UINT totalBytes = stride * static_cast<UINT>(height);
    hr = frame->WritePixels(static_cast<UINT>(height), stride, totalBytes, buf.data());
    if (FAILED(hr)) {
        errOut = "写入 PNG 像素失败";
        return false;
    }

    hr = frame->Commit();
    if (FAILED(hr)) {
        errOut = "提交 PNG 帧失败";
        return false;
    }

    hr = encoder->Commit();
    if (FAILED(hr)) {
        errOut = "提交 PNG 文件失败";
        return false;
    }
    return true;
}

bool ConvertImageFileToPng(const std::filesystem::path& srcPath,
                           const std::filesystem::path& dstPath,
                           std::string& errOut) {
    ECDI::Image img = DecodeImageFileSafe(srcPath, 20ULL * 1024 * 1024, kMaxImagePixels, errOut);
    if (img.width <= 0 || img.height <= 0 || img.pixels.empty()) {
        if (errOut.empty()) errOut = "解码图片失败";
        return false;
    }
    std::vector<uint8_t> straight(static_cast<size_t>(img.width) * static_cast<size_t>(img.height) * 4);
    for (int y = 0; y < img.height; ++y) {
        const uint8_t* row = img.pixels.data() + static_cast<size_t>(y) * img.stride;
        uint8_t* outRow = straight.data() + static_cast<size_t>(y) * static_cast<size_t>(img.width) * 4;
        for (int x = 0; x < img.width; ++x) {
            const uint8_t b = row[x * 4 + 0];
            const uint8_t g = row[x * 4 + 1];
            const uint8_t r = row[x * 4 + 2];
            const uint8_t a = row[x * 4 + 3];
            if (a == 0 || a == 255) {
                outRow[x * 4 + 0] = b;
                outRow[x * 4 + 1] = g;
                outRow[x * 4 + 2] = r;
                outRow[x * 4 + 3] = a;
            } else {
                outRow[x * 4 + 0] = static_cast<uint8_t>(std::min(255, (static_cast<int>(b) * 255) / a));
                outRow[x * 4 + 1] = static_cast<uint8_t>(std::min(255, (static_cast<int>(g) * 255) / a));
                outRow[x * 4 + 2] = static_cast<uint8_t>(std::min(255, (static_cast<int>(r) * 255) / a));
                outRow[x * 4 + 3] = a;
            }
        }
    }
    return EncodeBgraToPngFile(straight.data(), img.width, img.height, dstPath, errOut);
}

bool ReadClipboardImageBgra(std::vector<uint8_t>& outBgra,
                            int& outW,
                            int& outH,
                            bool& hasNonEmptyText,
                            std::vector<std::string>& outDropFiles) {
    outBgra.clear();
    outW = 0;
    outH = 0;
    hasNonEmptyText = false;
    outDropFiles.clear();

    if (!OpenClipboard(nullptr)) {
        return false;
    }
    struct ClipboardCloser {
        ~ClipboardCloser() { CloseClipboard(); }
    } closer;

    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        if (HANDLE hText = GetClipboardData(CF_UNICODETEXT)) {
            if (const wchar_t* wstr = static_cast<const wchar_t*>(GlobalLock(hText))) {
                const bool nonEmpty = (wstr[0] != L'\0');
                GlobalUnlock(hText);
                if (nonEmpty) {
                    hasNonEmptyText = true;
                    return true;
                }
            }
        }
    }

    if (IsClipboardFormatAvailable(CF_HDROP)) {
        if (HANDLE hDrop = GetClipboardData(CF_HDROP)) {
            if (HDROP drop = static_cast<HDROP>(GlobalLock(hDrop))) {
                const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < count; ++i) {
                    const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                    if (len > 0) {
                        std::wstring buf(len + 1, L'\0');
                        if (DragQueryFileW(drop, i, buf.data(), len + 1) > 0) {
                            buf.resize(len);
                            outDropFiles.push_back(harness::internal::Utf8FromWidePath(buf));
                        }
                    }
                }
                GlobalUnlock(hDrop);
                if (!outDropFiles.empty()) return true;
            }
        }
    }

    if (IsClipboardFormatAvailable(CF_BITMAP)) {
        HBITMAP hBmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
        if (hBmp) {
            BITMAP bm{};
            if (GetObjectW(hBmp, sizeof(bm), &bm) > 0 && bm.bmWidth > 0 && bm.bmHeight > 0 &&
                static_cast<uint64_t>(bm.bmWidth) * static_cast<uint64_t>(bm.bmHeight) <= kMaxImagePixels) {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = bm.bmWidth;
                bi.bmiHeader.biHeight = -bm.bmHeight; // top-down
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;

                std::vector<uint8_t> buf(static_cast<size_t>(bm.bmWidth) * static_cast<size_t>(bm.bmHeight) * 4);
                HDC hdc = GetDC(nullptr);
                const int lines = GetDIBits(hdc, hBmp, 0, static_cast<UINT>(bm.bmHeight),
                                            buf.data(), &bi, DIB_RGB_COLORS);
                ReleaseDC(nullptr, hdc);
                if (lines == bm.bmHeight) {
                    FixZeroAlphaInPlace(buf, bm.bmWidth, bm.bmHeight);
                    outBgra = std::move(buf);
                    outW = bm.bmWidth;
                    outH = bm.bmHeight;
                    return true;
                }
            }
        }
    }

    return false;
}

}  // namespace harness::img
