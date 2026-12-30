#pragma once

#include "queue_diagnostics.h"

#include <gst/gst.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace sr::fedora {

struct PipelineQueueTraceState {
    explicit PipelineQueueTraceState(std::string stage_name, bool log_saturation_events)
        : stage(std::move(stage_name)), log_saturation(log_saturation_events) {}

    std::string stage;
    bool log_saturation{};
    std::atomic_uint64_t overrun_events{};
    std::atomic_int64_t last_report_us{};
};

inline constexpr char kPipelineQueueTraceDataKey[] = "sr-pipeline-queue-trace";

inline void destroy_pipeline_queue_trace_state(gpointer data) {
    delete static_cast<PipelineQueueTraceState*>(data);
}

inline void record_pipeline_queue_overrun(GstElement* queue, gpointer data) {
    auto* context = static_cast<PipelineQueueTraceState*>(data);
    const auto overrun_events =
        context->overrun_events.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!context->log_saturation) return;
    const auto now_us = g_get_monotonic_time();
    auto previous_report_us = context->last_report_us.load(std::memory_order_relaxed);
    if (now_us - previous_report_us < G_USEC_PER_SEC ||
        !context->last_report_us.compare_exchange_strong(
            previous_report_us, now_us, std::memory_order_relaxed)) {
        return;
    }

    guint level_buffers = 0;
    guint level_bytes = 0;
    guint64 level_time = 0;
    g_object_get(queue,
                 "current-level-buffers", &level_buffers,
                 "current-level-bytes", &level_bytes,
                 "current-level-time", &level_time,
                 nullptr);
    g_message("pipeline-queue saturation queue=%s stage=%s overrun_events=%" G_GUINT64_FORMAT
              " level_buffers=%u level_bytes=%u level_time_ns=%" G_GUINT64_FORMAT,
              GST_OBJECT_NAME(queue), context->stage.c_str(), overrun_events,
              level_buffers, level_bytes, level_time);
}

inline void attach_pipeline_queue_trace(GstElement* queue, std::string stage,
                                        bool log_saturation_events = true) {
    auto* context = new PipelineQueueTraceState(std::move(stage), log_saturation_events);
    g_object_set_data_full(G_OBJECT(queue), kPipelineQueueTraceDataKey, context,
                           destroy_pipeline_queue_trace_state);
    g_signal_connect(queue, "overrun", G_CALLBACK(record_pipeline_queue_overrun), context);
}

inline QueueSnapshot pipeline_queue_snapshot(GstElement* queue, bool include_overruns) {
    guint max_buffers = 0;
    guint max_bytes = 0;
    guint64 max_time_ns = 0;
    guint current_buffers = 0;
    guint current_bytes = 0;
    guint64 current_time_ns = 0;
    g_object_get(queue,
                 "max-size-buffers", &max_buffers,
                 "max-size-bytes", &max_bytes,
                 "max-size-time", &max_time_ns,
                 "current-level-buffers", &current_buffers,
                 "current-level-bytes", &current_bytes,
                 "current-level-time", &current_time_ns,
                 nullptr);

    const auto* trace = static_cast<const PipelineQueueTraceState*>(
        g_object_get_data(G_OBJECT(queue), kPipelineQueueTraceDataKey));
    const auto overruns = include_overruns && trace
        ? std::optional<std::uint64_t>{trace->overrun_events.load(std::memory_order_relaxed)}
        : std::nullopt;
    return {{GST_OBJECT_NAME(queue), max_buffers, max_bytes, max_time_ns},
            current_buffers, current_bytes, current_time_ns, overruns};
}

}  // namespace sr::fedora
