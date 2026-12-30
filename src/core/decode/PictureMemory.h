#pragma once
/*
 * PictureMemory.h — memory a VideoDecoder decodes into, provided by its owner.
 */

#include <cstddef>
#include <cstdint>
#include <memory>

namespace rt {

class PictureMemory
{
public:
    virtual ~PictureMemory() = default;

    /// At least `bytes`, CPU-cached and aligned to 64 or more, returned by
    /// dropping the pointer. Null when there is none to spare; the decoder
    /// uses its own memory then. Called from any decoder thread.
    [[nodiscard]] virtual std::shared_ptr<uint8_t> take(size_t bytes) noexcept = 0;
};

} // namespace rt
