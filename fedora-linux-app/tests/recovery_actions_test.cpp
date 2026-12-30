#include "recovery_actions.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

namespace {

class RecoveryActionsTest : public ::testing::Test {
protected:
    std::filesystem::path root = std::filesystem::temp_directory_path() / "fedora-screen-recorder-recovery-test";

    void SetUp() override { std::filesystem::remove_all(root); std::filesystem::create_directories(root); }
    void TearDown() override { std::filesystem::remove_all(root); }
};

TEST_F(RecoveryActionsTest, IdentifiesPartialWithoutChangingIt) {
    const auto partial = root / "capture.partial.mp4";
    std::ofstream(partial) << "partial";
    std::ofstream(partial.string() + ".diagnostics.txt") << "diagnostics";

    EXPECT_EQ(sr::fedora::inspect_orphan_partial(partial), sr::fedora::OrphanInspection::UnfinishedFile);
    EXPECT_TRUE(std::filesystem::exists(partial));
    EXPECT_TRUE(std::filesystem::exists(partial.string() + ".diagnostics.txt"));
    EXPECT_FALSE(std::filesystem::exists(root / "capture.mp4"));
}

TEST_F(RecoveryActionsTest, DeletionRequiresExplicitConfirmation) {
    const auto partial = root / "capture.partial.mp4";
    std::ofstream(partial) << "partial";
    std::ofstream(partial.string() + ".diagnostics.txt") << "diagnostics";

    EXPECT_EQ(sr::fedora::delete_orphan_partial(partial),
              sr::fedora::DeleteOrphanResult::ConfirmationRequired);
    EXPECT_TRUE(std::filesystem::exists(partial));
    EXPECT_TRUE(std::filesystem::exists(partial.string() + ".diagnostics.txt"));
}

TEST_F(RecoveryActionsTest, ConfirmedDeletionRemovesOnlyThePartialAndSidecar) {
    const auto partial = root / "capture.partial.mp4";
    const auto completed = root / "capture.mp4";
    std::ofstream(partial) << "partial";
    std::ofstream(partial.string() + ".diagnostics.txt") << "diagnostics";
    std::ofstream(completed) << "completed";

    EXPECT_EQ(sr::fedora::delete_orphan_partial(partial, true),
              sr::fedora::DeleteOrphanResult::Deleted);
    EXPECT_FALSE(std::filesystem::exists(partial));
    EXPECT_FALSE(std::filesystem::exists(partial.string() + ".diagnostics.txt"));
    EXPECT_TRUE(std::filesystem::exists(completed));
}

TEST_F(RecoveryActionsTest, RejectsSymlinkAndNonPartialPaths) {
    const auto target = root / "capture.mp4";
    const auto link = root / "capture.partial.mp4";
    std::ofstream(target) << "completed";
    std::filesystem::create_symlink(target, link);

    EXPECT_EQ(sr::fedora::inspect_orphan_partial(link), sr::fedora::OrphanInspection::Invalid);
    EXPECT_EQ(sr::fedora::delete_orphan_partial(link, true), sr::fedora::DeleteOrphanResult::Invalid);
    EXPECT_TRUE(std::filesystem::exists(target));
    EXPECT_EQ(sr::fedora::inspect_orphan_partial(target), sr::fedora::OrphanInspection::Invalid);
}

TEST_F(RecoveryActionsTest, ReportsMissingPartial) {
    EXPECT_EQ(sr::fedora::inspect_orphan_partial(root / "missing.partial.mp4"),
              sr::fedora::OrphanInspection::Missing);
}

TEST_F(RecoveryActionsTest, IdentifiesUnfinishedMatroskaVoiceArchive) {
    const auto partial = root / "Voice Recording.partial.mka";
    std::ofstream(partial) << "partial";
    EXPECT_EQ(sr::fedora::inspect_orphan_partial(partial), sr::fedora::OrphanInspection::UnfinishedFile);
}

TEST_F(RecoveryActionsTest, SegmentedPartialDeletionRemovesSharedDiagnosticsSidecar) {
    const auto partial = root / "capture-00003.partial.mp4";
    const auto sidecar = root / "capture.partial.mp4.diagnostics.txt";
    const auto first = root / "capture-00000.partial.mp4";
    const auto second = root / "capture-00001.partial.mp4";
    std::ofstream(partial) << "partial";
    std::ofstream(first) << "partial";
    std::ofstream(second) << "partial";
    std::ofstream(sidecar) << "diagnostics";
    EXPECT_EQ(sr::fedora::diagnostics_path_for_partial_segment(partial), sidecar);
    EXPECT_TRUE(sr::fedora::is_segmented_partial(partial));
    EXPECT_FALSE(sr::fedora::is_first_partial_segment(partial));
    EXPECT_TRUE(sr::fedora::is_first_partial_segment(first));
    EXPECT_EQ(sr::fedora::delete_orphan_partial(partial, true),
              sr::fedora::DeleteOrphanResult::Deleted);
    EXPECT_FALSE(std::filesystem::exists(partial));
    EXPECT_FALSE(std::filesystem::exists(first));
    EXPECT_FALSE(std::filesystem::exists(second));
    EXPECT_FALSE(std::filesystem::exists(sidecar));
}

}  // namespace
