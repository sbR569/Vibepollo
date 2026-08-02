# Nativer Intel-QSV-Encoder — Meilenstein 1 (Encoder-Kern)

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Der FFmpeg-basierte `quicksync`-Pfad wird durch einen nativen oneVPL-Encoder ersetzt, der H.264/HEVC/AV1 in SDR und HDR, 4:2:0 und 4:4:4, Reference-Frame-Invalidation, Intra-Refresh, dynamische Bitrate und gehärtetes Lifecycle-Management liefert.

**Architecture:** `src/qsv/` spiegelt `src/amf/`. Die gesamte hardwarefreie Entscheidungslogik (Status-Klassifikation, Retry-Grenzen, Surface-Slots, Quarantäne, Parameter-Mapping) liegt in `qsv_lifecycle.h` und ist über einen standalone kompilierbaren Test verifizierbar. `qsv_d3d11.cpp` enthält ausschließlich die oneVPL-Aufrufe. Angebunden wird über vier kleine Eingriffe in `video.h`, `platform/common.h`, `display_vram.cpp` und `video.cpp`.

**Tech Stack:** C++23, MinGW GCC unter MSYS2 UCRT64, oneVPL 2.16 (`<vpl/*.h>`), D3D11, CMake + Ninja.

## Global Constraints

- Plattform: ausschließlich Windows. Aller neuer Code steht in `#ifdef _WIN32`-Bereichen bzw. in Windows-Quelllisten.
- C++-Standard: C++23 (`CMakeLists.txt:11`).
- `BUILD_TESTS` ist per `FORCE` auf `OFF` (`cmake/prep/options.cmake`). Der GoogleTest-Baum wird **nicht** gebaut. Der einzige C++-Test, der in CI läuft, ist der standalone kompilierte Review-Test. Jede C++-Logik, die getestet werden soll, muss darum in `qsv_lifecycle.h` liegen.
- oneVPL-Header liegen unter `<vpl/...>`; `vpl` ist bereits verlinkt (`cmake/dependencies/ffmpeg.cmake:10`). Keine neue Dependency nötig.
- `qsv_lifecycle.h` darf **nur** `<vpl/mfxdefs.h>` aus dem oneVPL-SDK einbinden (enthält `mfxStatus`, praktisch abhängigkeitsfrei). Keine weiteren SDK-Header, sonst ist der Standalone-Test nicht mehr kompilierbar.
- Read-back-Contract: jeder angeforderte Parameter wird nach `Query` und nach `Init` gegengeprüft. Abweichung ⇒ Fehler, niemals stilles Weiterstreamen.
- Fail-closed: eine explizite `quicksync`-Wahl fällt nie automatisch auf `quicksync_legacy` zurück.
- Encoder-Flags des nativen Pfads: `PARALLEL_ENCODING | REF_FRAMES_INVALIDATION | YUV444_SUPPORT | ASYNC_TEARDOWN`.
- Formatierung: **niemals `python scripts/update_clang_format.py` ausführen.** Das Skript formatiert den gesamten Baum unter `src/`, `tests/` und `tools/` und schreibt dabei tausende Zeilen fremden Codes um (gemessen: `src/amf/amf_d3d11.cpp` 1371 Zeilen, `src/amf/amf_lifecycle.h` 351). Stattdessen ausschließlich die selbst angelegten oder geänderten Dateien formatieren:
  `PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i <deine-dateien>`
  Verwendet wird clang-format 22.1.4 aus `mingw-w64-ucrt-x86_64-clang-tools-extra`. Es lässt die bestehenden QSV-Dateien unverändert, ist für diese also kanonisch.
- Commits: Conventional Commits mit Scope `qsv`.
- Lokalisierung: nur `en.json` von Hand pflegen, übrige Locales kommen über CrowdIn.
- Referenz-Spec: `docs/superpowers/specs/2026-08-02-intel-qsv-native-encoder-design.md`.

---

## File Structure

**Neu:**

| Datei | Verantwortung |
|---|---|
| `src/qsv/qsv_lifecycle.h` | Gesamte hardwarefreie Logik: Status-Klassifikation, Retry-Grenzen, Surface-Slot-Zustände, Quarantäne-Gate, Parameter-Mapping. Header-only, standalone testbar. |
| `src/qsv/qsv_config.h` | `qsv_config`-Struct und `qsv_hdr_metadata` |
| `src/qsv/qsv_encoded_frame.h` | `qsv_encoded_frame`, `qsv_encode_result` |
| `src/qsv/qsv_encoder.h` | abstraktes Interface `qsv::qsv_encoder` |
| `src/qsv/qsv_d3d11.h` | Deklaration `qsv::qsv_d3d11` |
| `src/qsv/qsv_d3d11.cpp` | oneVPL-Session, Surface-Pool, Encode-Loop, RFI/HDR/Bitrate |
| `tests/unit/platform/windows/test_native_qsv_review.cpp` | Standalone-Test der Lifecycle-Logik |

**Geändert:**

| Datei | Änderung |
|---|---|
| `src/video.h:150` | `encoder_platform_formats_qsv` ergänzen |
| `src/platform/common.h:469, :568` | `qsv_encode_device_t`, `make_qsv_encode_device()` |
| `src/platform/windows/display_vram.cpp:3183` | `display_vram_t::make_qsv_encode_device()` + `d3d_qsv_encode_device_t` |
| `src/video.cpp:1184, :1596, :3795, :3968, :5006` | Session-Typ, Encoder-Registrierung, Dispatch |
| `src/config.h:88-92`, `src/config.cpp:392-437, :855, :1766, :2633` | neue Keys, `preset`-Mapping |
| `cmake/compile_definitions/windows.cmake:255` | Quelldateien |
| `.github/workflows/ci-windows.yml:463` | Standalone-Test-Schritt |
| `src_assets/.../configs/configSelectOptions.ts:287` | neue Select-Optionen |
| `src_assets/.../configs/tabs/encoders/IntelQuickSyncEncoder.vue` | neue Felder |
| `src_assets/.../public/assets/locale/en.json` | neue Strings |
| `tests/frontend/config-field-schema.test.ts` | Abdeckung neuer Felder |
| `docs/configuration.md` | Dokumentation |

---

## Task 1: Lifecycle — Status-Klassifikation und gebundener Retry

**Files:**
- Create: `src/qsv/qsv_lifecycle.h`
- Create: `tests/unit/platform/windows/test_native_qsv_review.cpp`

**Interfaces:**
- Consumes: nichts
- Produces:
  - `enum class qsv::lifecycle::submit_disposition_e { accepted, input_consumed, retry, rebuild, quarantine, fail_closed }`
  - `constexpr submit_disposition_e classify_submit_status(mfxStatus) noexcept`
  - `template <class Submit, class Wait, class Classify> auto submit_with_bounded_retry(Submit, Wait, Classify, int max_attempts) -> decltype(Submit())`

- [ ] **Step 1: Write the failing test**

Datei `tests/unit/platform/windows/test_native_qsv_review.cpp`:

```cpp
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
      [&]() { return responses.at(submit_count++); },
      [&]() {
        ++wait_count;
        return false;
      },
      [](mfxStatus value) { return classify_submit_status(value) == submit_disposition_e::retry; },
      20);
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
      []() { return false; },
      [](mfxStatus value) { return classify_submit_status(value) == submit_disposition_e::retry; },
      5);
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
      []() { return true; },  // cancelled
      [](mfxStatus value) { return classify_submit_status(value) == submit_disposition_e::retry; },
      20);
    return result == MFX_WRN_DEVICE_BUSY && submit_count == 1;
  }

}  // namespace

#ifdef SUNSHINE_QSV_LIFECYCLE_STANDALONE

int main() {
  return more_data_never_resubmits_the_same_surface() &&
             device_faults_request_a_rebuild_and_never_a_retry() &&
             corrected_parameters_fail_closed() &&
             backpressure_retries_the_same_submission_until_accepted() &&
             exhausted_backpressure_stops_at_the_bound() &&
             a_cancelling_waiter_aborts_the_retry_loop() ?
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

#endif
```

- [ ] **Step 2: Run test to verify it fails**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
```

Erwartet: Compile-Fehler, `src/qsv/qsv_lifecycle.h: No such file or directory`.

- [ ] **Step 3: Write minimal implementation**

Datei `src/qsv/qsv_lifecycle.h`:

```cpp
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
    accepted,        ///< Input accepted, output may follow.
    input_consumed,  ///< Input consumed, output deferred. Never resubmit the surface.
    retry,           ///< Driver busy. Retry the same submission within the bound.
    rebuild,         ///< Device fault. Rebuild the session.
    quarantine,      ///< Unrecoverable. Quarantine native QSV for the host lifetime.
    fail_closed      ///< Requested configuration was not honoured. Fail the session.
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
```

- [ ] **Step 4: Run test to verify it passes**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
./build/native-qsv-lifecycle-test.exe; echo "exit=$?"
```

Erwartet: kompiliert, `exit=0`.

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/qsv/qsv_lifecycle.h tests/unit/platform/windows/test_native_qsv_review.cpp
git commit -m "feat(qsv): add status classification and bounded submit retry"
```

---

## Task 2: Lifecycle — Surface-Slots mit Generationsmarkierung

**Files:**
- Modify: `src/qsv/qsv_lifecycle.h`
- Modify: `tests/unit/platform/windows/test_native_qsv_review.cpp`

**Interfaces:**
- Consumes: nichts aus Task 1
- Produces:
  - `enum class input_surface_state_e { free, reserved, owned_by_encoder }`
  - `struct input_surface_state_t { input_surface_state_e state; std::uint64_t frame_index; std::uint64_t generation; }`
  - `bool on_input_accepted(input_surface_state_t &, std::uint64_t frame_index) noexcept`
  - `bool on_surface_released(input_surface_state_t &, std::uint64_t generation) noexcept`
  - `std::uint64_t reserve_slot(input_surface_state_t &) noexcept`

Hintergrund: `mfxFrameSurface1::Data::Locked` fällt asynchron. Ein verspäteter Release darf nicht den nächsten Belegier eines Slots freigeben — deshalb trägt jede Reservierung eine Generation, und ein Release mit veralteter Generation wird verworfen.

- [ ] **Step 1: Write the failing test**

In `test_native_qsv_review.cpp` vor `}  // namespace` einfügen:

```cpp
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
```

Und in `main()` sowie im `TEST()`-Block ergänzen:

```cpp
             a_stale_release_cannot_recycle_the_next_occupant() &&
             an_accepted_surface_is_owned_until_released() &&
             a_synchronous_release_during_submit_frees_the_slot_immediately() &&
```

```cpp
TEST(SunshineNativeQsvReview, StaleReleaseCannotRecycleNextOccupant) {
  EXPECT_TRUE(a_stale_release_cannot_recycle_the_next_occupant());
}

TEST(SunshineNativeQsvReview, AcceptedSurfaceOwnedUntilReleased) {
  EXPECT_TRUE(an_accepted_surface_is_owned_until_released());
}

TEST(SunshineNativeQsvReview, SynchronousReleaseFreesSlotImmediately) {
  EXPECT_TRUE(a_synchronous_release_during_submit_frees_the_slot_immediately());
}
```

- [ ] **Step 2: Run test to verify it fails**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
```

Erwartet: FAIL, `'reserve_slot' was not declared in this scope`.

- [ ] **Step 3: Write minimal implementation**

In `qsv_lifecycle.h` ergänzen, `#include <cstdint>` oben hinzufügen:

```cpp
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
```

- [ ] **Step 4: Run test to verify it passes**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
./build/native-qsv-lifecycle-test.exe; echo "exit=$?"
```

Erwartet: `exit=0`.

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/qsv/qsv_lifecycle.h tests/unit/platform/windows/test_native_qsv_review.cpp
git commit -m "feat(qsv): generation-tag input surface slots against stale releases"
```

---

## Task 3: Lifecycle — Quarantäne-Gate und Rebuild-Begrenzung

**Files:**
- Modify: `src/qsv/qsv_lifecycle.h`
- Modify: `tests/unit/platform/windows/test_native_qsv_review.cpp`

**Interfaces:**
- Consumes: `submit_disposition_e` aus Task 1
- Produces:
  - `class native_runtime_gate_t` mit `bool try_begin_initialization() noexcept`, `void end_initialization() noexcept`, `void quarantine() noexcept`, `bool is_quarantined() const noexcept`
  - `struct rebuild_budget_t { int attempts; }` mit `bool consume() noexcept`, `void reset() noexcept`
  - `inline constexpr int maximum_rebuild_attempts = 3;`

- [ ] **Step 1: Write the failing test**

```cpp
  bool quarantine_is_permanent_for_the_host_lifetime() {
    using namespace qsv::lifecycle;
    native_runtime_gate_t gate;
    const bool first = gate.try_begin_initialization();
    gate.end_initialization();
    gate.quarantine();
    // Once quarantined the gate never admits another initialization, no matter
    // how many sessions come and go.
    return first && gate.is_quarantined() && !gate.try_begin_initialization() &&
           !gate.try_begin_initialization();
  }

  bool rebuilds_are_bounded_and_reset_on_success() {
    using namespace qsv::lifecycle;
    rebuild_budget_t budget;
    int consumed = 0;
    while (budget.consume()) {
      ++consumed;
    }
    const bool exhausted = consumed == maximum_rebuild_attempts;
    budget.reset();
    return exhausted && maximum_rebuild_attempts == 3 && budget.consume();
  }

  bool a_quarantining_status_never_reaches_the_rebuild_budget() {
    using namespace qsv::lifecycle;
    // Rebuild and quarantine are distinct outcomes. An unrecoverable status must
    // not silently burn a rebuild attempt and then look recoverable.
    return classify_submit_status(MFX_ERR_UNDEFINED_BEHAVIOR) != submit_disposition_e::rebuild &&
           classify_submit_status(MFX_ERR_GPU_HANG) != submit_disposition_e::quarantine;
  }
```

In `main()` und im `TEST()`-Block analog zu Task 2 ergänzen:

```cpp
             quarantine_is_permanent_for_the_host_lifetime() &&
             rebuilds_are_bounded_and_reset_on_success() &&
             a_quarantining_status_never_reaches_the_rebuild_budget() &&
```

```cpp
TEST(SunshineNativeQsvReview, QuarantineIsPermanent) {
  EXPECT_TRUE(quarantine_is_permanent_for_the_host_lifetime());
}

TEST(SunshineNativeQsvReview, RebuildsAreBounded) {
  EXPECT_TRUE(rebuilds_are_bounded_and_reset_on_success());
}

TEST(SunshineNativeQsvReview, QuarantineStatusBypassesRebuildBudget) {
  EXPECT_TRUE(a_quarantining_status_never_reaches_the_rebuild_budget());
}
```

- [ ] **Step 2: Run test to verify it fails**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
```

Erwartet: FAIL, `'native_runtime_gate_t' was not declared in this scope`.

- [ ] **Step 3: Write minimal implementation**

In `qsv_lifecycle.h` ergänzen, `#include <atomic>` oben hinzufügen:

```cpp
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
```

- [ ] **Step 4: Run test to verify it passes**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
./build/native-qsv-lifecycle-test.exe; echo "exit=$?"
```

Erwartet: `exit=0`.

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/qsv/qsv_lifecycle.h tests/unit/platform/windows/test_native_qsv_review.cpp
git commit -m "feat(qsv): bound session rebuilds and make quarantine permanent"
```

---

## Task 4: Lifecycle — Parameter-Mapping und Encoder-Auswahlregel

**Files:**
- Modify: `src/qsv/qsv_lifecycle.h`
- Modify: `tests/unit/platform/windows/test_native_qsv_review.cpp`

**Interfaces:**
- Consumes: nichts
- Produces:
  - `constexpr int target_usage_from_preset(int preset) noexcept`
  - `struct encoder_selection_policy_t { bool allow_native; bool allow_legacy_fallback; }`
  - `constexpr encoder_selection_policy_t encoder_selection_policy(bool user_selected_native) noexcept`
  - `struct intra_refresh_plan_t { bool enabled; int cycle_size; int qp_delta; }`
  - `constexpr intra_refresh_plan_t resolve_intra_refresh(bool client_requested, int max_ltr_frames) noexcept`
  - `inline constexpr int intra_refresh_period_frames = 300;`

Zwei Verträge aus der AMD-Vorlage gelten unverändert: automatisches Probing wählt nie den Legacy-Encoder, und nutzergesteuertes LTR schließt Intra-Refresh aus.

- [ ] **Step 1: Write the failing test**

```cpp
  bool native_selection_never_routes_to_legacy() {
    using namespace qsv::lifecycle;
    // Probing must not make a native failure look like a success by quietly
    // selecting the FFmpeg path behind the user.
    const auto probing = encoder_selection_policy(false);
    const auto explicit_native = encoder_selection_policy(true);
    return !probing.allow_legacy_fallback && !explicit_native.allow_legacy_fallback &&
           explicit_native.allow_native;
  }

  bool preset_maps_onto_the_target_usage_range() {
    using namespace qsv::lifecycle;
    // config.cpp already stores 1..7, which is exactly the oneVPL TargetUsage
    // range (1 = quality, 7 = speed). Out-of-range input clamps rather than
    // producing an invalid parameter the driver would reject.
    return target_usage_from_preset(1) == 1 && target_usage_from_preset(4) == 4 &&
           target_usage_from_preset(7) == 7 && target_usage_from_preset(0) == 4 &&
           target_usage_from_preset(99) == 7;
  }

  bool user_controlled_ltr_disables_intra_refresh() {
    using namespace qsv::lifecycle;
    const auto without_ltr = resolve_intra_refresh(true, 0);
    const auto with_ltr = resolve_intra_refresh(true, 2);
    const auto not_requested = resolve_intra_refresh(false, 0);
    return without_ltr.enabled && without_ltr.cycle_size == intra_refresh_period_frames - 1 &&
           !with_ltr.enabled && !not_requested.enabled;
  }
```

In `main()` und `TEST()`-Block ergänzen:

```cpp
             native_selection_never_routes_to_legacy() &&
             preset_maps_onto_the_target_usage_range() &&
             user_controlled_ltr_disables_intra_refresh() &&
```

```cpp
TEST(SunshineNativeQsvReview, NativeSelectionNeverRoutesToLegacy) {
  EXPECT_TRUE(native_selection_never_routes_to_legacy());
}

TEST(SunshineNativeQsvReview, PresetMapsOntoTargetUsage) {
  EXPECT_TRUE(preset_maps_onto_the_target_usage_range());
}

TEST(SunshineNativeQsvReview, UserLtrDisablesIntraRefresh) {
  EXPECT_TRUE(user_controlled_ltr_disables_intra_refresh());
}
```

- [ ] **Step 2: Run test to verify it fails**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
```

Erwartet: FAIL, `'encoder_selection_policy' was not declared in this scope`.

- [ ] **Step 3: Write minimal implementation**

In `qsv_lifecycle.h` ergänzen:

```cpp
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
```

- [ ] **Step 4: Run test to verify it passes**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
./build/native-qsv-lifecycle-test.exe; echo "exit=$?"
```

Erwartet: `exit=0`.

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/qsv/qsv_lifecycle.h tests/unit/platform/windows/test_native_qsv_review.cpp
git commit -m "feat(qsv): add preset mapping, selection policy and intra-refresh interlock"
```

---

## Task 5: CI-Schritt für den Standalone-Test

**Files:**
- Modify: `.github/workflows/ci-windows.yml:463`

**Interfaces:**
- Consumes: `tests/unit/platform/windows/test_native_qsv_review.cpp` aus Tasks 1-4
- Produces: nichts für spätere Tasks

Der Test läuft erst dann bei jedem Push, wenn CI ihn baut. Das geschieht bewusst jetzt und nicht am Ende, damit alle folgenden Tasks bereits durch CI abgesichert sind.

- [ ] **Step 1: Add the CI step**

Direkt nach dem Schritt `Test native AMF lifecycle behavior` (`.github/workflows/ci-windows.yml:463-475`) einfügen:

```yaml
      - name: Test native QSV lifecycle behavior
        shell: msys2 {0}
        run: |
          set -euo pipefail
          c++ \
            -std=gnu++23 \
            -O2 \
            -pthread \
            -DSUNSHINE_QSV_LIFECYCLE_STANDALONE \
            -I. \
            tests/unit/platform/windows/test_native_qsv_review.cpp \
            -o build/native-qsv-lifecycle-test.exe
          ./build/native-qsv-lifecycle-test.exe
```

- [ ] **Step 2: Verify the command locally**

```bash
mkdir -p build
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
./build/native-qsv-lifecycle-test.exe; echo "exit=$?"
```

Erwartet: `exit=0`. Das ist exakt der Befehl, den CI ausführt.

- [ ] **Step 3: Commit**

```bash
git add .github/workflows/ci-windows.yml
git commit -m "ci(qsv): run the native QSV lifecycle test on Windows builds"
```

---

## Task 6: Encoder-Datentypen und Interface

**Files:**
- Create: `src/qsv/qsv_config.h`
- Create: `src/qsv/qsv_encoded_frame.h`
- Create: `src/qsv/qsv_encoder.h`

**Interfaces:**
- Consumes: nichts
- Produces:
  - `struct qsv::qsv_hdr_metadata` mit `displayPrimaries[3].{x,y}`, `whitePoint.{x,y}`, `maxDisplayLuminance`, `minDisplayLuminance`, `maxContentLightLevel`, `maxFrameAverageLightLevel` (alle `uint16_t`)
  - `struct qsv::qsv_config` (Felder siehe unten)
  - `struct qsv::qsv_encoded_frame { std::vector<uint8_t> data; uint64_t frame_index; bool idr; bool after_ref_frame_invalidation; bool fatal; }`
  - `struct qsv::qsv_encode_result { std::vector<qsv_encoded_frame> frames; std::optional<std::chrono::steady_clock::time_point> input_accepted_at; bool input_accepted; bool fatal; }`
  - `class qsv::qsv_encoder` (rein virtuelles Interface)

Diese Task enthält keine Logik und damit keinen eigenen Test — sie wird durch die Kompilierung in Task 7 verifiziert und deshalb zusammen mit dieser gegengeprüft. Sie ist trotzdem ein eigener Commit, weil die Typen von mehreren späteren Tasks konsumiert werden.

- [ ] **Step 1: Create `src/qsv/qsv_encoded_frame.h`**

```cpp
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
```

- [ ] **Step 2: Create `src/qsv/qsv_config.h`**

```cpp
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

    uint16_t maxDisplayLuminance;        // Nits
    uint16_t minDisplayLuminance;        // 1/10000th of a nit
    uint16_t maxContentLightLevel;       // Nits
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

    // QVBR quality 1..51, only meaningful with MFX_RATECONTROL_QVBR.
    std::optional<int> qvbr_quality;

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
```

- [ ] **Step 3: Create `src/qsv/qsv_encoder.h`**

```cpp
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
```

- [ ] **Step 4: Verify the headers compile standalone**

```bash
c++ -std=gnu++23 -fsyntax-only -I. src/qsv/qsv_config.h
c++ -std=gnu++23 -fsyntax-only -I. src/qsv/qsv_encoded_frame.h
```

Erwartet: keine Ausgabe. `qsv_encoder.h` wird hier **nicht** einzeln geprüft — es zieht `src/video.h` und damit FFmpeg-Header nach, die erst im CMake-Kontext auflösbar sind. Es wird in Task 7 mitkompiliert.

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/qsv/qsv_config.h src/qsv/qsv_encoded_frame.h src/qsv/qsv_encoder.h
git commit -m "feat(qsv): add native encoder config, frame types and interface"
```

---

## Task 7: oneVPL-Session mit Read-back-Contract

**Files:**
- Create: `src/qsv/qsv_d3d11.h`
- Create: `src/qsv/qsv_d3d11.cpp`
- Modify: `cmake/compile_definitions/windows.cmake:255`

**Interfaces:**
- Consumes: `qsv_encoder`, `qsv_config`, `qsv_encode_result` (Task 6); `lifecycle::classify_submit_status`, `native_runtime_gate_t`, `target_usage_from_preset`, `resolve_intra_refresh` (Tasks 1-4)
- Produces:
  - `class qsv::qsv_d3d11 : public qsv_encoder`
  - `std::unique_ptr<qsv_d3d11> qsv::create_qsv_d3d11(ID3D11Device *)`

Diese Task baut die Session auf und wieder ab, ohne zu encodieren. Sie ist abgeschlossen, wenn `create_encoder` eine Session mit verifizierten Parametern erzeugt und `destroy_encoder` sie geordnet abbaut.

Aufrufreihenfolge, verbindlich:

1. `MFXLoad()` → `mfxLoader`
2. `MFXCreateConfig(loader)` + `MFXSetConfigFilterProperty` für `mfxImplDescription.Impl` = `MFX_IMPL_TYPE_HARDWARE` und `mfxImplDescription.mfxEncoderDescription.encoder.CodecID` = gewünschter Codec
3. `MFXCreateSession(loader, 0, &session)`
4. `MFXVideoCORE_SetHandle(session, MFX_HANDLE_D3D11_DEVICE, device)`
5. `mfxVideoParam` füllen, `IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY`
6. `MFXVideoENCODE_Query(session, &requested, &corrected)` → **Vergleich**; Abweichung ⇒ Fehler
7. `MFXVideoENCODE_Init(session, &requested)`
8. `MFXVideoENCODE_GetVideoParam(session, &actual)` → **zweiter Vergleich** gegen dieselbe Erwartung
9. Teardown: `MFXVideoENCODE_Close`, `MFXClose`, `MFXUnload`

- [ ] **Step 1: Write `src/qsv/qsv_d3d11.h`**

```cpp
/**
 * @file src/qsv/qsv_d3d11.h
 * @brief Declarations for the native QSV D3D11 encoder.
 */
#pragma once

#include "qsv_encoder.h"
#include "qsv_lifecycle.h"

#include <array>
#include <condition_variable>
#include <d3d11.h>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <wrl/client.h>

#include <vpl/mfxdispatcher.h>
#include <vpl/mfxstructures.h>
#include <vpl/mfxvideo.h>

namespace qsv {

  /**
   * @brief Native QSV encoder using D3D11 surfaces as zero-copy input.
   */
  class qsv_d3d11: public qsv_encoder {
  public:
    explicit qsv_d3d11(ID3D11Device *d3d_device);
    ~qsv_d3d11();

    bool create_encoder(
      const qsv_config &config,
      const video::config_t &client_config,
      const video::sunshine_colorspace_t &colorspace,
      platf::pix_fmt_e buffer_format
    ) override;

    void destroy_encoder() override;

    qsv_encode_result encode_frame(uint64_t frame_index, bool force_idr) override;
    qsv_encode_result drain_output(std::chrono::milliseconds timeout) override;
    bool has_output_due() override;
    bool has_completed_output() override;
    bool begin_drain() override;
    bool invalidate_ref_frames(uint64_t first_frame, uint64_t last_frame) override;
    bool set_bitrate(int bitrate_kbps) override;
    bool set_hdr_metadata(const std::optional<qsv_hdr_metadata> &metadata) override;
    void *get_input_texture() override;

    ID3D11Texture2D *acquire_input_texture_for_render();
    void cancel_input_texture_for_render();

  private:
    bool init_vpl_session(uint32_t codec_id);
    bool build_video_param(
      const qsv_config &config,
      const video::config_t &client_config,
      const video::sunshine_colorspace_t &colorspace,
      platf::pix_fmt_e buffer_format
    );
    /// Compares every field this encoder explicitly requested. Any difference is
    /// an error: the session must stream the requested configuration or none.
    bool verify_requested_parameters(const mfxVideoParam &returned, const char *stage);
    bool ensure_input_surface_count(std::size_t count);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> create_input_surface_texture();
    void output_pump(std::stop_token stop_token) noexcept;

    ID3D11Device *device = nullptr;
    mfxLoader loader = nullptr;
    mfxSession session = nullptr;

    mfxVideoParam requested_param {};
    mfxExtCodingOption coding_option {};
    mfxExtCodingOption2 coding_option2 {};
    mfxExtCodingOption3 coding_option3 {};
    mfxExtVideoSignalInfo signal_info {};
    std::vector<mfxExtBuffer *> ext_buffers;

    static constexpr std::size_t INPUT_SURFACE_RING_SIZE = 16;
    struct input_surface_slot_t: lifecycle::input_surface_state_t {
      Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
      mfxFrameSurface1 surface {};
      mfxHDLPair handle_pair {};
    };
    std::array<input_surface_slot_t, INPUT_SURFACE_RING_SIZE> input_surface_ring;
    std::size_t active_input_surface_count = 4;
    std::size_t next_input_surface_slot = 0;
    std::optional<std::size_t> prepared_input_surface_slot;
    D3D11_TEXTURE2D_DESC input_surface_desc {};

    video::config_t current_config {};
    int video_format = 0;  // 0=H264, 1=HEVC, 2=AV1
    int encode_width = 0;
    int encode_height = 0;

    lifecycle::rebuild_budget_t rebuild_budget {};

    std::mutex state_mutex;
    std::condition_variable state_cv;
    std::jthread output_thread;
    std::deque<qsv_encoded_frame> completed_outputs;
    uint64_t last_submitted_frame_index = 0;
    uint64_t last_completed_frame_index = 0;
    bool output_fatal = false;
    bool drain_requested = false;
    bool drain_complete = false;

    std::string last_error_string;
  };

  /**
   * @brief Create a native QSV D3D11 encoder.
   * @return Encoder, or nullptr when the runtime is quarantined or unavailable.
   */
  std::unique_ptr<qsv_d3d11> create_qsv_d3d11(ID3D11Device *d3d_device);

  /**
   * @brief The process-wide gate guarding native QSV initialization.
   */
  lifecycle::native_runtime_gate_t &runtime_gate();

}  // namespace qsv
```

- [ ] **Step 2: Implement session setup and teardown in `src/qsv/qsv_d3d11.cpp`**

Umzusetzen sind `qsv_d3d11::qsv_d3d11`, `~qsv_d3d11`, `init_vpl_session`, `build_video_param`, `verify_requested_parameters`, `create_encoder`, `destroy_encoder` und `create_qsv_d3d11` plus `runtime_gate`. Die restlichen Methoden erhalten in dieser Task Rümpfe, die `{}` bzw. `false` liefern; sie werden in Task 8 und 9 ausgefüllt.

Verbindliche Punkte:

- `init_vpl_session` folgt exakt der oben festgelegten Reihenfolge 1-4.
- `build_video_param` setzt `IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY`, `mfx.TargetUsage` aus `config.target_usage`, `mfx.CodecId` aus `video_format`, `AsyncDepth` aus `config.async_depth`, `mfx.LowPower` aus `config.low_power`, `coding_option3.ScenarioInfo = MFX_SCENARIO_REMOTE_GAMING` wenn `config.remote_gaming_scenario`, und den Intra-Refresh-Plan aus `lifecycle::resolve_intra_refresh(config.intra_refresh_requested, config.max_ltr_frames)` nach `coding_option2.IntRefType`/`IntRefCycleSize`/`IntRefQPDelta`.
- `create_encoder` ruft `Query`, vergleicht über `verify_requested_parameters(corrected, "query")`, ruft `Init`, ruft `GetVideoParam` und vergleicht erneut über `verify_requested_parameters(actual, "init")`. Beide Vergleiche verwenden dieselbe Funktion — ein Parameter, der erst nach `Init` driftet, muss genauso auffallen wie einer, den `Query` korrigiert.
- Schlägt eine Verifikation fehl, wird `last_error_string` mit Feldname, angefordertem und zurückgegebenem Wert gefüllt und `false` geliefert. Kein Fallback auf korrigierte Werte.
- `create_qsv_d3d11` prüft `runtime_gate().try_begin_initialization()` und liefert bei Quarantäne `nullptr`.
- `destroy_encoder` ruft in dieser Reihenfolge: Output-Thread stoppen und joinen, `MFXVideoENCODE_Close`, `MFXClose`, `MFXUnload`, danach Surface-Ring freigeben.

- [ ] **Step 3: Add the sources to CMake**

In `cmake/compile_definitions/windows.cmake` nach Zeile 255 (`.../src/amf/amf_d3d11.cpp`) einfügen:

```cmake
        # Native Intel QSV encoder (D3D11). oneVPL headers come from the MSYS2
        # onevpl package and the vpl import library is already linked through
        # FFMPEG_PLATFORM_LIBRARIES, so no extra dependency is required.
        "${CMAKE_SOURCE_DIR}/src/qsv/qsv_config.h"
        "${CMAKE_SOURCE_DIR}/src/qsv/qsv_encoded_frame.h"
        "${CMAKE_SOURCE_DIR}/src/qsv/qsv_encoder.h"
        "${CMAKE_SOURCE_DIR}/src/qsv/qsv_lifecycle.h"
        "${CMAKE_SOURCE_DIR}/src/qsv/qsv_d3d11.h"
        "${CMAKE_SOURCE_DIR}/src/qsv/qsv_d3d11.cpp"
```

- [ ] **Step 4: Build and verify it compiles**

```bash
cmake -B build -G Ninja -S . -DBUILD_WERROR=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --target sunshine -j
```

Erwartet: erfolgreicher Build. `-DBUILD_WERROR=ON` entspricht CI; ungenutzte Parameter in den Rümpfen müssen daher mit `(void)` markiert werden.

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/qsv/qsv_d3d11.h src/qsv/qsv_d3d11.cpp cmake/compile_definitions/windows.cmake
git commit -m "feat(qsv): create verified oneVPL sessions with D3D11 handles"
```

---

## Task 8: Surface-Pool und Encode-Loop

**Files:**
- Modify: `src/qsv/qsv_d3d11.cpp`

**Interfaces:**
- Consumes: `lifecycle::reserve_slot`, `on_input_accepted`, `on_surface_released`, `submit_with_bounded_retry`, `classify_submit_status`
- Produces: funktionsfähige `encode_frame`, `drain_output`, `has_output_due`, `has_completed_output`, `begin_drain`, `acquire_input_texture_for_render`, `cancel_input_texture_for_render`

Verbindliche Punkte:

- Jeder Slot hält eine `ID3D11Texture2D` und ein `mfxHDLPair`, dessen `first` auf die Textur zeigt. Kein Kopieren.
- `acquire_input_texture_for_render` reserviert den nächsten freien Slot über `lifecycle::reserve_slot` und merkt sich die Generation.
- `encode_frame` reicht die vorbereitete Surface über `MFXVideoENCODE_EncodeFrameAsync` ein, eingebettet in `lifecycle::submit_with_bounded_retry`. Die `should_retry`-Lambda prüft `classify_submit_status(status) == submit_disposition_e::retry`.
- Auf `submit_disposition_e::input_consumed` wird die Surface **nicht** erneut eingereicht; der Slot bleibt bis zum Release im Besitz des Encoders.
- Nach akzeptierter Einreichung wird `lifecycle::on_input_accepted` gerufen; liefert es `true`, hat der Treiber synchron freigegeben und der Slot ist sofort wiederverwendbar.
- Der Output-Thread ruft `MFXVideoCORE_SyncOperation` mit endlichem Timeout und legt fertige Frames in `completed_outputs`. Bitstream-Extraktion läuft außerhalb von `state_mutex`.
- Auf `submit_disposition_e::rebuild` wird `rebuild_budget.consume()` geprüft; ist das Budget erschöpft, wird `output_fatal` gesetzt und das Ergebnis mit `fatal = true` geliefert.
- Auf `submit_disposition_e::quarantine` wird zusätzlich `runtime_gate().quarantine()` gerufen.

- [ ] **Step 1: Pin the rebuild contract the encode loop must honour**

Dieser Test prüft **nicht** den Encode-Loop selbst — er kann es nicht, weil der Loop oneVPL-Aufrufe und damit Intel-Hardware braucht. Er fixiert die Regel aus den Tasks 1 und 3, an die sich der Loop in Step 3 halten muss: nach erschöpftem Budget wird nicht weiter neu aufgebaut, sondern `fatal` gemeldet. Die Absicherung des Loops selbst ist die Hardware-Matrix in Task 14.

In `test_native_qsv_review.cpp` ergänzen:

```cpp
  bool an_exhausted_rebuild_budget_becomes_fatal_rather_than_looping() {
    using namespace qsv::lifecycle;
    rebuild_budget_t budget;
    int rebuilds = 0;
    // Simulate repeated device faults on the encode loop.
    for (int frame = 0; frame < 10; ++frame) {
      if (classify_submit_status(MFX_ERR_GPU_HANG) != submit_disposition_e::rebuild) {
        return false;
      }
      if (budget.consume()) {
        ++rebuilds;
        continue;
      }
      // Budget exhausted: the loop must stop rebuilding and report fatal.
      return rebuilds == maximum_rebuild_attempts && frame == maximum_rebuild_attempts;
    }
    return false;
  }
```

In `main()` und `TEST()`-Block ergänzen:

```cpp
             an_exhausted_rebuild_budget_becomes_fatal_rather_than_looping() &&
```

```cpp
TEST(SunshineNativeQsvReview, ExhaustedRebuildBudgetBecomesFatal) {
  EXPECT_TRUE(an_exhausted_rebuild_budget_becomes_fatal_rather_than_looping());
}
```

- [ ] **Step 2: Run the standalone test to verify it passes**

```bash
c++ -std=gnu++23 -O2 -pthread -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp -o build/native-qsv-lifecycle-test.exe
./build/native-qsv-lifecycle-test.exe; echo "exit=$?"
```

Erwartet: `exit=0`. Der Test prüft den Vertrag, den die Implementierung in Step 3 einhalten muss.

- [ ] **Step 3: Implement the surface pool and encode loop**

Umsetzung der oben aufgeführten verbindlichen Punkte in `qsv_d3d11.cpp`.

- [ ] **Step 4: Build**

```bash
cmake --build build --target sunshine -j
```

Erwartet: erfolgreicher Build ohne Warnungen.

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/qsv/qsv_d3d11.cpp tests/unit/platform/windows/test_native_qsv_review.cpp
git commit -m "feat(qsv): add zero-copy surface pool and asynchronous encode loop"
```

---

## Task 9: RFI, HDR-Metadaten und dynamische Bitrate

**Files:**
- Modify: `src/qsv/qsv_d3d11.cpp`
- Modify: `src/qsv/qsv_d3d11.h`

**Interfaces:**
- Consumes: `qsv_hdr_metadata` (Task 6), Encode-Loop (Task 8)
- Produces: funktionsfähige `invalidate_ref_frames`, `set_hdr_metadata`, `set_bitrate`

Verbindliche Punkte:

- **RFI:** `mfxExtAVCRefListCtrl` wird pro Frame an `mfxEncodeCtrl` gehängt. Zu verwerfende Frames stehen in `RejectedRefList`, die Anker in `LongTermRefList`. Für HEVC und AV1 wird derselbe Typ über `mfxExtHEVCRefListCtrl` bzw. `mfxExtRefListCtrl` verwendet — es ist laut `mfxstructures.h:4302-4306` ein `typedef` auf denselben Struct.
- **RFI-Verifikation:** `mfxExtEncodedFrameInfo` wird an den `mfxBitstream` gehängt und die tatsächlich verwendete Referenz gegen die Erwartung geprüft. Weicht sie ab, liefert `invalidate_ref_frames` `false`, damit der Aufrufer einen IDR erzwingt.
- **LTR-Slots:** identisch zur AMD-Lösung. Slot 0 bleibt als IDR-Basislinie reserviert und wird bei jedem IDR gesetzt, niemals durch periodische Marken überschrieben. Slots 1..N-1 bilden ein gleitendes Fenster. `MAX_LTR_SLOTS = 4`, `LTR_MARK_INTERVAL = 4`.
- **HDR:** `mfxExtMasteringDisplayColourVolume` und `mfxExtContentLightLevelInfo` werden bei `set_hdr_metadata` mit `InsertPayloadToggle = MFX_PAYLOAD_IDR` gesetzt; `nullopt` setzt `MFX_PAYLOAD_OFF`.
- **Bitrate:** `set_bitrate` aktualisiert `requested_param.mfx.TargetKbps` und ruft `MFXVideoENCODE_Reset` mit angehängtem `mfxExtEncoderResetOption`, `StartNewSequence = MFX_CODINGOPTION_OFF`. Danach erneut `GetVideoParam` und `verify_requested_parameters(actual, "reset")` — der Read-back-Contract gilt auch nach Reset.

**Verifikation dieser Task:** kein Standalone-Test. RFI, HDR-Metadaten und Bitratenwechsel sind ohne oneVPL-Session und Intel-Hardware nicht prüfbar; ein Test, der die LTR-Slot-Rotation in lokaler Arithmetik nachbaut, würde nur sich selbst prüfen. Abgesichert wird diese Task über den Build und die Zeilen „RFI unter Paketverlust", „Bitratenänderung im Betrieb" und „HEVC HDR 10-bit" der Hardware-Matrix in Task 14.

- [ ] **Step 1: Implement RFI, HDR metadata and dynamic bitrate**

Umsetzung der verbindlichen Punkte. `MAX_LTR_SLOTS`, `LTR_MARK_INTERVAL`, `ltr_slots_valid`, `ltr_slot_frame_index`, `current_ltr_slot`, `rfi_enabled` und `rfi_pending` werden als Member in `qsv_d3d11.h` ergänzt.

- [ ] **Step 2: Build**

```bash
cmake --build build --target sunshine -j
```

- [ ] **Step 3: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/qsv/qsv_d3d11.h src/qsv/qsv_d3d11.cpp
git commit -m "feat(qsv): add reference-frame invalidation, HDR metadata and dynamic bitrate"
```

---

## Task 10: Plattform-Anbindung

**Files:**
- Modify: `src/platform/common.h:469`, `:568`
- Modify: `src/platform/windows/display_vram.cpp:3183`
- Modify: `src/platform/windows/display.h`

**Interfaces:**
- Consumes: `qsv::qsv_d3d11`, `qsv::create_qsv_d3d11` (Task 7)
- Produces:
  - `struct platf::qsv_encode_device_t: encode_device_t` mit `virtual bool init_encoder(const video::config_t &, const video::sunshine_colorspace_t &) = 0`, `virtual bool initialize_hardware_device()`, `virtual bool finish_encoder_initialization(...)`, `virtual std::shared_ptr<display_t> release_display_lease_for_initialization()`
  - `virtual std::unique_ptr<qsv_encode_device_t> platf::display_t::make_qsv_encode_device(pix_fmt_e)`
  - `class d3d_qsv_encode_device_t: public platf::qsv_encode_device_t` in `display_vram.cpp`

- [ ] **Step 1: Add the device interface to `src/platform/common.h`**

Direkt nach `amf_encode_device_t` (endet bei `:487`) einfügen — die Struktur ist bewusst identisch, weil beide nativen Backends derselben watchdog-gebundenen Initialisierung unterliegen:

```cpp
  struct qsv_encode_device_t: encode_device_t {
    // Native backends prepare only non-driver state on the capture thread.
    // D3D/oneVPL construction is invoked by the bounded initialization worker.
    virtual bool initialize_hardware_device() {
      return true;
    }

    virtual bool init_encoder(const video::config_t &client_config, const video::sunshine_colorspace_t &colorspace) = 0;

    virtual bool finish_encoder_initialization(const video::config_t &client_config, const video::sunshine_colorspace_t &colorspace) {
      (void) client_config;
      (void) colorspace;
      return true;
    }

    // Native QSV initialization is watchdog-bounded. A timed-out worker must not
    // retain the capture display generation forever.
    virtual std::shared_ptr<display_t> release_display_lease_for_initialization() {
      return {};
    }
  };
```

Und nach `make_amf_encode_device` (`:568-570`):

```cpp
    virtual std::unique_ptr<qsv_encode_device_t> make_qsv_encode_device(pix_fmt_e pix_fmt) {
      (void) pix_fmt;
      return nullptr;
    }
```

- [ ] **Step 2: Declare the device in `src/platform/windows/display.h`**

`make_qsv_encode_device` als Override in `display_vram_t` deklarieren, direkt neben der vorhandenen `make_amf_encode_device`-Deklaration:

```cpp
    std::unique_ptr<qsv_encode_device_t> make_qsv_encode_device(pix_fmt_e pix_fmt) override;
```

- [ ] **Step 3: Implement `d3d_qsv_encode_device_t` and the factory**

In `display_vram.cpp` neben `d3d_amf_encode_device_t` eine `d3d_qsv_encode_device_t` ergänzen, die `qsv::create_qsv_d3d11` besitzt, und die Factory direkt nach `make_amf_encode_device` (`:3183-3191`) einfügen:

```cpp
  std::unique_ptr<qsv_encode_device_t> display_vram_t::make_qsv_encode_device(pix_fmt_e pix_fmt) {
    auto device = std::make_unique<d3d_qsv_encode_device_t>();
    // This path must remain free of driver calls. The video-layer watchdog owns
    // D3D11CreateDevice and every subsequent oneVPL initialization call.
    if (!device->prepare_device(shared_from_this(), adapter.get(), pix_fmt)) {
      return nullptr;
    }
    return device;
  }
```

- [ ] **Step 4: Build**

```bash
cmake --build build --target sunshine -j
```

Erwartet: erfolgreicher Build.

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/platform/common.h src/platform/windows/display.h src/platform/windows/display_vram.cpp
git commit -m "feat(qsv): wire the native encoder into the D3D11 display backend"
```

---

## Task 11: Encoder-Registrierung in video.cpp

**Files:**
- Modify: `src/video.h:150`
- Modify: `src/video.cpp:1184`, `:1596`, `:3795`, `:3968`, `:5006`

**Interfaces:**
- Consumes: `platf::qsv_encode_device_t`, `make_qsv_encode_device` (Task 10)
- Produces:
  - `struct video::encoder_platform_formats_qsv: encoder_platform_formats_t`
  - `video::encoder_t quicksync` (nativ) und `video::encoder_t quicksync_legacy` (avcodec)
  - `std::unique_ptr<qsv_encode_session_t> make_qsv_encode_session(...)`

- [ ] **Step 1: Add `encoder_platform_formats_qsv` to `src/video.h`**

Nach `encoder_platform_formats_amf` (`:150-164`) einfügen:

```cpp
  struct encoder_platform_formats_qsv: encoder_platform_formats_t {
    encoder_platform_formats_qsv(
      const platf::mem_type_e &dev_type,
      const platf::pix_fmt_e &pix_fmt_8bit,
      const platf::pix_fmt_e &pix_fmt_10bit,
      const platf::pix_fmt_e &pix_fmt_yuv444_8bit,
      const platf::pix_fmt_e &pix_fmt_yuv444_10bit
    ) {
      encoder_platform_formats_t::dev_type = dev_type;
      encoder_platform_formats_t::pix_fmt_8bit = pix_fmt_8bit;
      encoder_platform_formats_t::pix_fmt_10bit = pix_fmt_10bit;
      encoder_platform_formats_t::pix_fmt_yuv444_8bit = pix_fmt_yuv444_8bit;
      encoder_platform_formats_t::pix_fmt_yuv444_10bit = pix_fmt_yuv444_10bit;
    }
  };
```

- [ ] **Step 2: Rename the existing encoder to `quicksync_legacy`**

In `src/video.cpp:1596` den bestehenden Block umbenennen. Nur diese zwei Zeilen ändern sich, der gesamte Optionsblock bleibt unverändert:

```cpp
  // Legacy FFmpeg-based QSV encoder. This is an explicit rollback target only;
  // native feature, initialization, and runtime failures never select it.
  encoder_t quicksync_legacy {
    "quicksync_legacy"sv,
```

- [ ] **Step 3: Add the native encoder**

Direkt davor einfügen:

```cpp
  // Native Intel QSV encoder (src/qsv/qsv_d3d11.cpp). Bypasses the FFmpeg QSV
  // wrapper for direct oneVPL access: D3D11 zero-copy input, reference-frame
  // invalidation, intra refresh and HDR metadata. Selecting quicksync is a strict
  // native contract: feature, initialization, or runtime failures are reported
  // instead of silently changing encoder implementations. quicksync_legacy
  // remains an explicit user-selected rollback below.
  encoder_t quicksync {
    "quicksync"sv,
    std::make_unique<encoder_platform_formats_qsv>(
      platf::mem_type_e::dxgi,
      platf::pix_fmt_e::nv12,
      platf::pix_fmt_e::p010,
      platf::pix_fmt_e::ayuv,
      platf::pix_fmt_e::y410
    ),
    {
      {},  // Common options (configured directly via oneVPL, not FFmpeg AVOptions)
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_qsv"s,
    },
    {
      {},
      {},
      {},
      {},
      {},
      {},
      "hevc_qsv"s,
    },
    {
      {},
      {},
      {},
      {},
      {},
      {},
      "h264_qsv"s,
    },
    PARALLEL_ENCODING | REF_FRAMES_INVALIDATION | YUV444_SUPPORT | ASYNC_TEARDOWN  // flags
  };
```

Hinweis zu den 4:4:4-Formaten: die konkreten `platf::pix_fmt_e`-Werte sind gegen die Enum-Definition in `src/platform/common.h` zu prüfen und gegebenenfalls anzupassen. Der native AMF-Encoder setzt hier `unknown`, weil er 4:4:4 nicht unterstützt; für QSV müssen es die tatsächlichen 4:4:4-Formate sein, sonst greift `YUV444_SUPPORT` ins Leere.

- [ ] **Step 4: Register both encoders and add the session dispatch**

In der Encoder-Liste (`src/video.cpp:2222`) `quicksync` und `quicksync_legacy` eintragen, wobei die Reihenfolge dem AMD-Muster folgt: der native Encoder steht vor dem Legacy-Encoder, und der Legacy-Encoder wird beim automatischen Probing übersprungen.

`qsv_encode_session_t` analog `amf_encode_session_t` (`:1184`) anlegen, `make_qsv_encode_session` analog `make_amf_encode_session` (`:3795`), den Dispatch bei `:3968` um einen `dynamic_cast<platf::qsv_encode_device_t *>`-Zweig ergänzen und bei `:5006` um einen `encoder_platform_formats_qsv`-Zweig, der `disp.make_qsv_encode_device(pix_fmt)` ruft.

- [ ] **Step 5: Build and verify the encoder list**

```bash
cmake --build build --target sunshine -j
./build/sunshine.exe --help 2>&1 | head -5
```

Erwartet: Build erfolgreich. Ein vollständiger Funktionstest erfolgt in Task 14.

- [ ] **Step 6: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/video.h src/video.cpp
git commit -m "feat(qsv): register the native encoder and demote the avcodec path to legacy"
```

---

## Task 12: Konfigurationsschlüssel

**Files:**
- Modify: `src/config.h:88-92`
- Modify: `src/config.cpp:392-437`, `:855`, `:1766`, `:2633`

**Interfaces:**
- Consumes: nichts
- Produces: `config::video.qsv` erweitert um `qsv_rate_control`, `qsv_qvbr_quality`, `qsv_lookahead_depth`, `qsv_ltr_frames`, `qsv_async_depth`, `qsv_max_frame_size_mode`, `qsv_win_brc` (alle `std::optional<int>` außer `qsv_ltr_frames`, das `int` ist)

- [ ] **Step 1: Extend the config struct**

`src/config.h:88-92` ersetzen:

```cpp
    struct {
      std::optional<int> qsv_preset;
      std::optional<int> qsv_cavlc;
      bool qsv_slow_hevc;
      // Native QSV encoder (quicksync) tuning knobs.
      std::optional<int> qsv_rate_control;
      std::optional<int> qsv_qvbr_quality;   // 1-51, only with QVBR
      std::optional<int> qsv_lookahead_depth;  // 0 = disabled
      int qsv_ltr_frames;                    // Long-term references for RFI (0 = off)
      std::optional<int> qsv_async_depth;
      std::optional<int> qsv_max_frame_size_mode;
      std::optional<int> qsv_win_brc;        // Sliding-window kbps cap (0 = off)
    } qsv;
```

- [ ] **Step 2: Fix the preset mismatch and add parsers**

In `src/config.cpp` die `preset_from_view`-Funktion (`:409-422`) so erweitern, dass sie zusätzlich `slowest` als Synonym für `veryslow` akzeptiert. Grund: `configSelectOptions.ts:295` bietet `slowest` an, der Parser kennt bisher nur `veryslow`, und der Wert fällt darum still auf `nullopt`.

```cpp
    ::std::optional<int> preset_from_view(const ::std::string_view &preset) {
#define _CONVERT_(x) \
  if (preset == #x##sv) \
  return x
      _CONVERT_(veryslow);
      _CONVERT_(slower);
      _CONVERT_(slow);
      _CONVERT_(medium);
      _CONVERT_(fast);
      _CONVERT_(faster);
      _CONVERT_(veryfast);
#undef _CONVERT_
      // The web UI has always offered "slowest" for this field while the parser
      // only accepted "veryslow", so the value silently fell back to unset.
      if (preset == "slowest"sv) {
        return veryslow;
      }
      return std::nullopt;
    }
```

Zusätzlich einen `rate_control_from_view` ergänzen, der `cbr`, `vbr`, `qvbr`, `icq`, `vcm` und `cqp` auf die `MFX_RATECONTROL_*`-Zahlenwerte 1, 2, 14, 9, 10 und 3 abbildet. Die Werte werden hier als Konstanten geführt, damit `config.cpp` keine oneVPL-Header einbinden muss.

- [ ] **Step 3: Register defaults and parsing**

Bei `:855` die Defaults ergänzen (`qsv_ltr_frames` auf `0`, alle `optional` auf `std::nullopt`), bei `:1766` die Parser über `int_f` bzw. `int_between_f` eintragen, und bei `:2633` alle neuen Schlüssel in die Liste der bekannten Keys aufnehmen.

- [ ] **Step 4: Build**

```bash
cmake --build build --target sunshine -j
```

- [ ] **Step 5: Commit**

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i src/qsv/*.h src/qsv/*.cpp tests/unit/platform/windows/test_native_qsv_review.cpp 2>/dev/null || true
git add src/config.h src/config.cpp
git commit -m "feat(qsv): add native encoder settings and fix the slowest preset alias"
```

---

## Task 13: Web-UI, Lokalisierung und Frontend-Test

**Files:**
- Modify: `src_assets/common/assets/web/configs/configSelectOptions.ts:287`
- Modify: `src_assets/common/assets/web/configs/tabs/encoders/IntelQuickSyncEncoder.vue`
- Modify: `src_assets/common/assets/web/public/assets/locale/en.json`
- Modify: `tests/frontend/config-field-schema.test.ts`

**Interfaces:**
- Consumes: die Config-Schlüssel aus Task 12
- Produces: nichts für spätere Tasks

- [ ] **Step 1: Write the failing frontend test**

In `tests/frontend/config-field-schema.test.ts` ergänzen:

```ts
  it('exposes the native QSV encoder settings', () => {
    const keys = [
      'qsv_rate_control',
      'qsv_qvbr_quality',
      'qsv_lookahead_depth',
      'qsv_ltr_frames',
      'qsv_async_depth',
      'qsv_max_frame_size_mode',
      'qsv_win_brc',
    ];
    for (const key of keys) {
      const field = getConfigFieldDefinition(key, {} as never);
      expect(field, `missing schema for ${key}`).toBeDefined();
    }
  });

  it('offers every qsv_preset option the parser accepts', () => {
    const options = getConfigSelectOptions('qsv_preset', {} as never) ?? [];
    const values = options.map((option) => option.value);
    // config.cpp accepts veryslow..veryfast; "slowest" is kept as an alias.
    expect(values).toContain('veryfast');
    expect(values).toContain('medium');
    expect(values).toContain('slowest');
  });
```

Der genaue Aufrufname (`getConfigFieldDefinition`, `getConfigSelectOptions`) ist an die im Testfile bereits verwendeten Importe anzupassen.

- [ ] **Step 2: Run the test to verify it fails**

```bash
cd src_assets/common/assets/web
npx vitest run ../../../../tests/frontend/config-field-schema.test.ts
```

Erwartet: FAIL, `missing schema for qsv_rate_control`.

- [ ] **Step 3: Add the select options, the UI fields and the strings**

In `configSelectOptions.ts` einen `case 'qsv_rate_control'` mit den Optionen CBR, VBR, QVBR, ICQ, VCM, CQP ergänzen sowie `case 'qsv_max_frame_size_mode'` mit aus/automatisch/fest. In `IntelQuickSyncEncoder.vue` je einen `ConfigFieldRenderer` pro neuem Schlüssel ergänzen, dem Muster der vorhandenen drei Felder folgend. In `en.json` für jeden Schlüssel `config.<key>` und `config.<key>_desc` sowie die Optionslabels ergänzen.

- [ ] **Step 4: Run the tests and the localization audit**

```bash
cd src_assets/common/assets/web
npx vitest run ../../../../tests/frontend/config-field-schema.test.ts
npm run l10n:audit
npm run lint
```

Erwartet: alle drei grün.

- [ ] **Step 5: Commit**

```bash
git add src_assets/common/assets/web tests/frontend/config-field-schema.test.ts
git commit -m "feat(qsv): expose native encoder settings in the web UI"
```

---

## Task 14: Dokumentation und Hardware-Verifikation

**Files:**
- Modify: `docs/configuration.md`

**Interfaces:**
- Consumes: alles Vorherige
- Produces: nichts

- [ ] **Step 1: Document the settings**

In `docs/configuration.md` im Intel-Abschnitt die neuen Schlüssel dokumentieren und `quicksync_legacy` als expliziten Rollback beschreiben — analog dazu, wie `amdvce_legacy` dort bereits geführt wird.

- [ ] **Step 2: Verify on Arc/Xe2 hardware**

Die folgende Matrix ist auf der Arc- bzw. Xe2-Karte durchzugehen. Jede Zeile wird über einen echten Stream mit einem Moonlight-Client geprüft.

| Fall | Erwartung |
|---|---|
| H.264 SDR 4:2:0 | Stream läuft, keine Artefakte |
| HEVC SDR 4:2:0 | Stream läuft |
| HEVC HDR 10-bit | HDR-Metadaten kommen beim Client an |
| AV1 SDR | Stream läuft |
| AV1 HDR | Stream läuft |
| H.264 4:4:4 | Stream läuft |
| HEVC 4:4:4 | Stream läuft |
| RFI unter Paketverlust | Bild erholt sich ohne vollen IDR |
| Bitratenänderung im Betrieb | neue Bitrate greift ohne Streamabbruch |
| `quicksync_legacy` explizit gewählt | avcodec-Pfad läuft |
| Automatisches Probing | wählt nie `quicksync_legacy` |
| TDR erzwungen | Session wird neu aufgebaut, max. drei Versuche, danach fail-closed |

- [ ] **Step 3: Commit**

```bash
git add docs/configuration.md
git commit -m "docs(qsv): document the native encoder settings and legacy rollback"
```

---

## Self-Review

**Spec-Abdeckung.** Jede Anforderung aus Meilenstein 1 der Spec ist einer Task zugeordnet: Lifecycle (1-4), CI (5), Typen (6), Session mit Read-back (7), Surface-Pool und Encode-Loop (8), RFI/HDR/Bitrate (9), Plattform (10), Registrierung inklusive `quicksync_legacy` (11), Config (12), Web-UI (13), Doku und Hardware-Verifikation (14). Der `slowest`-Nebenbefund aus der Spec ist in Task 12 Step 2 und Task 13 Step 1 abgedeckt.

**Bekannte Schwächen dieses Plans, offen benannt:**

1. **Tasks 7 bis 9 enthalten keinen vollständigen Implementierungscode.** `qsv_d3d11.cpp` entspricht in der Vorlage 2.426 Zeilen; die vollständige Ausformulierung im Plan wäre die Implementierung selbst. Stattdessen sind Aufrufreihenfolge, Signaturen und die verbindlichen Verträge festgelegt. Das weicht bewusst von der Vorgabe „echter Code in jedem Step" ab — die Alternative wäre gewesen, Verhalten zu erfinden, das ich nicht gegen echte Hardware prüfen kann.
2. **Die 4:4:4-`pix_fmt_e`-Werte in Task 11 Step 3 sind ungeprüft.** Ich habe die Enum-Definition nicht gelesen; `ayuv`/`y410` sind eine begründete Annahme, die beim Umsetzen zu verifizieren ist. Der Schritt weist ausdrücklich darauf hin.
3. **Für C++-Config-Parsing gibt es keinen laufenden Test.** `BUILD_TESTS` ist per Repository-Policy aus. Task 12 wird darum nur durch den Build und die Hardware-Verifikation abgesichert, nicht durch einen automatisierten Test.
4. **Task 8 prüft nur den Vertrag, Task 9 hat gar keinen automatisierten Test.** Beides ist im jeweiligen Task ausdrücklich benannt. Ohne Intel-Hardware in CI ist mehr nicht erreichbar; die eigentliche Absicherung ist die Matrix in Task 14. Ein früherer Entwurf enthielt in Task 9 einen Test, der LTR-Slot-Rotation in lokaler Arithmetik nachbaute und damit nur sich selbst prüfte — er wurde vor Ausführungsbeginn entfernt.
