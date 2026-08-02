/**
 * @file src/qsv/qsv_encoded_frame.h
 * @brief Encoded frame and submission result for the native QSV encoder.
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

namespace qsv {

  struct qsv_encoded_frame {
    std::vector<uint8_t> data;
    uint64_t frame_index = 0;
    bool idr = false;
    bool after_ref_frame_invalidation = false;
    bool fatal = false;  ///< Encoder is unrecoverable (device lost, repeated failures).
  };

  /**
   * @brief Result of one native QSV submission attempt.
   *
   * oneVPL is asynchronous, so output may belong to earlier submissions.
   * input_accepted is tracked separately because recovery state (IDR/RFI/LTR)
   * may only be committed once the current surface was actually accepted.
   */
  struct qsv_encode_result {
    std::vector<qsv_encoded_frame> frames;
    std::optional<std::chrono::steady_clock::time_point> input_accepted_at;
    bool input_accepted = false;
    bool fatal = false;
  };

}  // namespace qsv
