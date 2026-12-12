#pragma once

#include "ECDI/Core/Image.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace harness::img {

inline constexpr uint64_t kMaxImagePixels = 40000000ULL; // 40 MP 解压炸弹防护（与 core readImageMaxPixels 对齐）

// Probes image dimensions from file header (PNG/GIF/BMP/WebP/JPEG or WIC metadata) without decoding pixels.
bool ProbeImageDimensions(const std::filesystem::path& path,
                          uint32_t& outW,
                          uint32_t& outH,
                          std::string& errOut);

// Validates file size and pixel count before calling ECDI::Decode::DecodeFile.
ECDI::Image DecodeImageFileSafe(const std::filesystem::path& path,
                                uint64_t maxBytes,
                                uint64_t maxPixels,
                                std::string& errOut);

// Case-insensitive match for supported image extensions (.png/.jpg/.jpeg/.gif/.webp/.bmp).
bool IsImageExtension(const std::string& extUtf8);

// Area/box downscale preserving aspect ratio in 32bpp premultiplied BGRA.
// Returns a copy if src already fits within maxW x maxH; returns empty if invalid.
ECDI::Image DownscaleImageToFit(const ECDI::Image& src, int maxW, int maxH);

// Builds a 32bpp premultiplied BGRA ECDI::Image from straight BGRA bytes (top-down).
// Applies all-zero-alpha -> 255 fixup before premultiplication.
ECDI::Image MakePremultipliedImageFromBgra(const uint8_t* bgra, int w, int h);

// Encodes a 32bpp BGRA top-down buffer to a PNG file via WIC.
// Applies all-zero-alpha -> 255 fixup before encoding.
bool EncodeBgraToPngFile(const uint8_t* bgraTopDown,
                         int width,
                         int height,
                         const std::filesystem::path& outPath,
                         std::string& errOut);

// Converts an image file (e.g. .bmp) to .png via ECDI::Decode::DecodeFile + WIC PNG encoder.
bool ConvertImageFileToPng(const std::filesystem::path& srcPath,
                           const std::filesystem::path& dstPath,
                           std::string& errOut);

// Atomic Win32 clipboard read:
//   1. If CF_UNICODETEXT has non-empty text, sets hasNonEmptyText=true and returns true.
//   2. Else if CF_HDROP is present, fills outDropFiles (UTF-8) and returns true.
//   3. Else if CF_BITMAP/CF_DIB is present, fills outBgra/outW/outH (top-down 32bpp BGRA,
//      all-zero-alpha -> 255 fixed) and returns true.
//   Returns false if clipboard has none of these or cannot be opened.
bool ReadClipboardImageBgra(std::vector<uint8_t>& outBgra,
                            int& outW,
                            int& outH,
                            bool& hasNonEmptyText,
                            std::vector<std::string>& outDropFiles);

}  // namespace harness::img
