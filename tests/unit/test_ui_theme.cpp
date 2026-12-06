#include <gtest/gtest.h>

#include "app/ui_theme.h"

TEST(UiThemeTest, PrimaryButtonUsesAccentHierarchy) {
    const auto normal = sr::ui::button_visual(sr::ui::ButtonRole::Primary,
                                             sr::ui::ButtonInteraction::Normal);
    const auto hot = sr::ui::button_visual(sr::ui::ButtonRole::Primary,
                                          sr::ui::ButtonInteraction::Hot);
    const auto pressed = sr::ui::button_visual(sr::ui::ButtonRole::Primary,
                                              sr::ui::ButtonInteraction::Pressed);

    EXPECT_EQ(normal.fill, sr::ui::kAccent);
    EXPECT_EQ(hot.fill, sr::ui::kAccentHot);
    EXPECT_EQ(pressed.fill, sr::ui::kAccentPressed);
    EXPECT_EQ(normal.text, sr::ui::kTextStrong);
}

TEST(UiThemeTest, SecondaryButtonKeepsSubtleNativeContrast) {
    const auto normal = sr::ui::button_visual(sr::ui::ButtonRole::Secondary,
                                             sr::ui::ButtonInteraction::Normal);
    const auto pressed = sr::ui::button_visual(sr::ui::ButtonRole::Secondary,
                                              sr::ui::ButtonInteraction::Pressed);

    EXPECT_EQ(normal.fill, sr::ui::kSurfaceRaised);
    EXPECT_EQ(normal.border, sr::ui::kBorder);
    EXPECT_EQ(normal.text, sr::ui::kText);
    EXPECT_EQ(pressed.fill, sr::ui::kSurfacePressed);
}

TEST(UiThemeTest, DisabledButtonUsesMutedAccessibleState) {
    const auto primary_disabled =
        sr::ui::button_visual(sr::ui::ButtonRole::Primary,
                              sr::ui::ButtonInteraction::Disabled);
    const auto secondary_disabled =
        sr::ui::button_visual(sr::ui::ButtonRole::Secondary,
                              sr::ui::ButtonInteraction::Disabled);

    EXPECT_EQ(primary_disabled.fill, sr::ui::kSurfaceDisabled);
    EXPECT_EQ(secondary_disabled.fill, sr::ui::kSurfaceDisabled);
    EXPECT_EQ(primary_disabled.text, sr::ui::kTextDisabled);
    EXPECT_EQ(secondary_disabled.text, sr::ui::kTextDisabled);
}

TEST(UiThemeTest, GeometryStaysCompactAndStable) {
    EXPECT_EQ(sr::ui::kButtonCornerRadius, 6);
    EXPECT_EQ(sr::ui::kButtonFocusInset, 3);
    EXPECT_GE(sr::ui::kButtonCornerRadius, 4);
    EXPECT_LE(sr::ui::kButtonCornerRadius, 8);
}

TEST(UiThemeTest, OverlayCloseTargetIsInsetAndClickable) {
    const RECT host{0, 0, 280, 210};
    const RECT close = sr::ui::overlay_close_rect(host);

    EXPECT_EQ(close.left, 244);
    EXPECT_EQ(close.top, 8);
    EXPECT_EQ(close.right, 272);
    EXPECT_EQ(close.bottom, 32);
    EXPECT_TRUE(sr::ui::point_in_rect(close, 260, 20));
    EXPECT_FALSE(sr::ui::point_in_rect(close, 243, 20));
    EXPECT_FALSE(sr::ui::point_in_rect(close, 260, 32));
}

TEST(UiThemeTest, CameraOverlayControlsAreAccessibleAndDoNotOverlap) {
    const RECT host{0, 0, 280, 210};
    const RECT toggle = sr::ui::overlay_camera_toggle_rect(host);
    const RECT minimize = sr::ui::overlay_minimize_rect(host);
    const RECT close = sr::ui::overlay_close_rect(host);

    EXPECT_EQ(toggle.left, 180);
    EXPECT_EQ(toggle.right, 208);
    EXPECT_EQ(minimize.left, 212);
    EXPECT_EQ(minimize.right, 240);
    EXPECT_EQ(close.left, 244);
    EXPECT_TRUE(toggle.right < minimize.left);
    EXPECT_TRUE(minimize.right < close.left);

    const RECT high_dpi_host{0, 0, 420, 315};
    const RECT high_dpi_toggle = sr::ui::overlay_camera_toggle_rect(high_dpi_host, 144);
    const RECT high_dpi_minimize = sr::ui::overlay_minimize_rect(high_dpi_host, 144);
    const RECT high_dpi_close = sr::ui::overlay_close_rect(high_dpi_host, 144);
    EXPECT_TRUE(high_dpi_toggle.right < high_dpi_minimize.left);
    EXPECT_TRUE(high_dpi_minimize.right < high_dpi_close.left);
    EXPECT_EQ(high_dpi_close.right, high_dpi_host.right - 12);
}

TEST(UiThemeTest, CameraOverlayHeaderHasNoVisibleTitleAndUsesIconTargets) {
    EXPECT_LT(sr::ui::kOverlayCameraToggleWidth, 32);
    EXPECT_LT(sr::ui::kOverlayMinimizeWidth, 32);
    EXPECT_LT(sr::ui::kOverlayCloseWidth, 32);
    EXPECT_EQ(sr::ui::kOverlayCameraToggleWidth, 28);
    EXPECT_EQ(sr::ui::kOverlayMinimizeWidth, 28);
    EXPECT_EQ(sr::ui::kOverlayCloseWidth, 28);
}

TEST(UiThemeTest, OverlayCameraActionIsCenteredUnderNoFrameText) {
    const RECT content{0, 36, 280, 210};
    const RECT action = sr::ui::overlay_camera_action_rect(content);

    EXPECT_EQ(action.left, 42);
    EXPECT_EQ(action.right, 238);
    EXPECT_EQ(action.top, 135);
    EXPECT_EQ(action.bottom, 165);
    EXPECT_TRUE(sr::ui::point_in_rect(action, 140, 150));
    EXPECT_FALSE(sr::ui::point_in_rect(action, 140, 165));
}

TEST(UiThemeTest, OverlayCameraActionClampsInsideNarrowContent) {
    const RECT content{0, 36, 120, 80};
    const RECT action = sr::ui::overlay_camera_action_rect(content);

    EXPECT_EQ(action.left, 12);
    EXPECT_EQ(action.right, 108);
    EXPECT_GE(action.top, content.top);
    EXPECT_LE(action.bottom, content.bottom);
}

TEST(UiThemeTest, MainWindowMinimumSizeAllowsResizableChrome) {
    EXPECT_GE(sr::ui::kMainWindowMinWidth, 640);
    EXPECT_GE(sr::ui::kMainWindowMinHeight, 360);
}

TEST(UiThemeTest, StatusVisualKeepsIdleQuiet) {
    const sr::ui::StatusVisual default_visual{};
    EXPECT_FALSE(default_visual.animated);
    const auto idle = sr::ui::status_visual(sr::ui::StatusTone::Idle, true);

    EXPECT_EQ(idle.accent, sr::ui::kStatusIdle);
    EXPECT_EQ(idle.fill, sr::ui::kSurface);
    EXPECT_EQ(idle.text, sr::ui::kTextMuted);
    EXPECT_FALSE(idle.animated);
}

TEST(UiThemeTest, StatusPillUsesContentWidthAndClampsLongLabels) {
    EXPECT_EQ(sr::ui::status_pill_width_dip(0, 240),
              sr::ui::kStatusPillMinimumWidthDip);
    EXPECT_EQ(sr::ui::status_pill_width_dip(30, 240),
              sr::ui::kStatusPillMinimumWidthDip);
    EXPECT_EQ(sr::ui::status_pill_width_dip(60, 240),
              60 + sr::ui::kStatusPillHorizontalChromeDip);
    EXPECT_EQ(sr::ui::status_pill_width_dip(220, 240), 240);
    EXPECT_EQ(sr::ui::status_pill_width_dip(30, 60), 60);
    EXPECT_EQ(sr::ui::status_pill_width_dip(30, 0), 0);
}

TEST(UiThemeTest, StatusVisualAnimatesRecordingOnlyWhenMotionAllowed) {
    const auto motion =
        sr::ui::status_visual(sr::ui::StatusTone::Recording, true);
    const auto reduced_motion =
        sr::ui::status_visual(sr::ui::StatusTone::Recording, false);

    EXPECT_EQ(motion.accent, sr::ui::kRecording);
    EXPECT_EQ(motion.fill, RGB(68, 27, 31));
    EXPECT_TRUE(motion.animated);
    EXPECT_EQ(reduced_motion.accent, sr::ui::kRecording);
    EXPECT_FALSE(reduced_motion.animated);
}

TEST(UiThemeTest, StatusPulseFallsBackToStaticWhenReducedMotion) {
    EXPECT_EQ(sr::ui::status_pulse_color(sr::ui::StatusTone::Recording,
                                         false, true),
              sr::ui::kRecording);
    EXPECT_EQ(sr::ui::status_pulse_color(sr::ui::StatusTone::Recording,
                                         true, true),
              sr::ui::kRecordingHot);
    EXPECT_EQ(sr::ui::status_pulse_color(sr::ui::StatusTone::Recording,
                                         true, false),
              sr::ui::kRecording);
    EXPECT_EQ(sr::ui::status_pulse_color(sr::ui::StatusTone::Paused,
                                         true, true),
              sr::ui::kPaused);
}

TEST(UiThemeTest, StatusVisualProvidesDistinctPausedAndStoppingTone) {
    const auto paused = sr::ui::status_visual(sr::ui::StatusTone::Paused, true);
    const auto stopping =
        sr::ui::status_visual(sr::ui::StatusTone::Stopping, true);

    EXPECT_EQ(paused.accent, sr::ui::kPaused);
    EXPECT_EQ(stopping.accent, sr::ui::kStopping);
    EXPECT_FALSE(paused.animated);
    EXPECT_FALSE(stopping.animated);
    EXPECT_NE(paused.accent, stopping.accent);
}

TEST(UiThemeTest, RecordingResultsHaveDistinctLabelsAndStatusTones) {
    using sr::RecordingOutcome;
    using sr::ui::StatusTone;

    EXPECT_STREQ(sr::ui::result_status_label(RecordingOutcome::NotRun), L"Idle");
    EXPECT_STREQ(sr::ui::result_status_label(RecordingOutcome::Complete), L"Saved");
    EXPECT_STREQ(sr::ui::result_status_label(RecordingOutcome::CompleteWithWarnings),
                 L"Saved with warnings · details");
    EXPECT_STREQ(sr::ui::result_status_label(RecordingOutcome::Incomplete),
                 L"Incomplete · details");
    EXPECT_STREQ(sr::ui::result_status_label(RecordingOutcome::FailedPartialKept),
                 L"Partial file kept · details");

    EXPECT_EQ(sr::ui::status_tone_for_result(RecordingOutcome::NotRun), StatusTone::Idle);
    EXPECT_EQ(sr::ui::status_tone_for_result(RecordingOutcome::Complete), StatusTone::Saved);
    EXPECT_EQ(sr::ui::status_tone_for_result(RecordingOutcome::CompleteWithWarnings),
              StatusTone::Warning);
    EXPECT_EQ(sr::ui::status_tone_for_result(RecordingOutcome::Incomplete),
              StatusTone::Incomplete);
    EXPECT_EQ(sr::ui::status_tone_for_result(RecordingOutcome::FailedPartialKept),
              StatusTone::Incomplete);

    EXPECT_FALSE(sr::ui::status_visual(StatusTone::Saved, true).animated);
    EXPECT_FALSE(sr::ui::status_visual(StatusTone::Warning, true).animated);
    EXPECT_FALSE(sr::ui::status_visual(StatusTone::Incomplete, true).animated);
    EXPECT_EQ(sr::ui::status_visual(StatusTone::Saved, true).accent, sr::ui::kSaved);
    EXPECT_EQ(sr::ui::status_visual(StatusTone::Warning, true).accent,
              sr::ui::kResultWarning);
    EXPECT_EQ(sr::ui::status_visual(StatusTone::Incomplete, true).accent,
              sr::ui::kIncomplete);
}
