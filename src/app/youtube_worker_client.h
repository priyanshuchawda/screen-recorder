#pragma once

#include <string>

namespace sr::youtube {

bool account_connected() noexcept;
bool prepare_private_broadcast(unsigned resolution_height, unsigned frame_rate,
                               std::wstring& rtmps_url) noexcept;
bool stream_is_active() noexcept;
bool transition_live() noexcept;
bool complete_broadcast() noexcept;
bool cancel_broadcast() noexcept;

} // namespace sr::youtube
