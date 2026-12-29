#include <gst/gst.h>

#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Options {
    std::uint32_t runs{3};
    std::uint32_t frames{300};
    std::string_view backend{"both"};
};

struct Result {
    double wall_seconds{};
    double cpu_seconds{};
    std::uint64_t output_frames{};
};

struct SinkCounter {
    std::atomic_uint64_t frames{};
};

void on_handoff(GstElement*, GstBuffer*, GstPad*, gpointer data) {
    static_cast<SinkCounter*>(data)->frames.fetch_add(1, std::memory_order_relaxed);
}

bool parse_positive(std::string_view text, std::uint32_t& value) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size() && value > 0;
}

bool parse_options(int argc, char** argv, Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument{argv[index]};
        if ((argument == "--runs" || argument == "--frames") && index + 1 < argc) {
            std::uint32_t value{};
            if (!parse_positive(argv[++index], value)) return false;
            if (argument == "--runs") options.runs = value;
            else options.frames = value;
        } else if (argument == "--backend" && index + 1 < argc) {
            options.backend = argv[++index];
            if (options.backend != "both" && options.backend != "cpu" &&
                options.backend != "va") return false;
        } else if (argument == "--help") {
            std::cout << "Usage: fedora-compositor-benchmark [--runs N] [--frames N] "
                         "[--backend both|cpu|va]\n";
            std::exit(EXIT_SUCCESS);
        } else {
            return false;
        }
    }
    return true;
}

std::string pipeline_description(bool use_va, std::uint32_t frames) {
    const std::string compositor = use_va ? "vacompositor" : "compositor";
    const std::string output_caps = use_va
        ? "video/x-raw(memory:VAMemory),format=NV12,width=848,height=480,framerate=30/1"
        : "video/x-raw,format=I420,width=848,height=480,framerate=30/1 ! "
          "videoconvert ! video/x-raw,format=NV12,width=848,height=480,framerate=30/1";
    const std::string main_branch = use_va
        ? "vapostproc ! video/x-raw(memory:VAMemory),format=NV12,width=848,height=480,framerate=30/1 ! "
          "queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 leaky=downstream ! comp.sink_0 "
        : "videoconvert ! video/x-raw,format=I420,width=848,height=480,framerate=30/1 ! "
          "queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 leaky=downstream ! comp.sink_0 ";
    const std::string camera_branch = use_va
        ? "vapostproc ! video/x-raw(memory:VAMemory),format=NV12,width=320,height=180,framerate=30/1 ! "
          "queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 leaky=downstream ! comp.sink_1"
        : "videoconvert ! video/x-raw,format=I420,width=320,height=180,framerate=30/1 ! "
          "queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 leaky=downstream ! comp.sink_1";

    return std::format(
        "{} name=comp sink_1::xpos=24 sink_1::ypos=24 sink_1::width=160 sink_1::height=90 ! {} ! "
        "fakesink name=output sync=false signal-handoffs=true "
        "videotestsrc num-buffers={} pattern=smpte ! "
        "video/x-raw,format=BGRA,width=848,height=480,framerate=30/1 ! {} "
        "videotestsrc num-buffers={} pattern=ball ! "
        "video/x-raw,format=BGRA,width=320,height=180,framerate=30/1 ! {}",
        compositor, output_caps, frames, main_branch, frames, camera_branch);
}

double process_cpu_seconds() {
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) return 0.0;
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
        static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1'000'000.0;
}

Result run_pipeline(bool use_va, std::uint32_t frames) {
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(pipeline_description(use_va, frames).c_str(), &error);
    if (error) {
        const std::string detail{error->message};
        g_clear_error(&error);
        if (pipeline) gst_object_unref(pipeline);
        throw std::runtime_error(std::format("{} pipeline parse failed: {}",
                                             use_va ? "VA" : "CPU", detail));
    }
    if (!pipeline) throw std::runtime_error("GStreamer returned an empty pipeline");

    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "output");
    if (!sink) {
        gst_object_unref(pipeline);
        throw std::runtime_error("compositor pipeline has no output sink");
    }
    SinkCounter counter;
    g_signal_connect(sink, "handoff", G_CALLBACK(on_handoff), &counter);
    gst_object_unref(sink);

    const auto cpu_before = process_cpu_seconds();
    const auto started = std::chrono::steady_clock::now();
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        throw std::runtime_error(std::format("{} compositor failed to enter PLAYING",
                                             use_va ? "VA" : "CPU"));
    }

    GstBus* bus = gst_element_get_bus(pipeline);
    GstMessage* message = gst_bus_timed_pop_filtered(
        bus, 60 * GST_SECOND, static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    gst_object_unref(bus);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    const auto cpu_seconds = process_cpu_seconds() - cpu_before;

    if (!message) {
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        throw std::runtime_error(std::format("{} compositor timed out", use_va ? "VA" : "CPU"));
    }
    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        GError* pipeline_error = nullptr;
        gchar* debug = nullptr;
        gst_message_parse_error(message, &pipeline_error, &debug);
        const std::string detail = pipeline_error ? pipeline_error->message : "unknown error";
        g_clear_error(&pipeline_error);
        g_free(debug);
        gst_message_unref(message);
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        throw std::runtime_error(std::format("{} compositor failed: {}",
                                             use_va ? "VA" : "CPU", detail));
    }
    gst_message_unref(message);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    const auto output_frames = counter.frames.load(std::memory_order_relaxed);
    if (output_frames != frames) {
        throw std::runtime_error(std::format(
            "{} compositor emitted {} of {} frames", use_va ? "VA" : "CPU",
            output_frames, frames));
    }
    return {std::chrono::duration<double>(elapsed).count(), cpu_seconds, output_frames};
}

double median(std::vector<double> values) {
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    return values.size() % 2 == 0
        ? (values[middle - 1] + values[middle]) / 2.0 : values[middle];
}

void report(std::string_view name, const std::vector<Result>& results) {
    std::vector<double> wall;
    std::vector<double> cpu;
    wall.reserve(results.size());
    cpu.reserve(results.size());
    for (const auto& result : results) {
        wall.push_back(result.wall_seconds);
        cpu.push_back(result.cpu_seconds);
    }
    std::cout << std::format("{} median_wall={:.3f}s median_process_cpu={:.3f}s output_frames=",
                             name, median(std::move(wall)), median(std::move(cpu)));
    for (std::size_t index = 0; index < results.size(); ++index) {
        if (index != 0) std::cout << ',';
        std::cout << results[index].output_frames;
    }
    std::cout << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parse_options(argc, argv, options)) {
        std::cerr << "Invalid arguments. Use --help.\n";
        return EXIT_FAILURE;
    }
    gst_init(&argc, &argv);

    try {
        std::vector<Result> cpu_results;
        std::vector<Result> va_results;
        cpu_results.reserve(options.runs);
        va_results.reserve(options.runs);
        for (std::uint32_t run = 0; run < options.runs; ++run) {
            if (options.backend == "cpu") {
                cpu_results.push_back(run_pipeline(false, options.frames));
            } else if (options.backend == "va") {
                va_results.push_back(run_pipeline(true, options.frames));
            } else if ((run & 1U) == 0) {
                cpu_results.push_back(run_pipeline(false, options.frames));
                va_results.push_back(run_pipeline(true, options.frames));
            } else {
                va_results.push_back(run_pipeline(true, options.frames));
                cpu_results.push_back(run_pipeline(false, options.frames));
            }
        }
        std::cout << std::format("frames_per_input={} runs={} backend={} mode=unsynchronized_synthetic\n",
                                 options.frames, options.runs, options.backend);
        if (!cpu_results.empty()) report("cpu_compositor", cpu_results);
        if (!va_results.empty()) report("va_compositor", va_results);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
