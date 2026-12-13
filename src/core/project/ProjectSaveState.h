#pragma once

#include "project/Project.h"

namespace rt {

/// Pending values from the UI for a single save. Empty collections clear
/// previously saved values. All other data comes from the live project.
struct ProjectSaveState
{
    std::string name;
    std::vector<Project::BinItem> binItems;
    std::vector<std::filesystem::path> binFiles;
    std::vector<Project::BinFolder> binFolders;
    std::vector<uint8_t> audioSyncBlob;
    std::vector<size_t> openSequenceIndices;
};

} // namespace rt
