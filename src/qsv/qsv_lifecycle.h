/**
 * @file src/qsv/qsv_lifecycle.h
 * @brief Hardware-free ownership and lifecycle policy for the native QSV encoder.
 *
 * Everything in this header is pure decision logic with no oneVPL runtime calls,
 * so it can be compiled and verified standalone without an Intel GPU. Only
 * <vpl/mfxdefs.h> may be included from the SDK; pulling in further headers
 * breaks the standalone test build.
 */
#pragma once

#include <vpl/mfxdefs.h>

namespace qsv::lifecycle {

  /**
   * @brief What the caller must do with a submission result.
   */
  enum class submit_disposition_e {
    accepted,  ///< Input accepted, output may follow.
    input_consumed,  ///< Input consumed, output deferred. Never resubmit the surface.
    retry,  ///< Driver busy. Retry the same submission within the bound.
    rebuild,  ///< Device fault. Rebuild the session.
    quarantine,  ///< Unrecoverable. Quarantine native QSV for the host lifetime.
    fail_closed  ///< Requested configuration was not honoured. Fail the session.
  };

  /**
   * @brief Map a oneVPL status onto the single allowed reaction.
   *
   * MFX_ERR_MORE_DATA is the trap: it reports that the input was consumed and
   * output is deferred, not that the submission failed. Treating it as a retry
   * hands the encoder a surface it already owns.
   */
  inline constexpr submit_disposition_e classify_submit_status(mfxStatus status) noexcept {
    switch (status) {
      case MFX_ERR_NONE:
        return submit_disposition_e::accepted;
      case MFX_ERR_MORE_DATA:
        return submit_disposition_e::input_consumed;
      case MFX_WRN_DEVICE_BUSY:
        return submit_disposition_e::retry;
      case MFX_ERR_GPU_HANG:
      case MFX_ERR_DEVICE_FAILED:
        return submit_disposition_e::rebuild;
      case MFX_ERR_UNDEFINED_BEHAVIOR:
      case MFX_ERR_MEMORY_ALLOC:
        return submit_disposition_e::quarantine;
      default:
        return submit_disposition_e::fail_closed;
    }
  }

  /**
   * @brief Retry one submission while the driver reports backpressure.
   * @param submit Performs the submission and returns its status.
   * @param wait Waits for capacity. Returns true when cancelled.
   * @param should_retry Decides whether a status warrants another attempt.
   * @param max_attempts Inclusive upper bound on submission attempts.
   * @return The status of the final attempt.
   */
  template<class Submit, class Wait, class ShouldRetry>
  inline auto submit_with_bounded_retry(
    Submit submit,
    Wait wait,
    ShouldRetry should_retry,
    int max_attempts
  ) -> decltype(submit()) {
    auto status = submit();
    for (int attempt = 1; attempt < max_attempts; ++attempt) {
      if (!should_retry(status)) {
        return status;
      }
      if (wait()) {
        return status;
      }
      status = submit();
    }
    return status;
  }

}  // namespace qsv::lifecycle
