#include "playback/MediaSourceService.h"

#include <gtest/gtest.h>

#include <filesystem>

namespace rt {
namespace {

TEST(MediaSourceServiceTest, EmptyServiceRejectsInvalidHandles)
{
    MediaSourceService service;

    EXPECT_FALSE(service.isValid(InvalidMedia));
    EXPECT_TRUE(service.pathFor(InvalidMedia).empty());
    EXPECT_FALSE(service.sourceInfo(InvalidMedia).has_value());
}

TEST(MediaSourceServiceTest, BoundServiceRejectsInvalidHandlesWithoutOpeningMedia)
{
    MediaPool pool;
    MediaSourceService service(&pool);

    EXPECT_EQ(service.mediaPool(), &pool);
    EXPECT_FALSE(service.isValid(InvalidMedia));
    EXPECT_TRUE(service.pathFor(InvalidMedia).empty());
    EXPECT_FALSE(service.sourceInfo(InvalidMedia).has_value());
}

TEST(MediaSourceServiceTest, SourceIdsAreStableForEquivalentPaths)
{
    MediaSourceService service;

    const auto idA = service.sourceIdForPath(std::filesystem::path("assets") / "videos" / ".." / "videos" / "clip.mp4");
    const auto idB = service.sourceIdForPath(std::filesystem::path("assets") / "videos" / "clip.mp4");

    EXPECT_NE(idA, 0u);
    EXPECT_EQ(idA, idB);
    EXPECT_EQ(service.sourceIdForPath({}), 0u);
    EXPECT_EQ(service.sourceIdForHandle(InvalidMedia), 0u);
}

TEST(MediaSourceServiceTest, ThumbnailAndWaveformRequestsHandleMissingDependencies)
{
    MediaSourceService service;

    EXPECT_FALSE(service.requestThumbnailSync({}).get());

    auto waveform = service.buildWaveformEnvelope({});
    EXPECT_FALSE(waveform.valid());
}

} // namespace
} // namespace rt