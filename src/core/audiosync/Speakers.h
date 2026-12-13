#pragma once
#include "audiosync/AutoSync.h"

namespace rt::audiosync {
using Speakers = std::unordered_map<std::string,std::string>;
AutoSyncResult matchWithSpeakers(const SyncSource&, std::vector<SyncClip>&,
                                 const AutoSyncOptions&, const Speakers&);
bool alignWithSpeakers(const SyncSource&, std::vector<SyncClip>&, double, double, const Speakers&);
}
