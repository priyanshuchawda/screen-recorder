#include "streaming/aac_adts_writer.h"

#include <array>
#include <fstream>

namespace sr {
namespace {

int sampling_frequency_index(uint32_t rate) noexcept {
    constexpr std::array<uint32_t, 13> rates{
        96'000, 88'200, 64'000, 48'000, 44'100, 32'000, 24'000,
        22'050, 16'000, 12'000, 11'025, 8'000, 7'350};
    for (int i = 0; i < static_cast<int>(rates.size()); ++i) {
        if (rates[static_cast<size_t>(i)] == rate) return i;
    }
    return -1;
}

bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

} // namespace

bool write_aac_adts(const std::filesystem::path& path,
                    const AudioRetentionSnapshot& snapshot,
                    const EncodedTrackFormat& format,
                    std::string* error) {
    if (!format.is_valid() || format.kind != EncodedTrackKind::Audio ||
        format.codec != EncodedCodec::AacLc || format.framing != EncodedFraming::AacRaw ||
        !format.codec_data || format.codec_data->size() < 2 || format.channels > 7 ||
        format.channels == 0 || snapshot.packets.empty()) {
        return fail(error, "AAC format or retained packet list is invalid");
    }
    const auto asc0 = std::to_integer<uint8_t>((*format.codec_data)[0]);
    const auto asc1 = std::to_integer<uint8_t>((*format.codec_data)[1]);
    const unsigned object_type = asc0 >> 3;
    const unsigned frequency_index = ((asc0 & 0x07U) << 1) | (asc1 >> 7);
    const unsigned channel_config = (asc1 >> 3) & 0x0fU;
    if (object_type != 2 || frequency_index != static_cast<unsigned>(sampling_frequency_index(format.sample_rate)) ||
        channel_config != format.channels || snapshot.invalid_timeline ||
        !snapshot.complete || snapshot.capacity_limited || snapshot.discontinuity_count != 0) {
        return fail(error, "AAC-LC configuration or retained timeline is incomplete");
    }

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return fail(error, "Could not create retained AAC file");
    for (const auto& packet : snapshot.packets) {
        if (!format.accepts(packet) || !packet.payload || packet.payload->size() > 8184) {
            output.close();
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
            return fail(error, "Retained AAC packet is invalid or exceeds the ADTS frame limit");
        }
        const size_t frame_length = packet.payload->size() + 7;
        const uint8_t profile = static_cast<uint8_t>(object_type - 1);
        const uint8_t frequency = static_cast<uint8_t>(frequency_index);
        const uint8_t channels = static_cast<uint8_t>(channel_config);
        const std::array<uint8_t, 7> header{
            0xff, 0xf1,
            static_cast<uint8_t>((profile << 6) | (frequency << 2) | (channels >> 2)),
            static_cast<uint8_t>(((channels & 3U) << 6) | ((frame_length >> 11) & 3U)),
            static_cast<uint8_t>((frame_length >> 3) & 0xffU),
            static_cast<uint8_t>(((frame_length & 7U) << 5) | 0x1fU),
            0xfc};
        output.write(reinterpret_cast<const char*>(header.data()), header.size());
        output.write(reinterpret_cast<const char*>(packet.payload->data()),
                     static_cast<std::streamsize>(packet.payload->size()));
        if (!output) {
            output.close();
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
            return fail(error, "Writing retained AAC packets failed");
        }
    }
    return true;
}

} // namespace sr
