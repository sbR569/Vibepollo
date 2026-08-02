/**
 * @file tests/unit/platform/windows/test_native_qsv_review.cpp
 * @brief Behavioral tests for native QSV ownership and lifecycle policy.
 */

#include "src/qsv/qsv_lifecycle.h"

#include <cstddef>
#include <vector>

#ifndef SUNSHINE_QSV_LIFECYCLE_STANDALONE
  #include "../../../tests_common.h"
#endif

namespace {

  bool more_data_never_resubmits_the_same_surface() {
    using namespace qsv::lifecycle;
    // MFX_ERR_MORE_DATA means the input was consumed and output is deferred.
    // Resubmitting the surface would hand the encoder a frame it already owns.
    return classify_submit_status(MFX_ERR_MORE_DATA) == submit_disposition_e::input_consumed &&
           classify_submit_status(MFX_ERR_NONE) == submit_disposition_e::accepted &&
           classify_submit_status(MFX_WRN_DEVICE_BUSY) == submit_disposition_e::retry;
  }

  bool device_faults_request_a_rebuild_and_never_a_retry() {
    using namespace qsv::lifecycle;
    return classify_submit_status(MFX_ERR_GPU_HANG) == submit_disposition_e::rebuild &&
           classify_submit_status(MFX_ERR_DEVICE_FAILED) == submit_disposition_e::rebuild &&
           classify_submit_status(MFX_ERR_UNDEFINED_BEHAVIOR) == submit_disposition_e::quarantine &&
           classify_submit_status(MFX_ERR_MEMORY_ALLOC) == submit_disposition_e::quarantine;
  }

  bool corrected_parameters_fail_closed() {
    using namespace qsv::lifecycle;
    // The driver silently correcting a requested parameter is exactly what the
    // read-back contract forbids. It must not look like success.
    return classify_submit_status(MFX_WRN_INCOMPATIBLE_VIDEO_PARAM) ==
           submit_disposition_e::fail_closed;
  }

  bool backpressure_retries_the_same_submission_until_accepted() {
    using namespace qsv::lifecycle;
    const std::vector<mfxStatus> responses {
      MFX_WRN_DEVICE_BUSY,
      MFX_WRN_DEVICE_BUSY,
      MFX_ERR_NONE,
    };
    std::size_t submit_count = 0;
    int wait_count = 0;
    const auto result = submit_with_bounded_retry(
      [&]() {
        return responses.at(submit_count++);
      },
      [&]() {
        ++wait_count;
        return false;
      },
      [](mfxStatus value) {
        return classify_submit_status(value) == submit_disposition_e::retry;
      },
      20
    );
    return result == MFX_ERR_NONE && submit_count == 3 && wait_count == 2;
  }

  bool exhausted_backpressure_stops_at_the_bound() {
    using namespace qsv::lifecycle;
    std::size_t submit_count = 0;
    const auto result = submit_with_bounded_retry(
      [&]() {
        ++submit_count;
        return MFX_WRN_DEVICE_BUSY;
      },
      []() {
        return false;
      },
      [](mfxStatus value) {
        return classify_submit_status(value) == submit_disposition_e::retry;
      },
      5
    );
    // The bound is inclusive: five attempts, then give up with the last status.
    return result == MFX_WRN_DEVICE_BUSY && submit_count == 5;
  }

  bool a_cancelling_waiter_aborts_the_retry_loop() {
    using namespace qsv::lifecycle;
    std::size_t submit_count = 0;
    const auto result = submit_with_bounded_retry(
      [&]() {
        ++submit_count;
        return MFX_WRN_DEVICE_BUSY;
      },
      []() {
        return true;
      },  // cancelled
      [](mfxStatus value) {
        return classify_submit_status(value) == submit_disposition_e::retry;
      },
      20
    );
    return result == MFX_WRN_DEVICE_BUSY && submit_count == 1;
  }

  bool a_stale_release_cannot_recycle_the_next_occupant() {
    using namespace qsv::lifecycle;
    input_surface_state_t slot {};

    const auto first_generation = reserve_slot(slot);
    on_input_accepted(slot, 41);
    // The driver releases the first wrapper only after the slot was reserved again.
    const auto second_generation = reserve_slot(slot);
    const bool stale_ignored = !on_surface_released(slot, first_generation);
    const bool current_accepted = on_surface_released(slot, second_generation);

    return first_generation != second_generation && stale_ignored && current_accepted &&
           slot.state == input_surface_state_e::free;
  }

  bool an_accepted_surface_is_owned_until_released() {
    using namespace qsv::lifecycle;
    input_surface_state_t slot {};
    const auto generation = reserve_slot(slot);
    const bool reserved = slot.state == input_surface_state_e::reserved;
    on_input_accepted(slot, 7);
    const bool owned = slot.state == input_surface_state_e::owned_by_encoder && slot.frame_index == 7;
    on_surface_released(slot, generation);
    return reserved && owned && slot.state == input_surface_state_e::free && slot.frame_index == 0;
  }

  bool a_synchronous_release_during_submit_frees_the_slot_immediately() {
    using namespace qsv::lifecycle;
    // Some drivers invoke the release callback from inside the submit call,
    // before on_input_accepted runs. The slot must end up free, not owned.
    input_surface_state_t slot {};
    const auto generation = reserve_slot(slot);
    on_surface_released(slot, generation);
    const bool freed_early = slot.state == input_surface_state_e::free;
    const bool reusable = on_input_accepted(slot, 12);
    return freed_early && reusable && slot.state == input_surface_state_e::free &&
           slot.frame_index == 0;
  }

}  // namespace

#ifdef SUNSHINE_QSV_LIFECYCLE_STANDALONE

int main() {
  return more_data_never_resubmits_the_same_surface() &&
             device_faults_request_a_rebuild_and_never_a_retry() &&
             corrected_parameters_fail_closed() &&
             backpressure_retries_the_same_submission_until_accepted() &&
             exhausted_backpressure_stops_at_the_bound() &&
             a_cancelling_waiter_aborts_the_retry_loop() &&
             a_stale_release_cannot_recycle_the_next_occupant() &&
             an_accepted_surface_is_owned_until_released() &&
             a_synchronous_release_during_submit_frees_the_slot_immediately() ?
           0 :
           1;
}

#else

TEST(SunshineNativeQsvReview, MoreDataNeverResubmits) {
  EXPECT_TRUE(more_data_never_resubmits_the_same_surface());
}

TEST(SunshineNativeQsvReview, DeviceFaultsRequestRebuild) {
  EXPECT_TRUE(device_faults_request_a_rebuild_and_never_a_retry());
}

TEST(SunshineNativeQsvReview, CorrectedParametersFailClosed) {
  EXPECT_TRUE(corrected_parameters_fail_closed());
}

TEST(SunshineNativeQsvReview, BackpressureRetriesUntilAccepted) {
  EXPECT_TRUE(backpressure_retries_the_same_submission_until_accepted());
}

TEST(SunshineNativeQsvReview, ExhaustedBackpressureStopsAtBound) {
  EXPECT_TRUE(exhausted_backpressure_stops_at_the_bound());
}

TEST(SunshineNativeQsvReview, CancellingWaiterAbortsRetry) {
  EXPECT_TRUE(a_cancelling_waiter_aborts_the_retry_loop());
}

TEST(SunshineNativeQsvReview, StaleReleaseCannotRecycleNextOccupant) {
  EXPECT_TRUE(a_stale_release_cannot_recycle_the_next_occupant());
}

TEST(SunshineNativeQsvReview, AcceptedSurfaceOwnedUntilReleased) {
  EXPECT_TRUE(an_accepted_surface_is_owned_until_released());
}

TEST(SunshineNativeQsvReview, SynchronousReleaseFreesSlotImmediately) {
  EXPECT_TRUE(a_synchronous_release_during_submit_frees_the_slot_immediately());
}

#endif
