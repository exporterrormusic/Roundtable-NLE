#pragma once

#include "CompositeService.h"
#include "PathUtils.h"
#include "timeline/SpineClip.h"

#include <filesystem>
#include <string>

namespace rt {

// The isolated test compositors have no UI scheduler. Load only characters
// actually requested (including nested clips), so an uncached skeleton cannot
// leave every exact render Pending. Limit the callback to the test's lifetime.
class ScopedSpineTestLoader final
{
public:
    explicit ScopedSpineTestLoader(CompositeService& preview)
        : m_preview(preview)
    {
        const auto assets = std::filesystem::path(__FILE__).parent_path()
            .parent_path().parent_path() / "assets";
        m_preview.setSpineLoadScheduler(
            [&preview, assetsDir = pathToUtf8(assets)](
                const std::string& character, const std::string& outfit, int stance,
                const std::string&) {
                SpineClip requested(character, outfit);
                requested.setStance(static_cast<CharacterStance>(stance));
                preview.getOrCreateSharedSpineData(requested, assetsDir);
            });
    }

    ~ScopedSpineTestLoader() { m_preview.setSpineLoadScheduler({}); }
    ScopedSpineTestLoader(const ScopedSpineTestLoader&) = delete;
    ScopedSpineTestLoader& operator=(const ScopedSpineTestLoader&) = delete;

private:
    CompositeService& m_preview;
};

} // namespace rt
