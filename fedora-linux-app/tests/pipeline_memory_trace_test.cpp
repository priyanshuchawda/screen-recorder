#include "pipeline_memory_trace.h"

#include <gtest/gtest.h>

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
