#pragma once

#include "streaming/audio_retention_buffer.h"

#include <filesystem>
#include <string>

namespace sr {

// Writes validated raw AAC-LC access units as an ADTS stream for local tools.
// The input remains owned by the retention snapshot; this does not alter packets.
bool write_aac_adts(const std::filesystem::path& path,
                    const AudioRetentionSnapshot& snapshot,
                    const EncodedTrackFormat& format,
                    std::string* error = nullptr);

} // namespace sr
