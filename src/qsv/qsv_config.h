/**
 * @file src/qsv/qsv_config.h
 * @brief Configuration for the native QSV encoder.
 */
#pragma once

#include <cstdint>
#include <optional>

namespace qsv {

  /**
   * @brief HDR metadata, in the units oneVPL expects.
   */
  struct qsv_hdr_metadata {
    struct {
      uint16_t x;  // Normalized to 50,000
      uint16_t y;  // Normalized to 50,000
    } displayPrimaries[3];  // RGB order

    struct {
      uint16_t x;
      uint16_t y;
    } whitePoint;

    uint16_t maxDisplayLuminance;  // Nits
    uint16_t minDisplayLuminance;  // 1/10000th of a nit
    uint16_t maxContentLightLevel;  // Nits
    uint16_t maxFrameAverageLightLevel;  // Nits
  };

  /**
   * @brief Native QSV encoder configuration.
   *
   * nullopt means "do not set the property and leave the driver default alone",
   * which is deliberately distinct from an explicit value.
   */
  struct qsv_config {
    // TargetUsage 1..7 (1 = quality, 7 = speed). Already mapped by the caller
    // through qsv::lifecycle::target_usage_from_preset.
    int target_usage = 4;

    // MFX_RATECONTROL_* value.
    std::optional<int> rate_control;

    // Quality 1..51. Carries QVBRQuality with MFX_RATECONTROL_QVBR and
    // ICQQuality with MFX_RATECONTROL_ICQ; ignored by every other mode.
    std::optional<int> qvbr_quality;

    // Quantization parameter for MFX_RATECONTROL_CQP. nullopt leaves the QP to
    // the runtime, which is what a zero QP means to oneVPL.
    std::optional<int> constant_qp;

    // CO2.LookAheadDepth, 0 = disabled.
    std::optional<int> lookahead_depth;

    // H.264 entropy coding (0 = CABAC, 1 = CAVLC, nullopt = driver default).
    std::optional<int> cavlc;

    // Long-term references for RFI, 0 = disabled.
    int max_ltr_frames = 0;

    // mfxVideoParam.AsyncDepth.
    std::optional<int> async_depth;

    // LowPower/VDENC. nullopt = let the runtime decide.
    std::optional<bool> low_power;

    // CO2.MaxFrameSize / CO3.MaxFrameSizeI/P in bytes, 0 = disabled.
    std::optional<uint32_t> max_frame_size;

    // CO3.WinBRCMaxAvgKbps together with a one-second WinBRCSize, 0 = disabled.
    std::optional<int> win_brc_max_avg_kbps;

    // CO3.ScenarioInfo, set to MFX_SCENARIO_REMOTE_GAMING for streaming.
    bool remote_gaming_scenario = true;

    // Xbox intra refresh, honoured only when the client requested it and no
    // user-controlled LTR is active (see lifecycle::resolve_intra_refresh).
    bool intra_refresh_requested = false;
  };

}  // namespace qsv
