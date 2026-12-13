#pragma once

#include "audio/SampleBuffer.h"

#include <QTemporaryDir>
#include <memory>
#include <stop_token>

namespace rt {

struct SourceAudioResult {
    // Alias the result when installing it. Destruction unmaps the samples
    // before removing the private scratch directory, including on Windows.
    std::unique_ptr<QTemporaryDir> scratch;
    SampleBuffer samples;
    uint16_t channels{1};
};

// Decode interleaved 48 kHz audio using bounded scratch. Call on a worker.
bool loadSourceAudioSamples(const std::filesystem::path& path, SourceAudioResult& result,
                            std::stop_token stop, size_t maxSamples = (32u << 20) / sizeof(float));

} // namespace rt
