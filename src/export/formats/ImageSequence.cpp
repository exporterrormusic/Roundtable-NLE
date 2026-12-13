/*
 * ImageSequence.cpp — Writes individual frames as PNG/BMP/JPEG.
 *
 * Uses stb_image_write for PNG/BMP/JPEG (no FFmpeg dependency needed).
 */

#include "formats/ImageSequence.h"
#include "PathUtils.h"
#include "ExportIntegrity.h"

#include <algorithm>
#include <limits>
#include <locale>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_JPEG
#include <stb_image.h>

#include <spdlog/spdlog.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#define STB_IMAGE_WRITE_IMPLEMENTATION
// Only define once — if already defined elsewhere, guard it
#ifndef STB_IMAGE_WRITE_ALREADY_DEFINED
#include <stb_image_write.h>
#define STB_IMAGE_WRITE_ALREADY_DEFINED
#endif

namespace rt {

namespace {
// stb_image_write callback that appends encoded bytes to a std::vector,
// so the file itself is written via a wide-path-safe std::ofstream rather
// than stb's internal fopen() (which uses the ANSI codepage on Windows and
// cannot open paths with non-CP_ACP characters).
void appendToBuffer(void* context, void* data, int size)
{
    auto* buf = static_cast<std::vector<uint8_t>*>(context);
    const auto* bytes = static_cast<const uint8_t*>(data);
    buf->insert(buf->end(), bytes, bytes + size);
}
} // namespace

ImageSequence::ImageSequence() = default;
ImageSequence::~ImageSequence()
{
    shutdown();
    if (!m_destination.empty()) {
        // Only a directory we exclusively created in beginStaging is owned.
        std::error_code ec;
        std::filesystem::remove_all(m_outputDir, ec);
        if (ec) spdlog::warn("ImageSequence cleanup failed: {}", ec.message());
    }
}

bool ImageSequence::beginStaging(const std::filesystem::path& destination, uint32_t jobId)
{
    std::error_code ec;
    if (m_initialized || !m_destination.empty() || destination.filename().empty() ||
        std::filesystem::exists(destination, ec) || ec) {
        m_lastError = "Image sequence needs a new output folder: " + pathToUtf8(destination);
        return false;
    }
    auto staged = makeStagedExportPath(destination, jobId);
    if (!std::filesystem::create_directory(staged, ec)) {
        m_lastError = "Cannot create image sequence staging folder: " + ec.message();
        return false;
    }
    m_filenamePattern = "frame_%06d";
    m_outputDir = std::move(staged);
    m_destination = destination;
    return true;
}

bool ImageSequence::writeManifest(int64_t firstFrame, bool alpha, bool audio)
{
    if (m_destination.empty()) return false;
    std::ofstream out(m_outputDir / "manifest.json", std::ios::binary);
    out.imbue(std::locale::classic());
    const char* ext = m_config.imageFormat == ImageFormat::JPEG ? ".jpg"
                    : m_config.imageFormat == ImageFormat::BMP ? ".bmp" : ".png";
    out << "{\n  \"pattern\": \"frame_%06d" << ext << "\",\n"
        << "  \"firstIndex\": 0, \"sourceFirstFrame\": " << firstFrame
        << ", \"frames\": " << m_framesEncoded << ",\n"
        << "  \"fpsNum\": " << m_config.fpsNum << ", \"fpsDen\": " << m_config.fpsDen << ",\n"
        << "  \"width\": " << m_config.width << ", \"height\": " << m_config.height << ",\n"
        << "  \"alpha\": " << (alpha ? "\"straight\"" : "\"opaque\"") << ",\n"
        << "  \"audio\": " << (audio ? "\"audio.wav\"" : "null") << "\n}\n";
    out.close();
    if (!out) m_lastError = "Failed to write image sequence manifest";
    return out.good();
}

bool ImageSequence::publish()
{
    std::error_code ec;
    if (m_destination.empty() || std::filesystem::exists(m_destination, ec) || ec) {
        m_lastError = "Image sequence output folder already exists or is inaccessible";
        return false;
    }
    std::filesystem::rename(m_outputDir, m_destination, ec);
    if (ec) {
        m_lastError = "Cannot publish image sequence: " + ec.message();
        return false;
    }
    m_destination.clear();
    m_outputDir.clear();
    return true;
}

bool ImageSequence::encodeBgra(const uint8_t* pixels, int64_t index, bool alpha, bool premultiplied)
{
    if (!pixels || !m_initialized) return false;
    m_rgba.resize(static_cast<size_t>(m_config.width) * m_config.height * 4);
    for (size_t i = 0; i < m_rgba.size(); i += 4) {
        const unsigned a = pixels[i + 3];
        auto channel = [=](unsigned c) -> uint8_t {
            if (alpha && premultiplied && a < 255)
                c = a ? std::min(255u, (255 * c + a / 2) / a) : 0u;
            else if (!alpha && !premultiplied && a < 255)
                c = (c * a + 127) / 255;
            return static_cast<uint8_t>(c);
        };
        m_rgba[i] = channel(pixels[i + 2]);
        m_rgba[i + 1] = channel(pixels[i + 1]);
        m_rgba[i + 2] = channel(pixels[i]);
        m_rgba[i + 3] = alpha ? static_cast<uint8_t>(a) : 255;
    }
    return encodeFrame(m_rgba.data(), index);
}

void ImageSequence::setOutputDirectory(const std::filesystem::path& dir)
{
    if (m_destination.empty()) m_outputDir = dir;
}

void ImageSequence::setFilenamePattern(const std::string& pattern)
{
    if (m_destination.empty()) m_filenamePattern = pattern;
}

bool ImageSequence::init(const EncoderConfig& config)
{
    m_initialized = false;
    if (!config.width || !config.height ||
        uint64_t(config.width) * config.height > std::numeric_limits<int>::max() / 4) {
        m_lastError = "ImageSequence: invalid image dimensions";
        m_failed = true;
        return false;
    }
    m_config = config;
    m_framesEncoded = 0;
    m_failed = false;
    m_lastError.clear();

    if (m_outputDir.empty()) {
        m_lastError = "ImageSequence: Output directory not set";
        m_failed = true;
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(m_outputDir, ec);
    if (ec) {
        m_lastError = "ImageSequence: Cannot create output dir: " + ec.message();
        m_failed = true;
        return false;
    }

    m_initialized = true;
    spdlog::info("ImageSequence: {}x{} format={} to {}",
                 config.width, config.height,
                 static_cast<int>(config.imageFormat), pathToUtf8(m_outputDir));
    return true;
}

bool ImageSequence::encodeFrame(const uint8_t* rgbaPixels, int64_t frameIndex)
{
    if (!m_initialized || !rgbaPixels) {
        m_lastError = "ImageSequence: invalid frame input";
        m_failed = true;
        return false;
    }

    // Build filename
    // Allow a single %d or %0Nd conversion, with no paths or other format directives.
    const auto pos = m_filenamePattern.find('%');
    const bool padded = pos != std::string::npos && m_filenamePattern.size() >= pos + 4
        && m_filenamePattern[pos + 1] == '0' && m_filenamePattern[pos + 2] >= '1'
        && m_filenamePattern[pos + 2] <= '9' && m_filenamePattern[pos + 3] == 'd';
    if (frameIndex < 0 || pos == std::string::npos ||
        (!padded && m_filenamePattern.compare(pos, 2, "%d") != 0) ||
        m_filenamePattern.find('%', pos + 1) != std::string::npos ||
        m_filenamePattern.find_first_of("/\\:") != std::string::npos) {
        m_lastError = "ImageSequence: invalid filename pattern or frame index";
        m_failed = true;
        return false;
    }
    auto digits = std::to_string(frameIndex);
    if (padded) {
        const auto width = static_cast<size_t>(m_filenamePattern[pos + 2] - '0');
        if (digits.size() < width) digits.insert(0, width - digits.size(), '0');
    }
    auto name = m_filenamePattern;
    name.replace(pos, padded ? 4 : 2, digits);

    const char* ext = ".png";
    switch (m_config.imageFormat) {
        case ImageFormat::PNG:  ext = ".png"; break;
        case ImageFormat::BMP:  ext = ".bmp"; break;
        case ImageFormat::JPEG: ext = ".jpg"; break;
        default: break;
    }

    auto path = m_outputDir / utf8ToPath(name + ext);
    int w = static_cast<int>(m_config.width);
    int h = static_cast<int>(m_config.height);
    int ok = 0;

    // Encode into memory, then write the bytes through std::ofstream, which
    // takes the std::filesystem::path directly and is wide-path-safe on
    // Windows.  stb's filename-based writers go through fopen() (ANSI) and
    // crash/fail on paths containing non-CP_ACP characters.
    std::vector<uint8_t> encoded;
    switch (m_config.imageFormat) {
        case ImageFormat::PNG:
            ok = stbi_write_png_to_func(appendToBuffer, &encoded, w, h, 4, rgbaPixels, w * 4);
            break;
        case ImageFormat::BMP:
            ok = stbi_write_bmp_to_func(appendToBuffer, &encoded, w, h, 4, rgbaPixels);
            break;
        case ImageFormat::JPEG:
            ok = stbi_write_jpg_to_func(appendToBuffer, &encoded, w, h, 4, rgbaPixels,
                                        m_config.jpegQuality);
            break;
        default:
            // No silent fallback: writing one format's bytes under another
            // format's extension produces files no reader can open.
            m_lastError = "ImageSequence: unsupported image format "
                        + std::to_string(static_cast<int>(m_config.imageFormat));
            m_failed = true;
            spdlog::error("{}", m_lastError);
            return false;
    }

    if (ok) {
        std::ofstream out(path, std::ios::binary);
        if (out.is_open()) {
            out.write(reinterpret_cast<const char*>(encoded.data()),
                      static_cast<std::streamsize>(encoded.size()));
            out.close();
            ok = out.good() ? 1 : 0;
        } else {
            ok = 0;
        }
    }

    // Reopen one frame at a time. Validate the on-disk bytes and, for PNG,
    // verify a lossless round trip including transparent and translucent edges.
    if (ok && !m_destination.empty()) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        ok = in && in.tellg() == static_cast<std::streamoff>(encoded.size()) &&
             encoded.size() <= static_cast<size_t>(std::numeric_limits<int>::max());
        if (ok) {
            in.seekg(0);
            in.read(reinterpret_cast<char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
            int rw = 0, rh = 0, components = 0;
            auto* decoded = in ? stbi_load_from_memory(encoded.data(), static_cast<int>(encoded.size()),
                                                       &rw, &rh, &components, 4) : nullptr;
            ok = decoded && rw == w && rh == h &&
                 (m_config.imageFormat != ImageFormat::PNG ||
                  std::memcmp(decoded, rgbaPixels, static_cast<size_t>(w) * h * 4) == 0);
            stbi_image_free(decoded);
        }
    }
    if (!ok) {
        m_lastError = "ImageSequence: Failed to write " + pathToUtf8(path);
        m_failed = true;
        spdlog::error("{}", m_lastError);
        return false;
    }

    ++m_framesEncoded;
    return true;
}

int ImageSequence::flush()
{
    return 0; // No buffering — each frame is immediately written
}

void ImageSequence::shutdown()
{
    m_initialized = false;
    m_flushedPackets.clear();
}

} // namespace rt
