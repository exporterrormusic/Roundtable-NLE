/*
 * ImageSequence — writes individual frames as PNG/BMP/JPEG.
 */

#pragma once

#include "Encoder.h"

#include <filesystem>

namespace rt {

class ImageSequence : public Encoder
{
public:
    ImageSequence();
    ~ImageSequence() override;

    /// Set the output directory (must be called before init).
    void setOutputDirectory(const std::filesystem::path& dir);

    /// Set filename pattern (e.g., "frame_%06d"). Default: "frame_%06d".
    void setFilenamePattern(const std::string& pattern);

    // The queue owns a private sibling directory until all frames and the
    // optional WAV are complete. Direct encoders can still use setOutputDirectory.
    bool beginStaging(const std::filesystem::path& destination, uint32_t jobId);
    bool writeManifest(int64_t firstFrame, bool alpha, bool audio);
    bool publish();
    [[nodiscard]] const std::filesystem::path& directory() const { return m_outputDir; }
    bool encodeBgra(const uint8_t* pixels, int64_t index, bool alpha, bool premultiplied);

    bool init(const EncoderConfig& config) override;
    bool encodeFrame(const uint8_t* rgbaPixels, int64_t frameIndex) override;
    int  flush() override;
    void shutdown() override;

    [[nodiscard]] const EncodedPacket& lastPacket() const override { return m_lastPacket; }
    [[nodiscard]] const std::vector<EncodedPacket>& flushedPackets() const override { return m_flushedPackets; }
    [[nodiscard]] EncoderCodec codec() const noexcept override { return EncoderCodec::ImageSequence; }
    [[nodiscard]] int avCodecId() const noexcept override { return 0; }
    [[nodiscard]] bool isInitialized() const noexcept override { return m_initialized; }
    [[nodiscard]] bool isHardwareAccelerated() const noexcept override { return false; }
    [[nodiscard]] const std::string& lastError() const noexcept override { return m_lastError; }
    [[nodiscard]] int64_t framesEncoded() const noexcept override { return m_framesEncoded; }
    [[nodiscard]] int64_t framesSubmitted() const noexcept override { return m_framesEncoded; }
    [[nodiscard]] bool hasFatalError() const noexcept override { return m_failed; }

private:
    std::filesystem::path      m_outputDir;
    std::filesystem::path      m_destination;
    std::vector<uint8_t>       m_rgba;
    std::string                m_filenamePattern{"frame_%06d"};
    EncoderConfig              m_config;
    EncodedPacket              m_lastPacket;
    std::vector<EncodedPacket> m_flushedPackets;
    std::string                m_lastError;
    int64_t                    m_framesEncoded{0};
    bool                       m_initialized{false};
    bool                       m_failed{false};
};

} // namespace rt
