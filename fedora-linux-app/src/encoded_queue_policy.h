#pragma once

#include <string_view>

namespace sr::fedora {

// Keep compressed H.264 access units ordered. Blocking here propagates
// backpressure to the raw-frame queue, where dropping old frames is safe.
inline constexpr std::string_view kEncodedVideoQueueFragment =
    "queue name=encoded_video_queue max-size-buffers=3 "
    "max-size-bytes=0 max-size-time=0";

}  // namespace sr::fedora
