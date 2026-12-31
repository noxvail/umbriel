#include "output/hdr_metadata.h"

#include "check.h"
#include "config/outputs.h"
#include "output/protocol_color_description.h"

#include <array>
#include <cmath>
#include <cstdint>

namespace {

  std::array<uint8_t, 256> hdrEdid(uint8_t average = 64) {
    std::array<uint8_t, 256> edid{};
    edid[0] = 0x00;
    edid[1] = 0xFF;
    edid[2] = 0xFF;
    edid[3] = 0xFF;
    edid[4] = 0xFF;
    edid[5] = 0xFF;
    edid[6] = 0xFF;
    edid[7] = 0x00;
    edid[8] = 0x4C;
    edid[9] = 0x2D;
    edid[10] = 0x01;
    edid[11] = 0x00;
    edid[18] = 0x01;
    edid[19] = 0x04;
    edid[20] = 0x80;
    edid[21] = 60;
    edid[22] = 34;
    edid[23] = 120;
    edid[24] = 0x0A;
    edid[126] = 1;

    constexpr size_t extension = 128;
    edid[extension] = 0x02;
    edid[extension + 1] = 0x03;
    edid[extension + 2] = 11;
    edid[extension + 4] = 0xE6;
    edid[extension + 5] = 0x06;
    edid[extension + 6] = 0x05;
    edid[extension + 7] = 0x01;
    edid[extension + 8] = 96;
    edid[extension + 9] = average;
    edid[extension + 10] = 18;

    const auto finishChecksum = [&](size_t offset) {
      uint8_t checksum = 0;
      for (size_t index = 0; index < 127; ++index) {
        checksum = static_cast<uint8_t>(checksum + edid[offset + index]);
      }
      edid[offset + 127] = static_cast<uint8_t>(0 - checksum);
    };
    finishChecksum(0);
    finishChecksum(extension);
    return edid;
  }

} // namespace

UMBRIEL_TEST(edidStaticMetadataPopulatesHdrOutputDescription) {
  const auto edid = hdrEdid();
  const auto metadata = umbriel::hdrStaticMetadataFromEdid(edid);
  CHECK(metadata.has_value());
  if (!metadata) {
    return;
  }

  CHECK_NEAR(metadata->maxLuminance, 400.0, 0.01);
  CHECK_NEAR(metadata->maxFrameAverageLuminance, 200.0, 0.01);
  CHECK(metadata->minLuminance > 0.0);

  const wlr_color_primaries displayPrimaries{
      .red = {.x = 0.68F, .y = 0.32F},
      .green = {.x = 0.265F, .y = 0.69F},
      .blue = {.x = 0.15F, .y = 0.06F},
      .white = {.x = 0.3127F, .y = 0.329F},
  };
  const wlr_output_image_description description =
      umbriel::makeHdrOutputDescription(&displayPrimaries, umbriel::resolveHdrLuminance(metadata, nullptr));
  CHECK(description.primaries == WLR_COLOR_NAMED_PRIMARIES_BT2020);
  CHECK(description.transfer_function == WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ);
  CHECK_NEAR(description.mastering_luminance.min, metadata->minLuminance, 0.01);
  CHECK_NEAR(description.mastering_luminance.max, 400.0, 0.01);
  CHECK_NEAR(description.max_cll, 400.0, 0.01);
  CHECK_NEAR(description.max_fall, 200.0, 0.01);
  CHECK_NEAR(description.mastering_display_primaries.red.x, displayPrimaries.red.x, 0.01);
  CHECK_NEAR(description.mastering_display_primaries.white.y, displayPrimaries.white.y, 0.01);
}

UMBRIEL_TEST(hdrDescriptionFallsBackToBt2020TargetPrimaries) {
  const wlr_output_image_description description = umbriel::makeHdrOutputDescription(nullptr, {});
  wlr_color_primaries bt2020{};
  wlr_color_primaries_from_named(&bt2020, WLR_COLOR_NAMED_PRIMARIES_BT2020);

  CHECK_NEAR(description.mastering_display_primaries.red.x, bt2020.red.x, 0.01);
  CHECK_NEAR(description.mastering_display_primaries.green.y, bt2020.green.y, 0.01);
  CHECK_NEAR(description.mastering_display_primaries.blue.x, bt2020.blue.x, 0.01);
  CHECK_NEAR(description.mastering_display_primaries.white.y, bt2020.white.y, 0.01);
  CHECK_EQ(description.mastering_luminance.max, 0.0);
  CHECK_EQ(description.max_cll, 0.0);
  CHECK_EQ(description.max_fall, 0.0);
}

UMBRIEL_TEST(nonHdrEdidDoesNotProduceStaticMetadata) {
  std::array<uint8_t, 128> edid{};
  CHECK(!umbriel::hdrStaticMetadataFromEdid(edid).has_value());
}

UMBRIEL_TEST(luminanceOverridesReplaceOnlyConfiguredEdidFields) {
  const auto edid = umbriel::hdrStaticMetadataFromEdid(hdrEdid());
  CHECK(edid.has_value());
  if (!edid) {
    return;
  }
  umbriel::OutputRule rule;
  CHECK(umbriel::resolveHdrLuminance(edid, &rule).metadata == edid);
  rule.hdrMaxLuminance = 150.49;
  const auto lower = umbriel::resolveHdrLuminance(edid, &rule);
  CHECK(lower.metadata && lower.metadata->minLuminance == edid->minLuminance);
  CHECK(lower.metadata && lower.metadata->maxLuminance == 150.0);
  CHECK(lower.metadata && lower.metadata->maxFrameAverageLuminance == 150.0);
  CHECK(lower.maxFallCapped);
  CHECK(lower.minSource == "edid" && lower.maxSource == "config" && lower.maxFallSource == "edid");

  rule.hdrMaxLuminance.reset();
  rule.hdrMinLuminance = 0.0;
  rule.hdrMaxAverageLuminance = 600.0;
  const auto higher = umbriel::resolveHdrLuminance(edid, &rule);
  CHECK(higher.metadata && higher.metadata->minLuminance == 0.0);
  CHECK(higher.metadata && higher.metadata->maxFrameAverageLuminance == edid->maxLuminance);
  CHECK(higher.maxFallCapped);
  CHECK(higher.minSource == "config" && higher.maxSource == "edid" && higher.maxFallSource == "config");
  CHECK(umbriel::resolveHdrLuminance(edid, nullptr).metadata == edid);
}

UMBRIEL_TEST(luminanceOverridesCapTheOriginalEdidAverageOnlyAfterResolvingThePeak) {
  const auto edid = umbriel::hdrStaticMetadataFromEdid(hdrEdid(128));
  const auto capped = umbriel::resolveHdrLuminance(edid, nullptr);
  CHECK(capped.metadata && capped.metadata->maxFrameAverageLuminance == 400.0);
  CHECK(capped.maxFallCapped && capped.maxFallSource == "edid");

  umbriel::OutputRule rule;
  rule.hdrMaxLuminance = 1000.0;
  const auto raised = umbriel::resolveHdrLuminance(edid, &rule);
  CHECK(raised.metadata && raised.metadata->maxFrameAverageLuminance == 800.0);
  CHECK(!raised.maxFallCapped && raised.maxFallSource == "edid");
  const auto missing = umbriel::resolveHdrLuminance(umbriel::hdrStaticMetadataFromEdid(hdrEdid(0)), &rule);
  CHECK(missing.metadata && missing.metadata->maxFrameAverageLuminance == 0.0);
  CHECK(!missing.maxFallCapped && missing.maxFallSource == "none");
}

UMBRIEL_TEST(luminanceOverridesWithoutEdidKeepMissingFieldsUndefined) {
  umbriel::OutputRule rule;
  CHECK(!umbriel::resolveHdrLuminance(std::nullopt, &rule).metadata);
  rule.hdrMaxAverageLuminance = 250.5;
  const auto average = umbriel::resolveHdrLuminance(std::nullopt, &rule);
  CHECK(average.metadata && average.metadata->maxFrameAverageLuminance == 251.0);
  CHECK(average.metadata && average.metadata->maxLuminance == 0.0);
  CHECK(!average.maxFallCapped);
  CHECK(average.maxSource == "none" && average.minSource == "none" && average.maxFallSource == "config");

  rule.hdrMaxLuminance = 999.5;
  rule.hdrMinLuminance = 0.00046;
  const auto resolved = umbriel::resolveHdrLuminance(std::nullopt, &rule);
  const auto output = umbriel::makeHdrOutputDescription(nullptr, resolved);
  CHECK_EQ(output.mastering_luminance.min, 0.0005);
  CHECK_EQ(output.mastering_luminance.max, 1000.0);
  CHECK_EQ(output.max_cll, 1000.0);
  CHECK_EQ(output.max_fall, 251.0);
  const auto preferred = umbriel::outputColorDescription(&output, 203.0F);
  CHECK_EQ(preferred.luminances.reference, 203.0F);
  CHECK(preferred.data.has_mastering_luminance);
  CHECK_EQ(preferred.data.mastering_luminance.min, 0.0005F);
  CHECK_EQ(preferred.data.mastering_luminance.max, 1000.0F);
  CHECK_EQ(preferred.data.max_cll, 1000U);
  CHECK_EQ(preferred.data.max_fall, 251U);
  rule.hdrMaxAverageLuminance.reset();
  const auto reset = umbriel::resolveHdrLuminance(std::nullopt, &rule);
  const auto changed = umbriel::makeHdrOutputDescription(nullptr, reset);
  CHECK(!umbriel::colorDescriptionsEqual(preferred, umbriel::outputColorDescription(&changed, 203.0F)));
}

UMBRIEL_TEST(configuredHdrMinimumSurvivesDrmEncoding) {
  umbriel::OutputRule rule;
  rule.hdrMaxLuminance = 1000.0;
  for (uint32_t units = 0; units <= UINT16_MAX; ++units) {
    const double minimum = units / 10000.0;
    rule.hdrMinLuminance = minimum;
    const auto resolved = umbriel::resolveHdrLuminance(std::nullopt, &rule);
    const auto output = umbriel::makeHdrOutputDescription(nullptr, resolved);
    const auto encoded = static_cast<uint16_t>(output.mastering_luminance.min * 10000.0);
    if (encoded != units) {
      CHECK_EQ(encoded, units);
      return;
    }
    CHECK_EQ(resolved.metadata->minLuminance, minimum);
    CHECK_EQ(static_cast<float>(output.mastering_luminance.min), static_cast<float>(minimum));
  }
  const umbriel::HdrStaticMetadata edid{.minLuminance = 0.0003, .maxLuminance = 1000.0};
  rule.hdrMinLuminance.reset();
  const auto inherited = umbriel::resolveHdrLuminance(edid, &rule);
  CHECK_EQ(umbriel::makeHdrOutputDescription(nullptr, inherited).mastering_luminance.min, edid.minLuminance);
}

UMBRIEL_TEST(luminanceMinimumMustStayBelowKnownPeakAfterQuantization) {
  umbriel::OutputRule rule;
  rule.hdrMinLuminance = 0.99999;
  rule.hdrMaxLuminance = 1.1;
  const umbriel::HdrStaticMetadata edid{.minLuminance = 0.05, .maxLuminance = 400.0};
  const auto equal = umbriel::resolveHdrLuminance(edid, &rule);
  CHECK(equal.rejectedMin == 1.0);
  CHECK(equal.minSource == "edid" && equal.metadata && equal.metadata->minLuminance == 0.05);
  rule.hdrMinLuminance = 6.5535;
  const auto inverted = umbriel::resolveHdrLuminance(std::nullopt, &rule);
  CHECK(inverted.rejectedMin == 6.5535);
  CHECK(inverted.minSource == "none" && inverted.metadata && inverted.metadata->minLuminance == 0.0);
  rule.hdrMaxLuminance.reset();
  const auto unknown = umbriel::resolveHdrLuminance(std::nullopt, &rule);
  CHECK(!unknown.rejectedMin && unknown.metadata && unknown.metadata->minLuminance == 6.5535);
}

int main() { return RUN_TESTS(); }
