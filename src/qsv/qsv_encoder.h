/**
 * @file src/qsv/qsv_encoder.h
 * @brief Standalone QSV encoder interface.
 */
#pragma once

#include "qsv_config.h"
#include "qsv_encoded_frame.h"
#include "src/platform/common.h"
#include "src/video.h"
#include "src/video_colorspace.h"

#include <chrono>

namespace qsv {

  /**
   * @brief Standalone QSV encoder interface.
   */
  class qsv_encoder {
  public:
    virtual ~qsv_encoder() = default;

    virtual bool create_encoder(
      const qsv_config &config,
      const video::config_t &client_config,
      const video::sunshine_colorspace_t &colorspace,
      platf::pix_fmt_e buffer_format
    ) = 0;

    virtual void destroy_encoder() = 0;

    /**
     * @brief Encode the next frame from the platform input surface.
     * @return Encoded frames in presentation order; may be more than one when a
     *         transient delay left earlier output queued.
     */
    virtual qsv_encode_result encode_frame(uint64_t frame_index, bool force_idr) = 0;

    /** @brief Collect output from already accepted input without submitting more. */
    virtual qsv_encode_result drain_output(std::chrono::milliseconds timeout) = 0;

    /** @brief Whether accepted input has output due or already queued. */
    virtual bool has_output_due() = 0;

    /** @brief Whether an encoded packet is queued for immediate delivery. */
    virtual bool has_completed_output() = 0;

    /** @brief Tell oneVPL no more input follows and flush deferred output. */
    virtual bool begin_drain() = 0;

    /**
     * @brief Perform reference frame invalidation.
     * @return false on error; the caller must then force an IDR.
     */
    virtual bool invalidate_ref_frames(uint64_t first_frame, uint64_t last_frame) = 0;

    virtual bool set_bitrate(int bitrate_kbps) = 0;

    /** @brief Apply or clear HDR metadata. */
    virtual bool set_hdr_metadata(const std::optional<qsv_hdr_metadata> &metadata) = 0;

    /** @brief The D3D11 input texture the encoder reads from. */
    virtual void *get_input_texture() = 0;
  };

}  // namespace qsv
