/**
 * @file src/qsv/qsv_d3d11.h
 * @brief Declarations for the native QSV D3D11 encoder.
 */
#pragma once

#include "qsv_encoder.h"
#include "qsv_lifecycle.h"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <d3d11.h>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <vpl/mfxdispatcher.h>
#include <vpl/mfxstructures.h>
#include <vpl/mfxvideo.h>
#include <wrl/client.h>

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

    /// Registers the external frame allocator. Without it the runtime cannot
    /// resolve mfxFrameData::MemId back to an ID3D11Texture2D.
    bool install_frame_allocator();
    bool allocate_input_surfaces();
    bool allocate_output_tasks(const mfxVideoParam &actual);

    /// Reacts to a submission or sync status that is not `accepted`.
    /// @return true when the encoder is unrecoverable for this session.
    bool handle_failed_status(mfxStatus status, const char *stage);

    std::optional<std::size_t> find_free_input_slot_locked() const;
    std::optional<std::size_t> claim_output_task_locked();
    bool input_slot_has_task_in_flight_locked(std::size_t slot_index) const;
    /// Frees every slot the runtime has stopped reading. The oneVPL contract is
    /// mfxFrameData::Locked, which drops asynchronously after the sync point.
    void reclaim_released_input_slots_locked();
    void collect_completed_outputs_locked(std::vector<qsv_encoded_frame> &frames);

    // --- external frame allocator ------------------------------------------
    // Defined in the translation unit; the vector of incomplete types is only
    // instantiated there, where the destructor lives.
    struct frame_allocation_t;

    static mfxStatus allocator_alloc(mfxHDL pthis, mfxFrameAllocRequest *request, mfxFrameAllocResponse *response);
    static mfxStatus allocator_lock(mfxHDL pthis, mfxMemId mid, mfxFrameData *data);
    static mfxStatus allocator_unlock(mfxHDL pthis, mfxMemId mid, mfxFrameData *data);
    static mfxStatus allocator_get_hdl(mfxHDL pthis, mfxMemId mid, mfxHDL *handle);
    static mfxStatus allocator_free(mfxHDL pthis, mfxFrameAllocResponse *response);

    ID3D11Device *device = nullptr;
    mfxLoader loader = nullptr;
    mfxSession session = nullptr;

    /// DXGI LUID of the adapter the session is pinned to, in the mfxU8[8] form
    /// mfxExtendedDeviceId::DeviceLUID uses. The dispatcher keeps a raw pointer
    /// to this while enumerating, so it must outlive `loader`, not the call
    /// that installs the filter.
    mfxU8 adapter_luid_bytes[8] {};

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

    /// One outstanding MFXVideoENCODE_EncodeFrameAsync operation together with
    /// the bitstream it writes into. The buffer must outlive the sync point, so
    /// the pool is sized once and never grown while a session runs.
    struct output_task_t {
      std::vector<mfxU8> buffer;
      mfxBitstream bitstream {};
      mfxSyncPoint sync_point = nullptr;
      uint64_t frame_index = 0;
      std::size_t slot_index = 0;
      uint64_t slot_generation = 0;
      bool claimed = false;
    };

    std::vector<output_task_t> output_tasks;
    /// Indices of claimed tasks with a valid sync point, in submission order.
    std::deque<std::size_t> in_flight_tasks;

    mfxFrameAllocator frame_allocator {};
    bool frame_allocator_installed = false;
    std::mutex allocation_mutex;
    std::vector<std::unique_ptr<frame_allocation_t>> internal_allocations;

    video::config_t current_config {};
    int video_format = 0;  // 0=H264, 1=HEVC, 2=AV1
    int encode_width = 0;
    int encode_height = 0;

    lifecycle::rebuild_budget_t rebuild_budget {};

    std::mutex state_mutex;
    std::condition_variable state_cv;
    std::jthread output_thread;
    std::deque<qsv_encoded_frame> completed_outputs;
    uint64_t accepted_input_count = 0;
    uint64_t completed_output_count = 0;
    uint64_t last_submitted_frame_index = 0;
    uint64_t last_completed_frame_index = 0;
    int consecutive_sync_timeouts = 0;
    int consecutive_empty_outputs = 0;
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
