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

#include <atomic>
#include <cstdint>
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

  /**
   * @brief Ownership state of one input surface slot.
   */
  enum class input_surface_state_e {
    free,
    reserved,
    owned_by_encoder
  };

  struct input_surface_state_t {
    input_surface_state_e state = input_surface_state_e::free;
    std::uint64_t frame_index = 0;
    std::uint64_t generation = 0;
  };

  /**
   * @brief Reserve a slot for the next submission.
   * @return The generation this reservation is stamped with.
   */
  inline std::uint64_t reserve_slot(input_surface_state_t &slot) noexcept {
    ++slot.generation;
    slot.state = input_surface_state_e::reserved;
    slot.frame_index = 0;
    return slot.generation;
  }

  /**
   * @brief Record that the encoder accepted the reserved surface.
   * @return true when the slot is already free again, i.e. the driver released
   *         it synchronously from inside the submit call.
   */
  inline bool on_input_accepted(input_surface_state_t &slot, std::uint64_t frame_index) noexcept {
    if (slot.state == input_surface_state_e::free) {
      return true;
    }
    slot.state = input_surface_state_e::owned_by_encoder;
    slot.frame_index = frame_index;
    return false;
  }

  /**
   * @brief Release a slot on behalf of a specific reservation generation.
   * @return false when the release belongs to a superseded reservation and was
   *         therefore ignored.
   */
  inline bool on_surface_released(input_surface_state_t &slot, std::uint64_t generation) noexcept {
    if (generation != slot.generation) {
      return false;
    }
    slot.state = input_surface_state_e::free;
    slot.frame_index = 0;
    return true;
  }

  inline constexpr int maximum_rebuild_attempts = 3;

  /**
   * @brief Admits native QSV initialization and permanently closes on quarantine.
   *
   * A wedged driver must cost the host its native QSV path, not its liveness.
   * Once quarantined the gate stays closed until the process restarts.
   */
  class native_runtime_gate_t {
  public:
    bool try_begin_initialization() noexcept {
      if (quarantined.load(std::memory_order_acquire)) {
        return false;
      }
      bool expected = false;
      return initializing.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
    }

    void end_initialization() noexcept {
      initializing.store(false, std::memory_order_release);
    }

    void quarantine() noexcept {
      quarantined.store(true, std::memory_order_release);
    }

    bool is_quarantined() const noexcept {
      return quarantined.load(std::memory_order_acquire);
    }

  private:
    std::atomic<bool> initializing {false};
    std::atomic<bool> quarantined {false};
  };

  /**
   * @brief Bounded budget for rebuilding the same native session after a fault.
   */
  struct rebuild_budget_t {
    int attempts = 0;

    bool consume() noexcept {
      if (attempts >= maximum_rebuild_attempts) {
        return false;
      }
      ++attempts;
      return true;
    }

    void reset() noexcept {
      attempts = 0;
    }
  };

  /**
   * @brief Map the stored qsv_preset value onto a oneVPL TargetUsage.
   *
   * config.cpp stores 1..7 already; values outside that range are clamped so an
   * invalid setting degrades instead of failing Init.
   */
  inline constexpr int target_usage_from_preset(int preset) noexcept {
    if (preset < 1) {
      return 4;  // balanced default
    }
    if (preset > 7) {
      return 7;
    }
    return preset;
  }

  struct encoder_selection_policy_t {
    bool allow_native = true;
    bool allow_legacy_fallback = false;
  };

  /**
   * @brief Native QSV and the FFmpeg QSV path are separate, explicit contracts.
   *
   * Automatic probing must never make a native feature or initialization failure
   * look successful by selecting the legacy encoder behind the user.
   */
  inline constexpr encoder_selection_policy_t encoder_selection_policy(
    bool user_selected_native
  ) noexcept {
    (void) user_selected_native;
    return encoder_selection_policy_t {true, false};
  }

  inline constexpr int intra_refresh_period_frames = 300;

  struct intra_refresh_plan_t {
    bool enabled = false;
    int cycle_size = 0;
    int qp_delta = 0;
  };

  /**
   * @brief Resolve the Xbox-compatible intra-refresh cycle.
   *
   * User-controlled LTR and intra refresh are mutually exclusive: the reference
   * structure intra refresh builds is incompatible with externally pinned
   * long-term references, and a driver honouring only one of the two is
   * invisible to the read-back contract. The interlock therefore lives here.
   */
  inline constexpr intra_refresh_plan_t resolve_intra_refresh(
    bool client_requested,
    int max_ltr_frames
  ) noexcept {
    if (!client_requested || max_ltr_frames > 0) {
      return intra_refresh_plan_t {};
    }
    return intra_refresh_plan_t {true, intra_refresh_period_frames - 1, 0};
  }

}  // namespace qsv::lifecycle
