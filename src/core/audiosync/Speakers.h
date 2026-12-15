#pragma once
#include "audiosync/AutoSync.h"

namespace rt::audiosync {
using Speakers = std::unordered_map<std::string,std::string>;
AutoSyncResult matchWithSpeakers(const SyncSource&, std::vector<SyncClip>&,
                                 const AutoSyncOptions&, const Speakers&);
/// Word-level forced alignment: rebuilds the clips so each spans exactly one
/// script line's words. False (clips untouched) without word timestamps or
/// when no file's character is in the script.
bool alignWithSpeakers(const SyncSource&, std::vector<SyncClip>&, double, double, const Speakers&);
}
