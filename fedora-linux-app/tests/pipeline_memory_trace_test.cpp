#include "pipeline_memory_trace.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <unistd.h>

TEST(PipelineMemoryTrace, FormatsObservedDmaBufAndPlaneDetails) {
    const sr::fedora::PipelineMemoryObservation observation{
        "vpp-input", "video/x-raw(memory:DMABuf),format=DMA_DRM",
        "dmabuf,dmabuf", "NV12:0x0100000000000002",
        "planes=2 offsets=0,1048576 strides=1024,1024", 2, 2,
        1572864, 45, 46, 125000000, 33333333};

    EXPECT_EQ(
        sr::fedora::format_pipeline_memory_observation(observation),
        "stage=vpp-input caps=video/x-raw(memory:DMABuf),format=DMA_DRM "
        "memories=2 dmabuf_memories=2 memory_types=dmabuf,dmabuf "
        "buffer_size_bytes=1572864 buffer_offset=45 buffer_offset_end=46 "
        "drm_format=NV12:0x0100000000000002 "
        "plane_layout=planes=2 offsets=0,1048576 strides=1024,1024 "
        "pts_ns=125000000 duration_ns=33333333");
}

TEST(PipelineMemoryTrace, MakesUnavailableDetailsExplicit) {
    const sr::fedora::PipelineMemoryObservation observation{
        "encoder-input", "video/x-raw,format=NV12", "system", "", "", 1, 0,
        100, -1, -1, -1, -1};

    EXPECT_EQ(
        sr::fedora::format_pipeline_memory_observation(observation),
        "stage=encoder-input caps=video/x-raw,format=NV12 memories=1 "
        "dmabuf_memories=0 memory_types=system buffer_size_bytes=100 "
        "buffer_offset=-1 buffer_offset_end=-1 drm_format=unavailable "
        "plane_layout=unavailable pts_ns=-1 duration_ns=-1");
}

TEST(PipelineMemoryTrace, ExtractsSystemMemoryPlaneLayoutAndTiming) {
    gst_init(nullptr, nullptr);
    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 192, nullptr);
    ASSERT_NE(buffer, nullptr);
    gsize offsets[] = {0, 128};
    gint strides[] = {16, 16};
    ASSERT_NE(gst_buffer_add_video_meta_full(
                  buffer, GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_FORMAT_NV12,
                  16, 8, 2, offsets, strides), nullptr);
    GST_BUFFER_PTS(buffer) = 125 * GST_MSECOND;
    GST_BUFFER_DURATION(buffer) = GST_SECOND / 30;
    GST_BUFFER_OFFSET(buffer) = 45;
    GST_BUFFER_OFFSET_END(buffer) = 46;
    GstCaps* caps = gst_caps_new_simple(
        "video/x-raw", "format", G_TYPE_STRING, "NV12",
        "width", G_TYPE_INT, 16, "height", G_TYPE_INT, 8,
        "framerate", GST_TYPE_FRACTION, 30, 1, nullptr);
    ASSERT_NE(caps, nullptr);

    const auto observation = sr::fedora::observe_pipeline_memory("test", caps, buffer);
    EXPECT_EQ(observation.stage, "test");
    EXPECT_EQ(observation.memory_count, 1U);
    EXPECT_EQ(observation.dmabuf_memory_count, 0U);
    EXPECT_FALSE(observation.memory_types.empty());
    EXPECT_EQ(observation.buffer_size_bytes, 192U);
    EXPECT_EQ(observation.plane_layout, "planes=2 offsets=0,128 strides=16,16");
    EXPECT_EQ(observation.pts_ns, 125 * GST_MSECOND);
    EXPECT_EQ(observation.duration_ns, GST_SECOND / 30);
    EXPECT_EQ(observation.buffer_offset, 45);
    EXPECT_EQ(observation.buffer_offset_end, 46);
    gst_caps_unref(caps);
    gst_buffer_unref(buffer);
}

TEST(PipelineMemoryTrace, CountsDmaBufAndParsesLinearDrmFormatFromCaps) {
    gst_init(nullptr, nullptr);
    char path[] = "/tmp/fedora-recorder-dmabuf-XXXXXX";
    const int fd = mkstemp(path);
    ASSERT_GE(fd, 0);
    unlink(path);
    ASSERT_EQ(ftruncate(fd, 192), 0);
    GstAllocator* allocator = gst_dmabuf_allocator_new();
    ASSERT_NE(allocator, nullptr);
    GstMemory* memory = gst_dmabuf_allocator_alloc(allocator, fd, 192);
    gst_object_unref(allocator);
    ASSERT_NE(memory, nullptr);
    GstBuffer* buffer = gst_buffer_new();
    ASSERT_NE(buffer, nullptr);
    gst_buffer_append_memory(buffer, memory);
    GstCaps* caps = gst_caps_from_string(
        "video/x-raw(memory:DMABuf),format=DMA_DRM,"
        "drm-format=NV12,width=16,height=8,framerate=30/1");
    ASSERT_NE(caps, nullptr);

    const auto observation = sr::fedora::observe_pipeline_memory("dma-test", caps, buffer);
    EXPECT_EQ(observation.memory_count, 1U);
    EXPECT_EQ(observation.dmabuf_memory_count, 1U);
    EXPECT_EQ(observation.memory_types, "dmabuf");
    EXPECT_EQ(observation.drm_format, "NV12")
        << "reported DRM format: " << observation.drm_format;
    EXPECT_EQ(observation.buffer_size_bytes, 192U);
    gst_caps_unref(caps);
    gst_buffer_unref(buffer);
}
