/**
 * @file src/qsv/qsv_d3d11.cpp
 * @brief Native QSV (oneVPL) encoder with D3D11 texture input.
 *
 * This translation unit owns the oneVPL session lifetime. Every parameter the
 * encoder explicitly requests is read back twice - once from
 * MFXVideoENCODE_Query and once from MFXVideoENCODE_GetVideoParam after Init -
 * and any deviation fails the session. A driver that silently "corrects" a
 * requested value would otherwise produce a stream that differs from what the
 * user configured, which is indistinguishable from a working encoder until it
 * is not.
 */

#include "qsv_d3d11.h"

#include "src/logging.h"
#include "src/utility.h"
#include "src/video_colorspace.h"

#include <algorithm>
#include <cstring>
#include <dxgi.h>
#include <string>
#include <vector>

namespace qsv {

  namespace {

    /**
     * @brief oneVPL property names used to constrain implementation selection.
     */
    constexpr const char *IMPL_PROPERTY_NAME = "mfxImplDescription.Impl";
    constexpr const char *ACCEL_MODE_PROPERTY_NAME = "mfxImplDescription.AccelerationMode";
    constexpr const char *CODEC_ID_PROPERTY_NAME = "mfxImplDescription.mfxEncoderDescription.encoder.CodecID";
    constexpr const char *DEVICE_LUID_PROPERTY_NAME = "mfxExtendedDeviceId.DeviceLUID";

    /**
     * @brief Whether a codec accepts the AVC-era mfxExtCodingOption buffer.
     *
     * mfxExtCodingOption is an AVC/MPEG-2 era buffer - CAVLC and PicTimingSEI
     * are defined by reference to ISO/IEC 14496-10 sub-clauses. An AV1 encoder
     * that rejects an unsupported attached buffer answers Query with
     * MFX_ERR_UNSUPPORTED, which would take the whole session down.
     */
    constexpr bool codec_uses_coding_option(int video_format) {
      return video_format != 2;  // Everything but AV1.
    }

    /**
     * @brief Whether a codec carries colour description in mfxExtVideoSignalInfo.
     *
     * The buffer is documented for H.264, MPEG-2 and VC-1; HEVC uses the same
     * VUI syntax and the Intel encoder accepts it. AV1 signals its colour
     * description through its own bitstream parameters, so the buffer is not
     * attached there.
     */
    constexpr bool codec_uses_video_signal_info(int video_format) {
      return video_format != 2;  // Everything but AV1.
    }

    /// TargetKbps, MaxKbps, BufferSizeInKB and WinBRCMaxAvgKbps are all mfxU16.
    constexpr int MFX_BRC_FIELD_MAX = 65535;

    /**
     * @brief Locate an attached extension buffer by its BufferId.
     * @return The buffer, or nullptr when the runtime did not return one.
     */
    template<class T>
    const T *find_ext_buffer(const mfxVideoParam &param, mfxU32 buffer_id) {
      if (!param.ExtParam) {
        return nullptr;
      }
      for (mfxU16 index = 0; index < param.NumExtParam; ++index) {
        const auto *buffer = param.ExtParam[index];
        if (buffer && buffer->BufferId == buffer_id) {
          return reinterpret_cast<const T *>(buffer);
        }
      }
      return nullptr;
    }

    /**
     * @brief A mfxVideoParam with its own extension buffers, used for read-back.
     *
     * oneVPL requires the extension buffer list attached to the Query output to
     * match the input list, so this mirrors exactly the buffers the encoder
     * attaches to its request.
     */
    struct readback_param_t {
      mfxVideoParam param {};
      mfxExtCodingOption coding_option {};
      mfxExtCodingOption2 coding_option2 {};
      mfxExtCodingOption3 coding_option3 {};
      mfxExtVideoSignalInfo signal_info {};
      std::vector<mfxExtBuffer *> buffers;

      /**
       * @param with_coding_option Mirror the request's mfxExtCodingOption.
       * @param with_signal_info Mirror the request's mfxExtVideoSignalInfo.
       */
      readback_param_t(bool with_coding_option, bool with_signal_info) {
        coding_option.Header.BufferId = MFX_EXTBUFF_CODING_OPTION;
        coding_option.Header.BufferSz = sizeof(coding_option);
        coding_option2.Header.BufferId = MFX_EXTBUFF_CODING_OPTION2;
        coding_option2.Header.BufferSz = sizeof(coding_option2);
        coding_option3.Header.BufferId = MFX_EXTBUFF_CODING_OPTION3;
        coding_option3.Header.BufferSz = sizeof(coding_option3);
        signal_info.Header.BufferId = MFX_EXTBUFF_VIDEO_SIGNAL_INFO;
        signal_info.Header.BufferSz = sizeof(signal_info);

        if (with_coding_option) {
          buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&coding_option));
        }
        buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&coding_option2));
        buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&coding_option3));
        if (with_signal_info) {
          buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&signal_info));
        }
        param.ExtParam = buffers.data();
        param.NumExtParam = static_cast<mfxU16>(buffers.size());
      }

      readback_param_t(const readback_param_t &) = delete;
      readback_param_t &operator=(const readback_param_t &) = delete;
    };

    /**
     * @brief Round up to the alignment oneVPL requires for encode surfaces.
     */
    constexpr mfxU16 align_up(int value, int alignment) {
      if (value <= 0) {
        return 0;
      }
      return static_cast<mfxU16>(((value + alignment - 1) / alignment) * alignment);
    }

    /**
     * @brief Map the Sunshine video format index onto a oneVPL codec FourCC.
     */
    constexpr mfxU32 codec_id_from_video_format(int video_format) {
      switch (video_format) {
        case 1:
          return MFX_CODEC_HEVC;
        case 2:
          return MFX_CODEC_AV1;
        default:
          return MFX_CODEC_AVC;
      }
    }

    /**
     * @brief Map a oneVPL FourCC onto the DXGI format of the backing texture.
     * @return DXGI_FORMAT_UNKNOWN when the format cannot live in a D3D11 texture.
     */
    constexpr DXGI_FORMAT dxgi_format_from_fourcc(mfxU32 fourcc) {
      switch (fourcc) {
        case MFX_FOURCC_NV12:
          return DXGI_FORMAT_NV12;
        case MFX_FOURCC_P010:
          return DXGI_FORMAT_P010;
        case MFX_FOURCC_AYUV:
          return DXGI_FORMAT_AYUV;
        case MFX_FOURCC_Y410:
          return DXGI_FORMAT_Y410;
        case MFX_FOURCC_RGB4:
          return DXGI_FORMAT_B8G8R8A8_UNORM;
        default:
          // MFX_FOURCC_P8 deliberately lands here: the runtime expects a linear
          // ID3D11Buffer for it, not a texture, and none of the features this
          // encoder enables asks for one.
          return DXGI_FORMAT_UNKNOWN;
      }
    }

    /// Attempts of one EncodeFrameAsync call while the driver reports backpressure.
    constexpr int MAX_SUBMIT_ATTEMPTS = 100;
    /// Null-surface submissions accepted before a drain is treated as stuck.
    constexpr int MAX_DRAIN_SUBMISSIONS = 64;
    /// Blocking budget of a single MFXVideoCORE_SyncOperation call.
    constexpr mfxU32 SYNC_OPERATION_TIMEOUT_MS = 100;
    /// Consecutive sync timeouts tolerated before the session is declared dead.
    constexpr int MAX_CONSECUTIVE_SYNC_TIMEOUTS = 10;
    /// Consecutive empty bitstreams tolerated before the session is declared dead.
    constexpr int MAX_CONSECUTIVE_EMPTY_OUTPUTS = 8;
    /// Floor for the bitstream buffer when the runtime reports an implausible size.
    constexpr std::size_t MINIMUM_BITSTREAM_BYTES = 2u * 1024u * 1024u;

    /**
     * @brief How long a submitter may wait for the pipeline to free capacity.
     *
     * One frame period: waiting longer trades a dropped frame for added latency
     * on every following frame, which is the worse deal for a game stream.
     */
    std::chrono::milliseconds driver_wait_budget(int framerate) {
      const int fps = framerate > 0 ? framerate : 60;
      return std::chrono::milliseconds(std::clamp(1000 / fps, 1, 33));
    }

    const char *codec_name_from_video_format(int video_format) {
      switch (video_format) {
        case 1:
          return "HEVC";
        case 2:
          return "AV1";
        default:
          return "H.264";
      }
    }

    /**
     * @brief Set one dispatcher filter property.
     */
    bool set_u32_property(mfxLoader loader, const char *name, mfxU32 value) {
      auto config = MFXCreateConfig(loader);
      if (!config) {
        BOOST_LOG(error) << "QSV: MFXCreateConfig failed for " << name;
        return false;
      }
      mfxVariant variant {};
      variant.Version.Version = MFX_VARIANT_VERSION;
      variant.Type = MFX_VARIANT_TYPE_U32;
      variant.Data.U32 = value;
      const auto status = MFXSetConfigFilterProperty(
        config,
        reinterpret_cast<const mfxU8 *>(name),
        variant
      );
      if (status != MFX_ERR_NONE) {
        BOOST_LOG(error) << "QSV: MFXSetConfigFilterProperty(" << name << ") failed, status "
                         << static_cast<int>(status);
        return false;
      }
      return true;
    }

    /**
     * @brief Read the DXGI adapter LUID behind a D3D11 device.
     * @return false when the adapter identity could not be determined.
     */
    bool adapter_luid_of(ID3D11Device *device, LUID &luid) {
      Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
      if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgi_device.GetAddressOf())))) {
        return false;
      }
      Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
      if (FAILED(dxgi_device->GetAdapter(adapter.GetAddressOf())) || !adapter) {
        return false;
      }
      DXGI_ADAPTER_DESC desc {};
      if (FAILED(adapter->GetDesc(&desc))) {
        return false;
      }
      luid = desc.AdapterLuid;
      return true;
    }

    /**
     * @brief Constrain implementation selection to one DXGI adapter.
     *
     * The dispatcher is otherwise free to hand back any hardware implementation
     * that can encode the codec. On a host with a discrete Arc next to an Intel
     * iGPU that is a different GPU than the one the D3D11 input surfaces live
     * on, which produces a session that cannot see its own input.
     */
    bool set_device_luid_property(mfxLoader loader, mfxU8 (&luid_bytes)[8]) {
      auto config = MFXCreateConfig(loader);
      if (!config) {
        BOOST_LOG(error) << "QSV: MFXCreateConfig failed for " << DEVICE_LUID_PROPERTY_NAME;
        return false;
      }
      // The dispatcher keeps a reference to this buffer until the session is
      // created, so the storage is owned by the caller.
      mfxVariant variant {};
      variant.Version.Version = MFX_VARIANT_VERSION;
      variant.Type = MFX_VARIANT_TYPE_PTR;
      variant.Data.Ptr = static_cast<mfxHDL>(luid_bytes);
      const auto status = MFXSetConfigFilterProperty(
        config,
        reinterpret_cast<const mfxU8 *>(DEVICE_LUID_PROPERTY_NAME),
        variant
      );
      if (status != MFX_ERR_NONE) {
        BOOST_LOG(error) << "QSV: MFXSetConfigFilterProperty(" << DEVICE_LUID_PROPERTY_NAME
                         << ") failed, status " << static_cast<int>(status);
        return false;
      }
      return true;
    }

  }  // namespace

  lifecycle::native_runtime_gate_t &runtime_gate() {
    static lifecycle::native_runtime_gate_t gate;
    return gate;
  }

  /**
   * @brief One response of the external frame allocator.
   *
   * The runtime hands memory IDs back verbatim, so every mid is the address of
   * the mfxHDLPair describing its texture. The vectors are sized once and never
   * grown, which keeps those addresses valid until Free.
   */
  struct qsv_d3d11::frame_allocation_t {
    std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> textures;
    std::vector<mfxHDLPair> handles;
    std::vector<mfxMemId> mids;
  };

  mfxStatus qsv_d3d11::allocator_alloc(
    mfxHDL pthis,
    mfxFrameAllocRequest *request,
    mfxFrameAllocResponse *response
  ) {
    auto *self = static_cast<qsv_d3d11 *>(pthis);
    if (!self || !self->device || !request || !response) {
      return MFX_ERR_NULL_PTR;
    }

    // This allocator exists so the runtime can allocate its own video memory -
    // reconstructed frames and the like - on the same adapter the input
    // surfaces live on. The encoder's input surfaces are application-owned and
    // never travel through here. Anything that is not a video memory request is
    // refused instead of being satisfied with the wrong memory type.
    constexpr mfxU16 video_memory_mask = MFX_MEMTYPE_VIDEO_MEMORY_DECODER_TARGET |
                                         MFX_MEMTYPE_VIDEO_MEMORY_PROCESSOR_TARGET |
                                         MFX_MEMTYPE_VIDEO_MEMORY_ENCODER_TARGET;
    if ((request->Type & video_memory_mask) == 0 || (request->Type & MFX_MEMTYPE_SYSTEM_MEMORY) != 0) {
      return MFX_ERR_UNSUPPORTED;
    }

    const auto format = dxgi_format_from_fourcc(request->Info.FourCC);
    if (format == DXGI_FORMAT_UNKNOWN) {
      BOOST_LOG(error) << "QSV: frame allocator asked for unsupported FourCC 0x"
                       << std::hex << request->Info.FourCC << std::dec;
      return MFX_ERR_UNSUPPORTED;
    }

    const mfxU16 count = request->NumFrameSuggested > 0 ? request->NumFrameSuggested :
                                                          request->NumFrameMin;
    if (count == 0) {
      return MFX_ERR_MEMORY_ALLOC;
    }

    auto allocation = std::make_unique<frame_allocation_t>();
    allocation->textures.reserve(count);
    allocation->handles.resize(count);
    allocation->mids.resize(count);

    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = request->Info.Width;
    desc.Height = request->Info.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    // Planar video formats are bound as decoder/encoder video surfaces; the
    // packed 4:4:4 and RGB formats are not valid video surfaces and have to be
    // bound as render targets instead.
    desc.BindFlags = (format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010) ?
                       D3D11_BIND_DECODER :
                       D3D11_BIND_RENDER_TARGET;

    for (mfxU16 index = 0; index < count; ++index) {
      Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
      const auto hr = self->device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf());
      if (FAILED(hr) || !texture) {
        BOOST_LOG(error) << "QSV: frame allocator failed to create a "
                         << desc.Width << 'x' << desc.Height << " texture, HRESULT 0x"
                         << util::hex(hr).to_string_view();
        return MFX_ERR_MEMORY_ALLOC;
      }
      allocation->handles[index].first = static_cast<mfxHDL>(texture.Get());
      allocation->handles[index].second = nullptr;  // Subresource 0 of a standalone texture.
      allocation->mids[index] = static_cast<mfxMemId>(&allocation->handles[index]);
      allocation->textures.emplace_back(std::move(texture));
    }

    *response = {};
    response->mids = allocation->mids.data();
    response->NumFrameActual = count;

    std::lock_guard lock(self->allocation_mutex);
    self->internal_allocations.emplace_back(std::move(allocation));
    return MFX_ERR_NONE;
  }

  mfxStatus qsv_d3d11::allocator_lock(mfxHDL, mfxMemId, mfxFrameData *) {
    // Video memory only: nothing here is ever mapped for CPU access.
    return MFX_ERR_UNSUPPORTED;
  }

  mfxStatus qsv_d3d11::allocator_unlock(mfxHDL, mfxMemId, mfxFrameData *) {
    return MFX_ERR_UNSUPPORTED;
  }

  mfxStatus qsv_d3d11::allocator_get_hdl(mfxHDL, mfxMemId mid, mfxHDL *handle) {
    if (!mid || !handle) {
      return MFX_ERR_INVALID_HANDLE;
    }
    // With MFX_HANDLE_D3D11_DEVICE the runtime passes an mfxHDLPair to fill in,
    // not a plain handle: first is the ID3D11Texture2D, second the subresource
    // index. Every mid this encoder hands out is itself an mfxHDLPair.
    const auto *stored = static_cast<const mfxHDLPair *>(mid);
    *static_cast<mfxHDLPair *>(static_cast<void *>(handle)) = *stored;
    return MFX_ERR_NONE;
  }

  mfxStatus qsv_d3d11::allocator_free(mfxHDL pthis, mfxFrameAllocResponse *response) {
    auto *self = static_cast<qsv_d3d11 *>(pthis);
    if (!self || !response) {
      return MFX_ERR_NULL_PTR;
    }
    std::lock_guard lock(self->allocation_mutex);
    for (auto entry = self->internal_allocations.begin(); entry != self->internal_allocations.end(); ++entry) {
      if ((*entry)->mids.data() == response->mids) {
        self->internal_allocations.erase(entry);
        *response = {};
        return MFX_ERR_NONE;
      }
    }
    // MFXClose frees every response it still holds; one this encoder never
    // handed out is a bug in the caller, not something to free blindly.
    return MFX_ERR_INVALID_HANDLE;
  }

  bool qsv_d3d11::install_frame_allocator() {
    if (!session) {
      return false;
    }
    if (frame_allocator_installed) {
      return true;
    }
    frame_allocator = {};
    frame_allocator.pthis = static_cast<mfxHDL>(this);
    frame_allocator.Alloc = &qsv_d3d11::allocator_alloc;
    frame_allocator.Lock = &qsv_d3d11::allocator_lock;
    frame_allocator.Unlock = &qsv_d3d11::allocator_unlock;
    frame_allocator.GetHDL = &qsv_d3d11::allocator_get_hdl;
    frame_allocator.Free = &qsv_d3d11::allocator_free;

    const auto status = MFXVideoCORE_SetFrameAllocator(session, &frame_allocator);
    if (status != MFX_ERR_NONE) {
      last_error_string = "MFXVideoCORE_SetFrameAllocator returned status " +
                          std::to_string(static_cast<int>(status));
      BOOST_LOG(error) << "QSV: MFXVideoCORE_SetFrameAllocator failed, status "
                       << static_cast<int>(status);
      return false;
    }
    frame_allocator_installed = true;
    return true;
  }

  qsv_d3d11::qsv_d3d11(ID3D11Device *d3d_device):
      device(d3d_device) {
  }

  qsv_d3d11::~qsv_d3d11() {
    destroy_encoder();
  }

  bool qsv_d3d11::init_vpl_session(uint32_t codec_id) {
    if (session) {
      return true;
    }
    if (!device) {
      last_error_string = "no D3D11 device";
      BOOST_LOG(error) << "QSV: cannot create a session without a D3D11 device";
      return false;
    }

    // The dispatcher must be pinned to the same GPU the input surfaces live on.
    // Determining that before MFXLoad keeps the failure attributable.
    LUID adapter_luid {};
    if (!adapter_luid_of(device, adapter_luid)) {
      last_error_string = "could not determine the DXGI adapter behind the D3D11 device";
      BOOST_LOG(error) << "QSV: could not determine the DXGI adapter of the encode device";
      return false;
    }
    // mfxExtendedDeviceId::DeviceLUID is an mfxU8[8] holding the DXGI LUID.
    // The member storage outlives `loader`, so any later re-enumeration on the
    // stored loader still reads live memory.
    static_assert(sizeof(adapter_luid) == sizeof(adapter_luid_bytes));
    std::memcpy(adapter_luid_bytes, &adapter_luid, sizeof(adapter_luid_bytes));

    // 1. Create the dispatcher loader.
    loader = MFXLoad();
    if (!loader) {
      last_error_string = "MFXLoad failed";
      BOOST_LOG(error) << "QSV: MFXLoad failed; the oneVPL runtime is unavailable";
      return false;
    }

    // 2. Constrain the implementation to hardware, D3D11 acceleration, the
    //    adapter our surfaces live on, and a runtime that actually advertises
    //    the codec we are about to request. Without the codec filter the
    //    dispatcher happily returns an implementation that fails at Init, which
    //    reads as a driver bug; without the LUID filter it may return an
    //    implementation on a different GPU entirely.
    if (!set_u32_property(loader, IMPL_PROPERTY_NAME, MFX_IMPL_TYPE_HARDWARE) || !set_u32_property(loader, ACCEL_MODE_PROPERTY_NAME, MFX_ACCEL_MODE_VIA_D3D11) || !set_u32_property(loader, CODEC_ID_PROPERTY_NAME, codec_id) || !set_device_luid_property(loader, adapter_luid_bytes)) {
      last_error_string = "dispatcher filter setup failed";
      MFXUnload(loader);
      loader = nullptr;
      return false;
    }

    // 3. Create the session from the first implementation matching the filters.
    auto status = MFXCreateSession(loader, 0, &session);
    if (status != MFX_ERR_NONE || !session) {
      last_error_string = "MFXCreateSession failed with status " + std::to_string(static_cast<int>(status));
      BOOST_LOG(error) << "QSV: MFXCreateSession failed, status " << static_cast<int>(status)
                       << " (no hardware implementation for the requested codec on adapter "
                       << std::hex << adapter_luid.HighPart << ':' << adapter_luid.LowPart << std::dec << ')';
      session = nullptr;
      MFXUnload(loader);
      loader = nullptr;
      return false;
    }

    // 4. Hand the session our D3D11 device so input surfaces are zero-copy.
    status = MFXVideoCORE_SetHandle(session, MFX_HANDLE_D3D11_DEVICE, static_cast<mfxHDL>(device));
    if (status != MFX_ERR_NONE) {
      last_error_string = "MFXVideoCORE_SetHandle failed with status " + std::to_string(static_cast<int>(status));
      BOOST_LOG(error) << "QSV: MFXVideoCORE_SetHandle(D3D11) failed, status " << static_cast<int>(status);
      MFXClose(session);
      session = nullptr;
      MFXUnload(loader);
      loader = nullptr;
      return false;
    }

    return true;
  }

  bool qsv_d3d11::build_video_param(
    const qsv_config &config,
    const video::config_t &client_config,
    const video::sunshine_colorspace_t &colorspace,
    platf::pix_fmt_e buffer_format
  ) {
    requested_param = {};
    coding_option = {};
    coding_option2 = {};
    coding_option3 = {};
    signal_info = {};
    ext_buffers.clear();

    const bool yuv444 = client_config.chromaSamplingType == 1;
    const bool ten_bit = colorspace.bit_depth == 10;

    // --- Frame format -------------------------------------------------------
    mfxU32 fourcc = 0;
    mfxU16 chroma_format = MFX_CHROMAFORMAT_YUV420;
    mfxU16 bit_depth = 8;
    mfxU16 shift = 0;
    switch (buffer_format) {
      case platf::pix_fmt_e::nv12:
        fourcc = MFX_FOURCC_NV12;
        break;
      case platf::pix_fmt_e::p010:
        fourcc = MFX_FOURCC_P010;
        bit_depth = 10;
        // D3D11 P010 stores the 10 significant bits in the MSBs of each 16-bit
        // sample, which oneVPL expresses as Shift = 1.
        shift = 1;
        break;
      case platf::pix_fmt_e::ayuv:
        fourcc = MFX_FOURCC_AYUV;
        chroma_format = MFX_CHROMAFORMAT_YUV444;
        break;
      case platf::pix_fmt_e::y410:
        fourcc = MFX_FOURCC_Y410;
        chroma_format = MFX_CHROMAFORMAT_YUV444;
        bit_depth = 10;
        break;
      default:
        last_error_string = "unsupported input pixel format";
        BOOST_LOG(error) << "QSV: unsupported input pixel format "
                         << platf::from_pix_fmt(buffer_format);
        return false;
    }
    if (yuv444 && chroma_format != MFX_CHROMAFORMAT_YUV444) {
      last_error_string = "4:4:4 requested but the input surface format is 4:2:0";
      BOOST_LOG(error) << "QSV: 4:4:4 encoding requested with a 4:2:0 input format";
      return false;
    }

    encode_width = client_config.width;
    encode_height = client_config.height;

    auto &frame_info = requested_param.mfx.FrameInfo;
    frame_info.FourCC = fourcc;
    frame_info.ChromaFormat = chroma_format;
    frame_info.BitDepthLuma = bit_depth;
    frame_info.BitDepthChroma = bit_depth;
    frame_info.Shift = shift;
    frame_info.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
    frame_info.Width = align_up(client_config.width, 16);
    frame_info.Height = align_up(client_config.height, 16);
    frame_info.CropX = 0;
    frame_info.CropY = 0;
    frame_info.CropW = static_cast<mfxU16>(client_config.width);
    frame_info.CropH = static_cast<mfxU16>(client_config.height);

    AVRational fps {client_config.framerate > 0 ? client_config.framerate : 60, 1};
    if (client_config.framerateX100 > 0) {
      fps = video::framerateX100_to_rational(client_config.framerateX100);
    }
    if (fps.num <= 0 || fps.den <= 0) {
      fps = {60, 1};
    }
    frame_info.FrameRateExtN = static_cast<mfxU32>(fps.num);
    frame_info.FrameRateExtD = static_cast<mfxU32>(fps.den);

    // --- Codec and profile --------------------------------------------------
    requested_param.mfx.CodecId = codec_id_from_video_format(video_format);
    switch (video_format) {
      case 1:
        requested_param.mfx.CodecProfile = yuv444  ? MFX_PROFILE_HEVC_REXT :
                                           ten_bit ? MFX_PROFILE_HEVC_MAIN10 :
                                                     MFX_PROFILE_HEVC_MAIN;
        break;
      case 2:
        requested_param.mfx.CodecProfile = yuv444 ? MFX_PROFILE_AV1_HIGH : MFX_PROFILE_AV1_MAIN;
        break;
      default:
        // oneVPL exposes no enumerator for H.264 High 4:4:4 Predictive, so the
        // profile is left to the runtime in that one case and the 4:4:4
        // requirement is carried by ChromaFormat/TargetChromaFormatPlus1, which
        // are verified.
        requested_param.mfx.CodecProfile = yuv444  ? static_cast<mfxU16>(0) :
                                           ten_bit ? static_cast<mfxU16>(MFX_PROFILE_AVC_HIGH10) :
                                                     static_cast<mfxU16>(MFX_PROFILE_AVC_HIGH);
        break;
    }

    // --- Session-level knobs ------------------------------------------------
    requested_param.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;
    // AsyncDepth 1 keeps the pipeline at one frame of latency, which is what a
    // game stream wants; a larger depth only helps throughput.
    requested_param.AsyncDepth = static_cast<mfxU16>(std::max(1, config.async_depth.value_or(1)));
    requested_param.mfx.TargetUsage = static_cast<mfxU16>(
      lifecycle::target_usage_from_preset(config.target_usage)
    );
    if (config.low_power) {
      requested_param.mfx.LowPower = *config.low_power ? MFX_CODINGOPTION_ON : MFX_CODINGOPTION_OFF;
    }
    // Infinite GOP: key frames are driven by the client through force_idr, not
    // by a period. GopRefDist = 1 disables B-frames, which are unusable at this
    // latency target.
    requested_param.mfx.GopPicSize = 0;
    requested_param.mfx.GopRefDist = 1;
    requested_param.mfx.IdrInterval = 0;
    if (client_config.slicesPerFrame > 0) {
      requested_param.mfx.NumSlice = static_cast<mfxU16>(client_config.slicesPerFrame);
    }
    if (client_config.numRefFrames > 0) {
      requested_param.mfx.NumRefFrame = static_cast<mfxU16>(client_config.numRefFrames);
    }
    if (config.max_ltr_frames > 0) {
      // Every long-term anchor occupies a reference slot, and one short-term
      // slot has to remain for ordinary prediction.
      const auto ltr_slots = static_cast<mfxU16>(std::min(config.max_ltr_frames, MAX_LTR_SLOTS));
      requested_param.mfx.NumRefFrame = std::max<mfxU16>(
        requested_param.mfx.NumRefFrame,
        static_cast<mfxU16>(ltr_slots + 1)
      );
    }

    // --- Rate control -------------------------------------------------------
    // Every field below is verified after Query and after Init, so a field the
    // runtime is entitled to ignore must not be requested in the first place:
    // it would come back zeroed and fail the session. The mode also decides
    // which fields exist at all, because mfxInfoMFX overlays TargetKbps, QPP
    // and ICQQuality in one union (mfxstructures.h:925-938).
    const auto rate_control = static_cast<mfxU16>(config.rate_control.value_or(MFX_RATECONTROL_VBR));
    requested_param.mfx.RateControlMethod = rate_control;

    const bool constant_qp = rate_control == MFX_RATECONTROL_CQP;
    const bool constant_quality = rate_control == MFX_RATECONTROL_ICQ ||
                                  rate_control == MFX_RATECONTROL_LA_ICQ;
    const bool lookahead_mode = rate_control == MFX_RATECONTROL_LA ||
                                rate_control == MFX_RATECONTROL_LA_ICQ ||
                                rate_control == MFX_RATECONTROL_LA_HRD;
    // "VBR based", per the MaxFrameSize and LowDelayBRC documentation
    // (mfxstructures.h:1583, :1938-1941).
    const bool vbr_based = rate_control == MFX_RATECONTROL_VBR ||
                           rate_control == MFX_RATECONTROL_QVBR ||
                           rate_control == MFX_RATECONTROL_VCM;
    // mfxstructures.h:1777-1780 lists exactly these for the sliding window.
    const bool supports_sliding_window = rate_control == MFX_RATECONTROL_CBR ||
                                         rate_control == MFX_RATECONTROL_VBR ||
                                         rate_control == MFX_RATECONTROL_QVBR ||
                                         rate_control == MFX_RATECONTROL_LA ||
                                         rate_control == MFX_RATECONTROL_LA_HRD;

    if (constant_qp) {
      if (config.constant_qp && *config.constant_qp > 0) {
        const auto qp = static_cast<mfxU16>(std::clamp(*config.constant_qp, 1, 51));
        requested_param.mfx.QPI = qp;
        requested_param.mfx.QPP = qp;
        requested_param.mfx.QPB = qp;
      }
    } else if (constant_quality) {
      // ICQQuality occupies the TargetKbps slot. Writing a bitrate here would
      // be read back as a quality factor far outside the 1..51 range.
      requested_param.mfx.ICQQuality = static_cast<mfxU16>(
        std::clamp(config.qvbr_quality.value_or(23), 1, 51)
      );
    } else {
      const int bitrate_kbps = std::max(1, client_config.bitrate);
      const int window_kbps = supports_sliding_window ? config.win_brc_max_avg_kbps.value_or(0) : 0;
      const int largest_kbps = std::max(bitrate_kbps, window_kbps);
      // TargetKbps/MaxKbps/WinBRCMaxAvgKbps are 16-bit; anything above 65535
      // kbps has to be expressed through BRCParamMultiplier.
      const int multiplier = (largest_kbps + MFX_BRC_FIELD_MAX - 1) / MFX_BRC_FIELD_MAX;
      if (multiplier > 1) {
        requested_param.mfx.BRCParamMultiplier = static_cast<mfxU16>(multiplier);
      }
      const int divisor = std::max(1, multiplier);
      const auto scale = [divisor](int kbps) {
        return static_cast<mfxU16>(std::clamp((kbps + divisor - 1) / divisor, 1, MFX_BRC_FIELD_MAX));
      };
      requested_param.mfx.TargetKbps = scale(bitrate_kbps);
      if (rate_control != MFX_RATECONTROL_LA) {
        // MaxKbps is ignored in plain lookahead mode (mfxstructures.h:1364).
        requested_param.mfx.MaxKbps = scale(bitrate_kbps);
      }
      if (window_kbps > 0) {
        coding_option3.WinBRCMaxAvgKbps = scale(window_kbps);
        // A one second window, expressed in frames.
        coding_option3.WinBRCSize = static_cast<mfxU16>(std::max(
          1,
          (fps.num + fps.den - 1) / std::max(1, fps.den)
        ));
      }
    }
    if (config.win_brc_max_avg_kbps.value_or(0) > 0 && !supports_sliding_window) {
      BOOST_LOG(warning) << "QSV: ignoring the sliding-window bitrate cap; rate control method "
                         << rate_control << " does not support it";
    }
    if (rate_control == MFX_RATECONTROL_QVBR && config.qvbr_quality) {
      coding_option3.QVBRQuality = static_cast<mfxU16>(std::clamp(*config.qvbr_quality, 1, 51));
    }

    const auto intra_refresh = lifecycle::resolve_intra_refresh(
      config.intra_refresh_requested,
      config.max_ltr_frames
    );

    // --- mfxExtCodingOption -------------------------------------------------
    coding_option.Header.BufferId = MFX_EXTBUFF_CODING_OPTION;
    coding_option.Header.BufferSz = sizeof(coding_option);
    if (video_format == 0 && config.cavlc) {
      coding_option.CAVLC = *config.cavlc ? MFX_CODINGOPTION_ON : MFX_CODINGOPTION_OFF;
    }
    if (intra_refresh.enabled) {
      // The recovery point SEI is emitted at the start of every intra refresh
      // cycle and carries nothing the Moonlight clients use. The flag is
      // documented as ignored when intra refresh is off, so requesting it there
      // would be a request the runtime is entitled not to honour.
      coding_option.RecoveryPointSEI = MFX_CODINGOPTION_OFF;
    }
    if (codec_uses_coding_option(video_format)) {
      // The picture timing SEI carries nothing the Moonlight clients use and
      // costs bits on every frame. Only written when the buffer is attached.
      coding_option.PicTimingSEI = MFX_CODINGOPTION_OFF;
    }

    // --- mfxExtCodingOption2 ------------------------------------------------
    coding_option2.Header.BufferId = MFX_EXTBUFF_CODING_OPTION2;
    coding_option2.Header.BufferSz = sizeof(coding_option2);
    if (intra_refresh.enabled) {
      coding_option2.IntRefType = MFX_REFRESH_VERTICAL;
      coding_option2.IntRefCycleSize = static_cast<mfxU16>(intra_refresh.cycle_size);
      coding_option2.IntRefQPDelta = static_cast<mfxI16>(intra_refresh.qp_delta);
    }
    if (config.max_frame_size && *config.max_frame_size > 0) {
      if (vbr_based) {
        coding_option2.MaxFrameSize = *config.max_frame_size;
        coding_option3.MaxFrameSizeI = *config.max_frame_size;
        coding_option3.MaxFrameSizeP = *config.max_frame_size;
      } else {
        BOOST_LOG(warning) << "QSV: ignoring the frame size cap; it applies to VBR based rate "
                              "control methods only, not method "
                           << rate_control;
      }
    }
    if (config.lookahead_depth && *config.lookahead_depth > 0) {
      if (lookahead_mode) {
        // The documented range is 10 to 100 (mfxstructures.h:1621).
        coding_option2.LookAheadDepth = static_cast<mfxU16>(
          std::clamp(*config.lookahead_depth, 10, 100)
        );
      } else {
        BOOST_LOG(warning) << "QSV: ignoring the lookahead depth; it only applies to the lookahead "
                              "rate control methods, not method "
                           << rate_control;
      }
    }

    // --- mfxExtCodingOption3 ------------------------------------------------
    coding_option3.Header.BufferId = MFX_EXTBUFF_CODING_OPTION3;
    coding_option3.Header.BufferSz = sizeof(coding_option3);
    if (config.remote_gaming_scenario) {
      coding_option3.ScenarioInfo = MFX_SCENARIO_REMOTE_GAMING;
    }
    if (vbr_based) {
      // Keep the BRC inside a single frame budget instead of a one second
      // buffer; an oversized IDR is a multi-second stall on the client. The
      // header documents this for VBR, QVBR and VCM only (mfxstructures.h:1938).
      coding_option3.LowDelayBRC = MFX_CODINGOPTION_ON;
    }
    if (yuv444) {
      coding_option3.TargetChromaFormatPlus1 = static_cast<mfxU16>(MFX_CHROMAFORMAT_YUV444 + 1);
    }

    // --- mfxExtVideoSignalInfo ----------------------------------------------
    const auto av_colorspace = video::avcodec_colorspace_from_sunshine_colorspace(colorspace);
    signal_info.Header.BufferId = MFX_EXTBUFF_VIDEO_SIGNAL_INFO;
    signal_info.Header.BufferSz = sizeof(signal_info);
    signal_info.VideoFormat = 5;  // Unspecified, per H.264/H.265 Annex E.
    signal_info.VideoFullRange = static_cast<mfxU16>(colorspace.full_range ? 1 : 0);
    signal_info.ColourDescriptionPresent = 1;
    signal_info.ColourPrimaries = static_cast<mfxU16>(av_colorspace.primaries);
    signal_info.TransferCharacteristics = static_cast<mfxU16>(av_colorspace.transfer_function);
    signal_info.MatrixCoefficients = static_cast<mfxU16>(av_colorspace.matrix);

    // Only buffers the codec in play actually accepts are attached. An encoder
    // that rejects an unknown buffer answers Query with MFX_ERR_UNSUPPORTED,
    // which would fail the session over a buffer we never needed.
    ext_buffers.clear();
    if (codec_uses_coding_option(video_format)) {
      ext_buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&coding_option));
    }
    ext_buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&coding_option2));
    ext_buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&coding_option3));
    if (codec_uses_video_signal_info(video_format)) {
      ext_buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&signal_info));
    }
    requested_param.ExtParam = ext_buffers.data();
    requested_param.NumExtParam = static_cast<mfxU16>(ext_buffers.size());

    return true;
  }

  bool qsv_d3d11::verify_requested_parameters(const mfxVideoParam &returned, const char *stage) {
    std::string mismatches;
    const auto record = [&mismatches](const char *field, long long requested, long long got) {
      if (!mismatches.empty()) {
        mismatches += "; ";
      }
      mismatches += field;
      mismatches += " requested=" + std::to_string(requested) + " returned=" + std::to_string(got);
    };
    // oneVPL documents a zero field as "not explicitly specified". Fields this
    // encoder left at zero are therefore driver-chosen by construction and are
    // not compared; everything this encoder wrote must come back unchanged.
    // `always` marks the fields where zero is itself a request.
    const auto check = [&record](const char *field, long long requested, long long got, bool always = false) {
      if (!always && requested == 0) {
        return;
      }
      if (requested != got) {
        record(field, requested, got);
      }
    };

    check("AsyncDepth", requested_param.AsyncDepth, returned.AsyncDepth);
    check("IOPattern", requested_param.IOPattern, returned.IOPattern, true);

    const auto &req = requested_param.mfx;
    const auto &got = returned.mfx;
    check("mfx.CodecId", req.CodecId, got.CodecId, true);
    check("mfx.CodecProfile", req.CodecProfile, got.CodecProfile);
    check("mfx.TargetUsage", req.TargetUsage, got.TargetUsage, true);
    check("mfx.LowPower", req.LowPower, got.LowPower);
    check("mfx.GopRefDist", req.GopRefDist, got.GopRefDist, true);
    // GopPicSize and IdrInterval follow the ordinary zero-means-unspecified
    // rule. mfxstructures.h:830-831 states it for every mfxInfoMFX field, so
    // GopPicSize = 0 is an absent request, not a request for an unlimited GOP -
    // a runtime that resolves a concrete GOP size is within its rights.
    // mfxstructures.h:905 additionally declares IdrInterval undefined while
    // GopPicSize is zero, so there is nothing to compare there at all.
    check("mfx.GopPicSize", req.GopPicSize, got.GopPicSize);
    check("mfx.IdrInterval", req.IdrInterval, got.IdrInterval);
    check("mfx.RateControlMethod", req.RateControlMethod, got.RateControlMethod, true);
    // BRCParamMultiplier, TargetKbps and MaxKbps only mean anything as a
    // product: a runtime may legitimately re-decompose the same bitrate into a
    // different multiplier, and it must also raise the multiplier if its own
    // BufferSizeInKB would overflow mfxU16. Compare the bitrates themselves.
    // TargetKbps, QPP and ICQQuality share one union, so only the fields that
    // belong to the requested rate control method mean anything here.
    {
      const long long requested_multiplier = std::max<long long>(1, req.BRCParamMultiplier);
      const long long returned_multiplier = std::max<long long>(1, got.BRCParamMultiplier);
      const bool quality_mode = req.RateControlMethod == MFX_RATECONTROL_ICQ ||
                                req.RateControlMethod == MFX_RATECONTROL_LA_ICQ;
      const bool constant_qp_mode = req.RateControlMethod == MFX_RATECONTROL_CQP;
      if (quality_mode) {
        check("mfx.ICQQuality", req.ICQQuality, got.ICQQuality);
      } else if (constant_qp_mode) {
        check("mfx.QPI", req.QPI, got.QPI);
        check("mfx.QPP", req.QPP, got.QPP);
        check("mfx.QPB", req.QPB, got.QPB);
      } else if (req.TargetKbps != 0) {
        check(
          "mfx.TargetKbps(*BRCParamMultiplier)",
          requested_multiplier * req.TargetKbps,
          returned_multiplier * got.TargetKbps
        );
      }
      // MaxKbps shares its storage with QPB, so it is only a bitrate outside
      // the quality and constant-QP modes.
      if (!quality_mode && !constant_qp_mode && req.MaxKbps != 0) {
        check(
          "mfx.MaxKbps(*BRCParamMultiplier)",
          requested_multiplier * req.MaxKbps,
          returned_multiplier * got.MaxKbps
        );
      }
    }
    check("mfx.NumSlice", req.NumSlice, got.NumSlice);
    check("mfx.NumRefFrame", req.NumRefFrame, got.NumRefFrame);

    const auto &req_frame = req.FrameInfo;
    const auto &got_frame = got.FrameInfo;
    check("FrameInfo.FourCC", req_frame.FourCC, got_frame.FourCC, true);
    check("FrameInfo.ChromaFormat", req_frame.ChromaFormat, got_frame.ChromaFormat, true);
    check("FrameInfo.BitDepthLuma", req_frame.BitDepthLuma, got_frame.BitDepthLuma, true);
    check("FrameInfo.BitDepthChroma", req_frame.BitDepthChroma, got_frame.BitDepthChroma, true);
    check("FrameInfo.Shift", req_frame.Shift, got_frame.Shift, true);
    check("FrameInfo.Width", req_frame.Width, got_frame.Width, true);
    check("FrameInfo.Height", req_frame.Height, got_frame.Height, true);
    check("FrameInfo.CropW", req_frame.CropW, got_frame.CropW, true);
    check("FrameInfo.CropH", req_frame.CropH, got_frame.CropH, true);
    check("FrameInfo.CropX", req_frame.CropX, got_frame.CropX, true);
    check("FrameInfo.CropY", req_frame.CropY, got_frame.CropY, true);
    check("FrameInfo.FrameRateExtN", req_frame.FrameRateExtN, got_frame.FrameRateExtN, true);
    check("FrameInfo.FrameRateExtD", req_frame.FrameRateExtD, got_frame.FrameRateExtD, true);
    check("FrameInfo.PicStruct", req_frame.PicStruct, got_frame.PicStruct, true);

    // Only the buffers actually attached to the request are expected back, and
    // within them only the fields that apply to the codec in play.
    if (codec_uses_coding_option(video_format)) {
      const auto *returned_co = find_ext_buffer<mfxExtCodingOption>(returned, MFX_EXTBUFF_CODING_OPTION);
      if (!returned_co) {
        record("mfxExtCodingOption", 1, 0);
      } else {
        if (video_format == 0) {
          check("CO.CAVLC", coding_option.CAVLC, returned_co->CAVLC);
        }
        check("CO.RecoveryPointSEI", coding_option.RecoveryPointSEI, returned_co->RecoveryPointSEI);
        check("CO.PicTimingSEI", coding_option.PicTimingSEI, returned_co->PicTimingSEI);
      }
    }

    const auto *returned_co2 = find_ext_buffer<mfxExtCodingOption2>(returned, MFX_EXTBUFF_CODING_OPTION2);
    if (!returned_co2) {
      record("mfxExtCodingOption2", 1, 0);
    } else {
      check("CO2.IntRefType", coding_option2.IntRefType, returned_co2->IntRefType);
      check("CO2.IntRefCycleSize", coding_option2.IntRefCycleSize, returned_co2->IntRefCycleSize);
      if (coding_option2.IntRefType != 0) {
        check("CO2.IntRefQPDelta", coding_option2.IntRefQPDelta, returned_co2->IntRefQPDelta, true);
      }
      check("CO2.MaxFrameSize", coding_option2.MaxFrameSize, returned_co2->MaxFrameSize);
      check("CO2.LookAheadDepth", coding_option2.LookAheadDepth, returned_co2->LookAheadDepth);
    }

    const auto *returned_co3 = find_ext_buffer<mfxExtCodingOption3>(returned, MFX_EXTBUFF_CODING_OPTION3);
    if (!returned_co3) {
      record("mfxExtCodingOption3", 1, 0);
    } else {
      check("CO3.ScenarioInfo", coding_option3.ScenarioInfo, returned_co3->ScenarioInfo);
      check("CO3.QVBRQuality", coding_option3.QVBRQuality, returned_co3->QVBRQuality);
      if (coding_option3.WinBRCMaxAvgKbps != 0) {
        // Also scaled by BRCParamMultiplier, so compared as a product.
        check(
          "CO3.WinBRCMaxAvgKbps(*BRCParamMultiplier)",
          std::max<long long>(1, req.BRCParamMultiplier) * coding_option3.WinBRCMaxAvgKbps,
          std::max<long long>(1, got.BRCParamMultiplier) * returned_co3->WinBRCMaxAvgKbps
        );
      }
      check("CO3.WinBRCSize", coding_option3.WinBRCSize, returned_co3->WinBRCSize);
      check("CO3.MaxFrameSizeI", coding_option3.MaxFrameSizeI, returned_co3->MaxFrameSizeI);
      check("CO3.MaxFrameSizeP", coding_option3.MaxFrameSizeP, returned_co3->MaxFrameSizeP);
      check("CO3.LowDelayBRC", coding_option3.LowDelayBRC, returned_co3->LowDelayBRC);
      check("CO3.TargetChromaFormatPlus1", coding_option3.TargetChromaFormatPlus1, returned_co3->TargetChromaFormatPlus1);
    }

    if (codec_uses_video_signal_info(video_format)) {
      const auto *returned_signal = find_ext_buffer<mfxExtVideoSignalInfo>(returned, MFX_EXTBUFF_VIDEO_SIGNAL_INFO);
      if (!returned_signal) {
        record("mfxExtVideoSignalInfo", 1, 0);
      } else {
        check("VSI.VideoFormat", signal_info.VideoFormat, returned_signal->VideoFormat, true);
        check("VSI.VideoFullRange", signal_info.VideoFullRange, returned_signal->VideoFullRange, true);
        check("VSI.ColourDescriptionPresent", signal_info.ColourDescriptionPresent, returned_signal->ColourDescriptionPresent, true);
        check("VSI.ColourPrimaries", signal_info.ColourPrimaries, returned_signal->ColourPrimaries, true);
        check("VSI.TransferCharacteristics", signal_info.TransferCharacteristics, returned_signal->TransferCharacteristics, true);
        check("VSI.MatrixCoefficients", signal_info.MatrixCoefficients, returned_signal->MatrixCoefficients, true);
      }
    }

    if (mismatches.empty()) {
      return true;
    }

    last_error_string = std::string("QSV: the runtime did not honour the requested configuration at ") +
                        stage + " (" + mismatches + ')';
    BOOST_LOG(error) << last_error_string;
    return false;
  }

  bool qsv_d3d11::probe_ref_frame_invalidation_support() {
    // Query mode 1, as mfxstructures.h prescribes for both buffers: attach the
    // buffer, run Query, and see what survives.
    const auto query_with = [&](mfxExtBuffer *extra_in, mfxExtBuffer *extra_out) {
      auto in_buffers = ext_buffers;
      in_buffers.push_back(extra_in);

      mfxVideoParam probe = requested_param;
      probe.ExtParam = in_buffers.data();
      probe.NumExtParam = static_cast<mfxU16>(in_buffers.size());

      readback_param_t out(
        codec_uses_coding_option(video_format),
        codec_uses_video_signal_info(video_format)
      );
      out.buffers.push_back(extra_out);
      out.param.ExtParam = out.buffers.data();
      out.param.NumExtParam = static_cast<mfxU16>(out.buffers.size());

      return MFXVideoENCODE_Query(session, &probe, &out.param);
    };

    mfxExtAVCRefListCtrl ref_list_in {};
    ref_list_in.Header.BufferId = MFX_EXTBUFF_AVC_REFLIST_CTRL;
    ref_list_in.Header.BufferSz = sizeof(ref_list_in);
    // The one field that decides whether RFI is possible: without explicit
    // long-term indices there is no anchor to fall back to.
    ref_list_in.ApplyLongTermIdx = 1;

    mfxExtAVCRefListCtrl ref_list_out {};
    ref_list_out.Header.BufferId = MFX_EXTBUFF_AVC_REFLIST_CTRL;
    ref_list_out.Header.BufferSz = sizeof(ref_list_out);

    const auto ref_list_status = query_with(
      reinterpret_cast<mfxExtBuffer *>(&ref_list_in),
      reinterpret_cast<mfxExtBuffer *>(&ref_list_out)
    );
    if (ref_list_status != MFX_ERR_NONE || ref_list_out.ApplyLongTermIdx == 0) {
      BOOST_LOG(warning) << "QSV: the runtime does not support application-assigned long-term "
                            "references (Query status "
                         << static_cast<int>(ref_list_status)
                         << "); reference frame invalidation is unavailable";
      return false;
    }

    mfxExtAVCEncodedFrameInfo info_in {};
    info_in.Header.BufferId = MFX_EXTBUFF_ENCODED_FRAME_INFO;
    info_in.Header.BufferSz = sizeof(info_in);
    mfxExtAVCEncodedFrameInfo info_out {};
    info_out.Header.BufferId = MFX_EXTBUFF_ENCODED_FRAME_INFO;
    info_out.Header.BufferSz = sizeof(info_out);

    encoded_frame_info_supported = query_with(
                                     reinterpret_cast<mfxExtBuffer *>(&info_in),
                                     reinterpret_cast<mfxExtBuffer *>(&info_out)
                                   ) == MFX_ERR_NONE;
    if (!encoded_frame_info_supported) {
      // RFI still works, but a recovery frame that silently referenced the
      // wrong picture can no longer be detected.
      BOOST_LOG(warning) << "QSV: the runtime does not report mfxExtEncodedFrameInfo; "
                            "recovery frames cannot be verified against the requested anchor";
    }
    return true;
  }

  bool qsv_d3d11::create_encoder(
    const qsv_config &config,
    const video::config_t &client_config,
    const video::sunshine_colorspace_t &colorspace,
    platf::pix_fmt_e buffer_format
  ) {
    destroy_encoder();

    video_format = client_config.videoFormat;
    current_config = client_config;
    last_error_string.clear();

    if (!init_vpl_session(codec_id_from_video_format(video_format))) {
      return false;
    }
    // Before anything allocates: the runtime resolves mfxFrameData::MemId
    // through this allocator, and a session that allocated internal frames
    // through the default allocator first would keep them on another adapter.
    if (!install_frame_allocator()) {
      destroy_encoder();
      return false;
    }
    if (!build_video_param(config, client_config, colorspace, buffer_format)) {
      destroy_encoder();
      return false;
    }

    // Reference frame invalidation is only armed when the runtime confirms it
    // can honour explicit long-term indices; otherwise the caller recovers with
    // an IDR, which every runtime can do.
    effective_ltr_slots = config.max_ltr_frames > 0 ?
                            std::min(config.max_ltr_frames, MAX_LTR_SLOTS) :
                            0;
    rfi_enabled = effective_ltr_slots > 0 && probe_ref_frame_invalidation_support();
    if (!rfi_enabled) {
      effective_ltr_slots = 0;
      encoded_frame_info_supported = false;
    }
    rfi_pending = false;
    current_ltr_slot = 0;
    last_rfi_ltr_index = 0;
    ltr_slots_valid.fill(false);
    ltr_slot_frame_index.fill(0);

    // Query: the runtime reports what it would actually use. Anything it
    // changed is a configuration the user did not ask for.
    readback_param_t corrected(
      codec_uses_coding_option(video_format),
      codec_uses_video_signal_info(video_format)
    );
    auto status = MFXVideoENCODE_Query(session, &requested_param, &corrected.param);
    if (status != MFX_ERR_NONE) {
      // MFX_WRN_INCOMPATIBLE_VIDEO_PARAM means the runtime rewrote something.
      // That is a failure here, not a warning.
      last_error_string = "MFXVideoENCODE_Query returned status " + std::to_string(static_cast<int>(status));
      BOOST_LOG(error) << "QSV: MFXVideoENCODE_Query did not accept the requested configuration, status "
                       << static_cast<int>(status);
      destroy_encoder();
      return false;
    }
    if (!verify_requested_parameters(corrected.param, "query")) {
      destroy_encoder();
      return false;
    }

    status = MFXVideoENCODE_Init(session, &requested_param);
    if (status != MFX_ERR_NONE) {
      last_error_string = "MFXVideoENCODE_Init returned status " + std::to_string(static_cast<int>(status));
      BOOST_LOG(error) << "QSV: MFXVideoENCODE_Init failed, status " << static_cast<int>(status);
      if (lifecycle::classify_submit_status(status) == lifecycle::submit_disposition_e::quarantine) {
        runtime_gate().quarantine();
        BOOST_LOG(error) << "QSV: native encoder quarantined for the lifetime of this host";
      }
      destroy_encoder();
      return false;
    }

    // Second read-back against the same expectation. A parameter that only
    // drifts once the hardware pipeline is built has to fail exactly like one
    // Query rewrote.
    readback_param_t actual(
      codec_uses_coding_option(video_format),
      codec_uses_video_signal_info(video_format)
    );
    status = MFXVideoENCODE_GetVideoParam(session, &actual.param);
    if (status != MFX_ERR_NONE) {
      last_error_string = "MFXVideoENCODE_GetVideoParam returned status " + std::to_string(static_cast<int>(status));
      BOOST_LOG(error) << "QSV: MFXVideoENCODE_GetVideoParam failed, status " << static_cast<int>(status);
      destroy_encoder();
      return false;
    }
    if (!verify_requested_parameters(actual.param, "init")) {
      destroy_encoder();
      return false;
    }

    rebuild_budget.reset();
    {
      std::lock_guard lock(state_mutex);
      completed_outputs.clear();
      accepted_input_count = 0;
      completed_output_count = 0;
      last_submitted_frame_index = 0;
      last_completed_frame_index = 0;
      consecutive_sync_timeouts = 0;
      consecutive_empty_outputs = 0;
      output_fatal = false;
      drain_requested = false;
      drain_complete = false;

      mastering_display = {};
      mastering_display.Header.BufferId = MFX_EXTBUFF_MASTERING_DISPLAY_COLOUR_VOLUME;
      mastering_display.Header.BufferSz = sizeof(mastering_display);
      mastering_display.InsertPayloadToggle = MFX_PAYLOAD_OFF;
      content_light_level = {};
      content_light_level.Header.BufferId = MFX_EXTBUFF_CONTENT_LIGHT_LEVEL_INFO;
      content_light_level.Header.BufferSz = sizeof(content_light_level);
      content_light_level.InsertPayloadToggle = MFX_PAYLOAD_OFF;
      hdr_metadata_valid = false;
      hdr_metadata_pending = false;
    }

    if (!allocate_input_surfaces() || !allocate_output_tasks(actual.param)) {
      destroy_encoder();
      return false;
    }
    output_thread = std::jthread([this](std::stop_token stop_token) {
      output_pump(std::move(stop_token));
    });

    BOOST_LOG(info) << "QSV: native " << codec_name_from_video_format(video_format)
                    << " session created (" << client_config.width << 'x' << client_config.height
                    << " @ " << requested_param.mfx.FrameInfo.FrameRateExtN << '/'
                    << requested_param.mfx.FrameInfo.FrameRateExtD
                    << ", TargetUsage=" << requested_param.mfx.TargetUsage
                    << ", RC=" << requested_param.mfx.RateControlMethod
                    << ", AsyncDepth=" << requested_param.AsyncDepth
                    << ", intra_refresh=" << (coding_option2.IntRefType != 0 ? "on" : "off")
                    << ')';
    return true;
  }

  void qsv_d3d11::destroy_encoder() {
    // Order matters: the pump must not be inside oneVPL when the session goes
    // away, and the surfaces must outlive every oneVPL object that can still
    // reference them.
    if (output_thread.joinable()) {
      {
        std::lock_guard lock(state_mutex);
        output_thread.request_stop();
      }
      state_cv.notify_all();
      output_thread.join();
    }

    if (session) {
      MFXVideoENCODE_Close(session);
      // MFXClose releases every allocator response the runtime still holds, so
      // it has to run before the allocations themselves are dropped.
      MFXClose(session);
      session = nullptr;
    }
    if (loader) {
      MFXUnload(loader);
      loader = nullptr;
    }
    frame_allocator = {};
    frame_allocator_installed = false;
    {
      std::lock_guard lock(allocation_mutex);
      internal_allocations.clear();
    }

    for (auto &slot : input_surface_ring) {
      slot.texture.Reset();
      slot.surface = {};
      slot.handle_pair = {};
      slot.state = lifecycle::input_surface_state_e::free;
      slot.frame_index = 0;
    }
    next_input_surface_slot = 0;
    prepared_input_surface_slot.reset();
    last_rendered_input_surface_slot.reset();
    input_surface_desc = {};

    {
      std::lock_guard lock(state_mutex);
      completed_outputs.clear();
      in_flight_tasks.clear();
      output_tasks.clear();
      accepted_input_count = 0;
      completed_output_count = 0;
      last_submitted_frame_index = 0;
      last_completed_frame_index = 0;
      consecutive_sync_timeouts = 0;
      consecutive_empty_outputs = 0;
      output_fatal = false;
      drain_requested = false;
      drain_complete = false;
    }

    requested_param = {};
    coding_option = {};
    coding_option2 = {};
    coding_option3 = {};
    signal_info = {};
    ext_buffers.clear();
    encode_width = 0;
    encode_height = 0;
  }

  void qsv_d3d11::collect_completed_outputs_locked(std::vector<qsv_encoded_frame> &frames) {
    while (!completed_outputs.empty()) {
      frames.emplace_back(std::move(completed_outputs.front()));
      completed_outputs.pop_front();
    }
  }

  std::optional<std::size_t> qsv_d3d11::find_free_input_slot_locked() const {
    for (std::size_t offset = 0; offset < active_input_surface_count; ++offset) {
      const auto index = (next_input_surface_slot + offset) % active_input_surface_count;
      const auto &slot = input_surface_ring[index];
      // Both conditions are needed: the slot bookkeeping says the encoder is
      // done with it, mfxFrameData::Locked says the runtime is.
      if (slot.state == lifecycle::input_surface_state_e::free && slot.surface.Data.Locked == 0) {
        return index;
      }
    }
    return std::nullopt;
  }

  std::optional<std::size_t> qsv_d3d11::claim_output_task_locked() {
    for (std::size_t index = 0; index < output_tasks.size(); ++index) {
      if (!output_tasks[index].claimed) {
        auto &task = output_tasks[index];
        task.claimed = true;
        task.sync_point = nullptr;
        task.bitstream.DataOffset = 0;
        task.bitstream.DataLength = 0;
        task.bitstream.FrameType = 0;
        task.bitstream.ExtParam = nullptr;
        task.bitstream.NumExtParam = 0;
        task.expects_ltr_anchor = false;
        task.after_ref_frame_invalidation = false;
        return index;
      }
    }
    return std::nullopt;
  }

  bool qsv_d3d11::input_slot_has_task_in_flight_locked(std::size_t slot_index) const {
    for (const auto task_index : in_flight_tasks) {
      if (output_tasks[task_index].slot_index == slot_index) {
        return true;
      }
    }
    return false;
  }

  void qsv_d3d11::reclaim_released_input_slots_locked() {
    for (std::size_t index = 0; index < active_input_surface_count; ++index) {
      auto &slot = input_surface_ring[index];
      if (slot.state != lifecycle::input_surface_state_e::owned_by_encoder) {
        continue;
      }
      if (slot.surface.Data.Locked != 0 || input_slot_has_task_in_flight_locked(index)) {
        continue;
      }
      // The generation is the one the acceptance stamped: an owned slot is
      // never re-reserved, so a release can only ever be current here.
      lifecycle::on_surface_released(slot, slot.generation);
    }
  }

  bool qsv_d3d11::handle_failed_status(mfxStatus status, const char *stage) {
    const auto disposition = lifecycle::classify_submit_status(status);

    if (disposition == lifecycle::submit_disposition_e::retry) {
      // Backpressure that outlasted the retry bound. The frame is dropped; the
      // session is not in trouble.
      BOOST_LOG(warning) << "QSV: " << stage << " still reported device busy after "
                         << MAX_SUBMIT_ATTEMPTS << " attempts; dropping the frame";
      return false;
    }

    bool fatal_for_the_host = false;
    {
      std::lock_guard lock(state_mutex);
      if (disposition == lifecycle::submit_disposition_e::rebuild) {
        if (rebuild_budget.consume()) {
          BOOST_LOG(warning) << "QSV: " << stage << " reported a device fault (status "
                             << static_cast<int>(status) << "); rebuilding the session ("
                             << rebuild_budget.attempts << '/' << lifecycle::maximum_rebuild_attempts << ')';
        } else {
          BOOST_LOG(error) << "QSV: " << stage << " reported a device fault after "
                           << lifecycle::maximum_rebuild_attempts
                           << " rebuilds; the native session is unrecoverable";
          output_fatal = true;
        }
      } else if (disposition == lifecycle::submit_disposition_e::quarantine) {
        BOOST_LOG(error) << "QSV: " << stage << " returned an unrecoverable status "
                         << static_cast<int>(status) << "; quarantining native QSV";
        output_fatal = true;
        fatal_for_the_host = true;
      } else {
        BOOST_LOG(error) << "QSV: " << stage << " returned status " << static_cast<int>(status)
                         << "; failing the session closed";
        output_fatal = true;
      }
      last_error_string = std::string("QSV: ") + stage + " returned status " +
                          std::to_string(static_cast<int>(status));
    }
    if (fatal_for_the_host) {
      runtime_gate().quarantine();
    }
    state_cv.notify_all();
    return true;
  }

  qsv_encode_result qsv_d3d11::encode_frame(uint64_t frame_index, bool force_idr) {
    qsv_encode_result result;
    if (!session) {
      result.fatal = true;
      return result;
    }

    std::size_t slot_index = 0;
    std::size_t task_index = 0;
    std::optional<std::size_t> duplicate_source_slot;
    bool reserved_repeat_slot = false;
    {
      std::unique_lock lock(state_mutex);
      collect_completed_outputs_locked(result.frames);
      if (output_fatal) {
        result.fatal = true;
        return result;
      }
      if (prepared_input_surface_slot) {
        slot_index = *prepared_input_surface_slot;
      } else if (last_rendered_input_surface_slot) {
        // A repeat of the last converted image: minimum-FPS refresh, an IDR
        // request or encoder probing. Prefer the very same surface once the
        // runtime has released it, otherwise copy it into a free slot.
        const auto source_slot = *last_rendered_input_surface_slot;
        auto &source = input_surface_ring[source_slot];
        if (source.state == lifecycle::input_surface_state_e::free && source.surface.Data.Locked == 0) {
          slot_index = source_slot;
        } else {
          reclaim_released_input_slots_locked();
          auto repeat_slot = find_free_input_slot_locked();
          if (!repeat_slot) {
            // The previous submission is still owned by the encoder. Dropping
            // this duplicate is safer than overwriting a surface in flight.
            BOOST_LOG(debug) << "QSV: no free surface to repeat frame " << frame_index << "; dropping it";
            collect_completed_outputs_locked(result.frames);
            return result;
          }
          slot_index = *repeat_slot;
          duplicate_source_slot = source_slot;
        }
        lifecycle::reserve_slot(input_surface_ring[slot_index]);
        next_input_surface_slot = (slot_index + 1) % active_input_surface_count;
        reserved_repeat_slot = true;
      } else {
        BOOST_LOG(error) << "QSV: encode called before any input surface was rendered";
        result.fatal = true;
        return result;
      }

      std::optional<std::size_t> task;
      auto claim = [&]() {
        task = claim_output_task_locked();
        return task.has_value();
      };
      if (!claim()) {
        state_cv.wait_for(lock, driver_wait_budget(current_config.framerate), [&]() {
          return output_fatal || claim();
        });
      }
      collect_completed_outputs_locked(result.frames);
      const auto release_repeat_reservation = [&]() {
        if (reserved_repeat_slot) {
          auto &reserved = input_surface_ring[slot_index];
          lifecycle::on_surface_released(reserved, reserved.generation);
        }
      };
      if (output_fatal) {
        if (task) {
          output_tasks[*task].claimed = false;
        }
        release_repeat_reservation();
        result.fatal = true;
        return result;
      }
      if (!task) {
        // Every bitstream buffer is still in flight. Dropping this frame keeps
        // the pipeline at its latency target; a reservation the converter still
        // owns stays, so its next render reuses the same surface.
        BOOST_LOG(debug) << "QSV: no free bitstream buffer for frame " << frame_index
                         << "; dropping it";
        release_repeat_reservation();
        return result;
      }
      task_index = *task;
      last_rendered_input_surface_slot = slot_index;
      prepared_input_surface_slot.reset();
    }

    auto &slot = input_surface_ring[slot_index];
    auto &task = output_tasks[task_index];
    const auto slot_generation = slot.generation;

    if (duplicate_source_slot) {
      // The source surface is still owned by the encoder, so the repeated image
      // is copied instead of being resubmitted in place.
      Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediate_context;
      device->GetImmediateContext(immediate_context.GetAddressOf());
      if (!immediate_context) {
        BOOST_LOG(error) << "QSV: could not acquire the D3D11 context to repeat an input surface";
        std::lock_guard lock(state_mutex);
        task.claimed = false;
        lifecycle::on_surface_released(slot, slot_generation);
        result.fatal = true;
        return result;
      }
      immediate_context->CopyResource(
        slot.texture.Get(),
        input_surface_ring[*duplicate_source_slot].texture.Get()
      );
    }

    // Zero-copy: the surface points straight at the texture the converter
    // rendered into, through the mfxHDLPair the allocator resolves.
    slot.surface.Info = requested_param.mfx.FrameInfo;
    slot.surface.Data.MemId = static_cast<mfxMemId>(&slot.handle_pair);
    slot.surface.Data.FrameOrder = static_cast<mfxU32>(frame_index);
    slot.surface.Data.TimeStamp = static_cast<mfxU64>(MFX_TIMESTAMP_UNKNOWN);

    mfxEncodeCtrl ctrl {};
    if (force_idr) {
      ctrl.FrameType = static_cast<mfxU16>(MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR | MFX_FRAMETYPE_REF);
    }

    // The recovery plan is decided under the lock and only committed once the
    // submission was accepted, so a dropped frame cannot consume an anchor.
    int ltr_slot_to_mark = -1;
    int next_ltr_slot = 0;
    int anchor_ltr_index = -1;
    uint64_t anchor_frame_index = 0;
    bool reset_ltr_cache_on_accept = false;
    bool attach_hdr_payload = false;
    {
      std::lock_guard lock(state_mutex);
      next_ltr_slot = current_ltr_slot;
      if (rfi_enabled && effective_ltr_slots > 0) {
        if (force_idr) {
          // An IDR invalidates every anchor and becomes the new baseline in
          // slot 0, which no periodic mark ever overwrites.
          reset_ltr_cache_on_accept = true;
          ltr_slot_to_mark = 0;
          next_ltr_slot = effective_ltr_slots > 1 ? 1 : 0;
        } else if (rfi_pending) {
          anchor_ltr_index = last_rfi_ltr_index;
          anchor_frame_index = ltr_slot_frame_index[anchor_ltr_index];
        } else if ((frame_index % LTR_MARK_INTERVAL) == 0) {
          ltr_slot_to_mark = current_ltr_slot;
          if (effective_ltr_slots > 1) {
            next_ltr_slot = current_ltr_slot + 1;
            if (next_ltr_slot >= effective_ltr_slots) {
              next_ltr_slot = 1;
            }
          }
        }
      }
      // HDR payloads ride on IDR frames, plus the first frame after a metadata
      // change so a live update does not wait for the next key frame.
      attach_hdr_payload = hdr_metadata_valid && (force_idr || hdr_metadata_pending);
    }

    mfxExtAVCRefListCtrl ref_list_ctrl {};
    std::array<mfxExtBuffer *, 3> ctrl_buffers {};
    mfxU16 ctrl_buffer_count = 0;

    if (ltr_slot_to_mark >= 0 || anchor_ltr_index >= 0) {
      ref_list_ctrl.Header.BufferId = MFX_EXTBUFF_AVC_REFLIST_CTRL;
      ref_list_ctrl.Header.BufferSz = sizeof(ref_list_ctrl);
      ref_list_ctrl.ApplyLongTermIdx = 1;
      for (auto &entry : ref_list_ctrl.PreferredRefList) {
        entry.FrameOrder = static_cast<mfxU32>(MFX_FRAMEORDER_UNKNOWN);
      }
      for (auto &entry : ref_list_ctrl.RejectedRefList) {
        entry.FrameOrder = static_cast<mfxU32>(MFX_FRAMEORDER_UNKNOWN);
      }
      for (auto &entry : ref_list_ctrl.LongTermRefList) {
        entry.FrameOrder = static_cast<mfxU32>(MFX_FRAMEORDER_UNKNOWN);
      }

      if (ltr_slot_to_mark >= 0) {
        ref_list_ctrl.LongTermRefList[0].FrameOrder = static_cast<mfxU32>(frame_index);
        ref_list_ctrl.LongTermRefList[0].LongTermIdx = static_cast<mfxU16>(ltr_slot_to_mark);
      }
      if (anchor_ltr_index >= 0) {
        ref_list_ctrl.PreferredRefList[0].FrameOrder = static_cast<mfxU32>(anchor_frame_index);
        ref_list_ctrl.PreferredRefList[0].LongTermIdx = static_cast<mfxU16>(anchor_ltr_index);
        // Everything the client reported as lost, plus every frame since, is
        // taken out of the reference structure.
        std::size_t rejected = 0;
        std::lock_guard lock(state_mutex);
        for (int index = 0; index < effective_ltr_slots && rejected < std::size(ref_list_ctrl.RejectedRefList); ++index) {
          if (index == anchor_ltr_index || ltr_slots_valid[index]) {
            continue;
          }
          if (ltr_slot_frame_index[index] == 0) {
            // Never marked. Frame order 0 belongs to the very first IDR, and
            // rejecting that by accident would take out the baseline.
            continue;
          }
          ref_list_ctrl.RejectedRefList[rejected].FrameOrder =
            static_cast<mfxU32>(ltr_slot_frame_index[index]);
          ref_list_ctrl.RejectedRefList[rejected].LongTermIdx = static_cast<mfxU16>(index);
          ++rejected;
        }
      }
      ctrl_buffers[ctrl_buffer_count++] = reinterpret_cast<mfxExtBuffer *>(&ref_list_ctrl);
    }

    // Copies, so a set_hdr_metadata from another thread cannot rewrite a
    // payload the runtime is reading. Only attached for HEVC and AV1, the two
    // codecs mfxstructures.h documents these buffers for.
    mfxExtMasteringDisplayColourVolume frame_mastering_display {};
    mfxExtContentLightLevelInfo frame_content_light_level {};
    if (attach_hdr_payload) {
      {
        std::lock_guard lock(state_mutex);
        frame_mastering_display = mastering_display;
        frame_content_light_level = content_light_level;
      }
      ctrl_buffers[ctrl_buffer_count++] = reinterpret_cast<mfxExtBuffer *>(&frame_mastering_display);
      ctrl_buffers[ctrl_buffer_count++] = reinterpret_cast<mfxExtBuffer *>(&frame_content_light_level);
    }

    if (ctrl_buffer_count > 0) {
      ctrl.ExtParam = ctrl_buffers.data();
      ctrl.NumExtParam = ctrl_buffer_count;
    }

    // The reported reference list is only readable when the runtime supports
    // the buffer, and it is only interesting for a recovery frame.
    task.expects_ltr_anchor = false;
    task.after_ref_frame_invalidation = anchor_ltr_index >= 0;
    task.bitstream.ExtParam = nullptr;
    task.bitstream.NumExtParam = 0;
    if (encoded_frame_info_supported && anchor_ltr_index >= 0) {
      task.encoded_info = {};
      task.encoded_info.Header.BufferId = MFX_EXTBUFF_ENCODED_FRAME_INFO;
      task.encoded_info.Header.BufferSz = sizeof(task.encoded_info);
      task.bitstream_ext[0] = reinterpret_cast<mfxExtBuffer *>(&task.encoded_info);
      task.bitstream.ExtParam = task.bitstream_ext.data();
      task.bitstream.NumExtParam = 1;
      task.expects_ltr_anchor = true;
      task.expected_anchor_frame = anchor_frame_index;
      task.expected_anchor_ltr_index = anchor_ltr_index;
    }

    const auto status = lifecycle::submit_with_bounded_retry(
      [&]() {
        return MFXVideoENCODE_EncodeFrameAsync(
          session,
          &ctrl,
          &slot.surface,
          &task.bitstream,
          &task.sync_point
        );
      },
      [&]() {
        std::unique_lock lock(state_mutex);
        state_cv.wait_for(lock, std::chrono::milliseconds(1), [&]() {
          return output_fatal;
        });
        return output_fatal;
      },
      [](mfxStatus value) {
        return lifecycle::classify_submit_status(value) == lifecycle::submit_disposition_e::retry;
      },
      MAX_SUBMIT_ATTEMPTS
    );

    const auto disposition = lifecycle::classify_submit_status(status);
    if (disposition == lifecycle::submit_disposition_e::accepted || disposition == lifecycle::submit_disposition_e::input_consumed) {
      {
        std::lock_guard lock(state_mutex);
        // MFX_ERR_MORE_DATA means the input was consumed and the output is
        // deferred - never that the submission has to be repeated. The slot
        // stays owned by the encoder either way, and only mfxFrameData::Locked
        // decides when it may be rendered into again.
        if (lifecycle::on_input_accepted(slot, frame_index)) {
          // Released from inside the submit call: the slot is free again with
          // no reclaim pass needed.
          BOOST_LOG(verbose) << "QSV: input surface " << slot_index
                             << " was released synchronously by the runtime";
        }
        ++accepted_input_count;
        last_submitted_frame_index = frame_index;

        // Recovery state is committed only now: a submission the driver
        // refused must not consume an anchor or clear a pending RFI.
        if (reset_ltr_cache_on_accept) {
          ltr_slots_valid.fill(false);
          ltr_slot_frame_index.fill(0);
          rfi_pending = false;
        }
        if (ltr_slot_to_mark >= 0) {
          ltr_slots_valid[ltr_slot_to_mark] = true;
          ltr_slot_frame_index[ltr_slot_to_mark] = frame_index;
          current_ltr_slot = next_ltr_slot;
        }
        if (anchor_ltr_index >= 0) {
          rfi_pending = false;
        }

        if (disposition == lifecycle::submit_disposition_e::accepted && task.sync_point) {
          task.frame_index = frame_index;
          task.slot_index = slot_index;
          task.slot_generation = slot_generation;
          in_flight_tasks.push_back(task_index);
        } else {
          // No sync point: nothing to wait on for this submission.
          task.claimed = false;
        }
        reclaim_released_input_slots_locked();
        collect_completed_outputs_locked(result.frames);
        result.fatal = output_fatal;
      }
      if (attach_hdr_payload) {
        std::lock_guard lock(state_mutex);
        hdr_metadata_pending = false;
      }
      result.input_accepted = true;
      result.input_accepted_at = std::chrono::steady_clock::now();
      state_cv.notify_all();
      return result;
    }

    // Nothing was accepted: give the buffer and the surface back before
    // deciding how bad the status is.
    {
      std::lock_guard lock(state_mutex);
      task.claimed = false;
      task.sync_point = nullptr;
      lifecycle::on_surface_released(slot, slot_generation);
      collect_completed_outputs_locked(result.frames);
    }
    state_cv.notify_all();

    if (handle_failed_status(status, "MFXVideoENCODE_EncodeFrameAsync")) {
      result.fatal = true;
    }
    return result;
  }

  qsv_encode_result qsv_d3d11::drain_output(std::chrono::milliseconds timeout) {
    qsv_encode_result result;
    std::unique_lock lock(state_mutex);
    state_cv.wait_for(lock, timeout, [&]() {
      return output_fatal || drain_complete || !completed_outputs.empty();
    });
    collect_completed_outputs_locked(result.frames);
    result.fatal = output_fatal;
    return result;
  }

  bool qsv_d3d11::has_output_due() {
    std::lock_guard lock(state_mutex);
    return !completed_outputs.empty() || accepted_input_count > completed_output_count;
  }

  bool qsv_d3d11::has_completed_output() {
    std::lock_guard lock(state_mutex);
    return !completed_outputs.empty();
  }

  bool qsv_d3d11::begin_drain() {
    if (!session) {
      return false;
    }

    {
      std::lock_guard lock(state_mutex);
      if (output_fatal) {
        return false;
      }
      if (drain_requested) {
        return true;
      }
      drain_requested = true;
      drain_complete = false;
    }
    state_cv.notify_all();

    // oneVPL flushes buffered frames when EncodeFrameAsync is called with a null
    // surface, one output per call, until it answers MFX_ERR_MORE_DATA.
    for (int submission = 0; submission < MAX_DRAIN_SUBMISSIONS; ++submission) {
      std::size_t task_index = 0;
      {
        std::unique_lock lock(state_mutex);
        std::optional<std::size_t> task;
        auto claim = [&]() {
          task = claim_output_task_locked();
          return task.has_value();
        };
        if (!claim()) {
          state_cv.wait_for(lock, driver_wait_budget(current_config.framerate), [&]() {
            return output_fatal || claim();
          });
        }
        if (output_fatal || !task) {
          if (task) {
            output_tasks[*task].claimed = false;
          }
          BOOST_LOG(error) << "QSV: no bitstream buffer available to drain into";
          drain_requested = false;
          return false;
        }
        task_index = *task;
      }

      auto &task = output_tasks[task_index];
      const auto status = lifecycle::submit_with_bounded_retry(
        [&]() {
          return MFXVideoENCODE_EncodeFrameAsync(session, nullptr, nullptr, &task.bitstream, &task.sync_point);
        },
        [&]() {
          std::unique_lock lock(state_mutex);
          state_cv.wait_for(lock, std::chrono::milliseconds(1), [&]() {
            return output_fatal;
          });
          return output_fatal;
        },
        [](mfxStatus value) {
          return lifecycle::classify_submit_status(value) == lifecycle::submit_disposition_e::retry;
        },
        MAX_SUBMIT_ATTEMPTS
      );

      const auto disposition = lifecycle::classify_submit_status(status);
      if (disposition == lifecycle::submit_disposition_e::accepted && task.sync_point) {
        std::lock_guard lock(state_mutex);
        task.frame_index = last_submitted_frame_index;
        task.slot_index = 0;
        task.slot_generation = 0;
        in_flight_tasks.push_back(task_index);
        state_cv.notify_all();
        continue;
      }

      {
        std::lock_guard lock(state_mutex);
        task.claimed = false;
        task.sync_point = nullptr;
      }

      if (disposition == lifecycle::submit_disposition_e::input_consumed) {
        // Nothing buffered left. The pump completes the drain once the sync
        // points already queued have been collected.
        std::lock_guard lock(state_mutex);
        if (in_flight_tasks.empty()) {
          drain_complete = true;
        }
        state_cv.notify_all();
        return true;
      }

      // Fatal or merely stuck, the drain did not run to completion; a caller
      // that retries must be able to start it again.
      handle_failed_status(status, "MFXVideoENCODE_EncodeFrameAsync(drain)");
      std::lock_guard lock(state_mutex);
      drain_requested = false;
      return false;
    }

    BOOST_LOG(error) << "QSV: drain did not finish within " << MAX_DRAIN_SUBMISSIONS << " submissions";
    std::lock_guard lock(state_mutex);
    drain_requested = false;
    return false;
  }

  bool qsv_d3d11::invalidate_ref_frames(uint64_t first_frame, uint64_t last_frame) {
    std::lock_guard lock(state_mutex);
    if (!session || !rfi_enabled || effective_ltr_slots <= 0 || output_fatal) {
      return false;
    }

    // The anchor has to predate the corrupted range, otherwise the recovery
    // frame predicts from a picture the client never decoded correctly.
    int best_ltr = -1;
    uint64_t best_frame = 0;
    for (int index = 0; index < effective_ltr_slots; ++index) {
      if (!ltr_slots_valid[index] || ltr_slot_frame_index[index] >= first_frame) {
        continue;
      }
      if (best_ltr < 0 || ltr_slot_frame_index[index] > best_frame) {
        best_ltr = index;
        best_frame = ltr_slot_frame_index[index];
      }
    }
    if (best_ltr < 0) {
      BOOST_LOG(warning) << "QSV: no long-term reference older than frame " << first_frame
                         << "; recovery needs an IDR";
      return false;
    }

    // Loss feedback arrives after newer frames were already submitted, and
    // those can depend transitively on the loss. Everything from the reported
    // range through the newest submission is dropped.
    const auto effective_last_frame = std::max(last_frame, last_submitted_frame_index);
    for (int index = 0; index < effective_ltr_slots; ++index) {
      if (ltr_slots_valid[index] && ltr_slot_frame_index[index] >= first_frame && ltr_slot_frame_index[index] <= effective_last_frame) {
        ltr_slots_valid[index] = false;
      }
    }

    last_rfi_ltr_index = best_ltr;
    rfi_pending = true;
    BOOST_LOG(info) << "QSV: reference frame invalidation pending, anchor is long-term index "
                    << best_ltr << " (frame " << best_frame << ") for invalidated frames "
                    << first_frame << '-' << effective_last_frame;
    return true;
  }

  bool qsv_d3d11::set_bitrate(int bitrate_kbps) {
    if (!session || bitrate_kbps <= 0) {
      return false;
    }
    if (requested_param.mfx.RateControlMethod == MFX_RATECONTROL_CQP) {
      // Constant QP has no bitrate to move.
      return false;
    }

    // MFXVideoENCODE_Reset expects every cached frame to have been retrieved;
    // a reset with output still in flight may insert an IDR on its own.
    {
      std::unique_lock lock(state_mutex);
      if (output_fatal) {
        return false;
      }
      state_cv.wait_for(lock, driver_wait_budget(current_config.framerate) * 4, [&]() {
        return output_fatal || in_flight_tasks.empty();
      });
      if (output_fatal || !in_flight_tasks.empty()) {
        BOOST_LOG(warning) << "QSV: bitrate change skipped, encoded output is still in flight";
        return false;
      }
    }

    const auto previous = requested_param.mfx;
    const auto previous_window_kbps = coding_option3.WinBRCMaxAvgKbps;
    const int window_kbps = coding_option3.WinBRCMaxAvgKbps > 0 ?
                              coding_option3.WinBRCMaxAvgKbps * std::max<int>(1, previous.BRCParamMultiplier) :
                              0;
    const int largest_kbps = std::max(bitrate_kbps, window_kbps);
    const int multiplier = (largest_kbps + MFX_BRC_FIELD_MAX - 1) / MFX_BRC_FIELD_MAX;
    const int divisor = std::max(1, multiplier);
    const auto scale = [divisor](int kbps) {
      return static_cast<mfxU16>(std::clamp((kbps + divisor - 1) / divisor, 1, MFX_BRC_FIELD_MAX));
    };

    requested_param.mfx.BRCParamMultiplier = multiplier > 1 ? static_cast<mfxU16>(multiplier) : 0;
    requested_param.mfx.TargetKbps = scale(bitrate_kbps);
    requested_param.mfx.MaxKbps = scale(bitrate_kbps);
    if (window_kbps > 0) {
      coding_option3.WinBRCMaxAvgKbps = scale(window_kbps);
    }

    mfxExtEncoderResetOption reset_option {};
    reset_option.Header.BufferId = MFX_EXTBUFF_ENCODER_RESET_OPTION;
    reset_option.Header.BufferSz = sizeof(reset_option);
    // A bitrate change must not restart the sequence: a new IDR here would be
    // a visible hitch on every bandwidth adjustment.
    reset_option.StartNewSequence = MFX_CODINGOPTION_OFF;

    auto reset_buffers = ext_buffers;
    reset_buffers.push_back(reinterpret_cast<mfxExtBuffer *>(&reset_option));
    requested_param.ExtParam = reset_buffers.data();
    requested_param.NumExtParam = static_cast<mfxU16>(reset_buffers.size());

    const auto status = MFXVideoENCODE_Reset(session, &requested_param);

    // Restore the buffer list the read-back contract compares against.
    requested_param.ExtParam = ext_buffers.data();
    requested_param.NumExtParam = static_cast<mfxU16>(ext_buffers.size());

    if (status != MFX_ERR_NONE) {
      BOOST_LOG(warning) << "QSV: MFXVideoENCODE_Reset for a bitrate change returned status "
                         << static_cast<int>(status) << "; keeping the previous bitrate";
      requested_param.mfx = previous;
      coding_option3.WinBRCMaxAvgKbps = previous_window_kbps;
      return false;
    }

    // The read-back contract holds after a reset too.
    readback_param_t actual(
      codec_uses_coding_option(video_format),
      codec_uses_video_signal_info(video_format)
    );
    if (MFXVideoENCODE_GetVideoParam(session, &actual.param) != MFX_ERR_NONE || !verify_requested_parameters(actual.param, "reset")) {
      BOOST_LOG(error) << "QSV: the runtime did not honour the bitrate change; failing the session";
      {
        std::lock_guard lock(state_mutex);
        output_fatal = true;
      }
      state_cv.notify_all();
      return false;
    }

    BOOST_LOG(info) << "QSV: bitrate changed to " << bitrate_kbps << " kbps";
    return true;
  }

  bool qsv_d3d11::set_hdr_metadata(const std::optional<qsv_hdr_metadata> &metadata) {
    if (!session) {
      return false;
    }
    // mfxstructures.h documents both payload buffers for HEVC and AV1 only.
    if (video_format == 0) {
      return false;
    }

    std::lock_guard lock(state_mutex);
    if (!metadata) {
      mastering_display.InsertPayloadToggle = MFX_PAYLOAD_OFF;
      content_light_level.InsertPayloadToggle = MFX_PAYLOAD_OFF;
      hdr_metadata_valid = false;
      hdr_metadata_pending = false;
      return true;
    }

    mastering_display.InsertPayloadToggle = MFX_PAYLOAD_IDR;
    for (int index = 0; index < 3; ++index) {
      mastering_display.DisplayPrimariesX[index] = metadata->displayPrimaries[index].x;
      mastering_display.DisplayPrimariesY[index] = metadata->displayPrimaries[index].y;
    }
    mastering_display.WhitePointX = metadata->whitePoint.x;
    mastering_display.WhitePointY = metadata->whitePoint.y;
    // MaxDisplayMasteringLuminance is in candela per square metre, the minimum
    // in 1/10000th of one - exactly the units qsv_hdr_metadata carries.
    mastering_display.MaxDisplayMasteringLuminance = metadata->maxDisplayLuminance;
    mastering_display.MinDisplayMasteringLuminance = metadata->minDisplayLuminance;

    content_light_level.InsertPayloadToggle = MFX_PAYLOAD_IDR;
    content_light_level.MaxContentLightLevel = metadata->maxContentLightLevel;
    content_light_level.MaxPicAverageLightLevel = metadata->maxFrameAverageLightLevel;

    hdr_metadata_valid = true;
    hdr_metadata_pending = true;
    BOOST_LOG(info) << "QSV: HDR metadata set (max mastering luminance "
                    << metadata->maxDisplayLuminance << " nits)";
    return true;
  }

  void *qsv_d3d11::get_input_texture() {
    std::lock_guard lock(state_mutex);
    const auto index = prepared_input_surface_slot.value_or(0);
    return input_surface_ring[index].texture.Get();
  }

  ID3D11Texture2D *qsv_d3d11::acquire_input_texture_for_render() {
    std::unique_lock lock(state_mutex);
    if (prepared_input_surface_slot) {
      return input_surface_ring[*prepared_input_surface_slot].texture.Get();
    }

    auto slot = find_free_input_slot_locked();
    if (!slot && !output_fatal) {
      // The runtime drops mfxFrameData::Locked asynchronously, so a slot that
      // is still busy now is very likely free within a frame period.
      state_cv.wait_for(lock, driver_wait_budget(current_config.framerate), [&]() {
        reclaim_released_input_slots_locked();
        return output_fatal || find_free_input_slot_locked().has_value();
      });
      slot = find_free_input_slot_locked();
    }
    if (!slot || output_fatal) {
      BOOST_LOG(error) << "QSV: no free input surface after a bounded wait";
      return nullptr;
    }

    lifecycle::reserve_slot(input_surface_ring[*slot]);
    prepared_input_surface_slot = *slot;
    last_rendered_input_surface_slot = *slot;
    next_input_surface_slot = (*slot + 1) % active_input_surface_count;
    return input_surface_ring[*slot].texture.Get();
  }

  void qsv_d3d11::cancel_input_texture_for_render() {
    std::lock_guard lock(state_mutex);
    if (!prepared_input_surface_slot) {
      return;
    }
    auto &slot = input_surface_ring[*prepared_input_surface_slot];
    if (slot.state == lifecycle::input_surface_state_e::reserved) {
      lifecycle::on_surface_released(slot, slot.generation);
    }
    prepared_input_surface_slot.reset();
    state_cv.notify_all();
  }

  bool qsv_d3d11::ensure_input_surface_count(std::size_t count) {
    count = std::min(count, input_surface_ring.size());
    for (std::size_t index = 0; index < count; ++index) {
      auto &slot = input_surface_ring[index];
      if (!slot.texture) {
        slot.texture = create_input_surface_texture();
        if (!slot.texture) {
          return false;
        }
      }
      slot.surface = {};
      slot.surface.Info = requested_param.mfx.FrameInfo;
      slot.handle_pair.first = static_cast<mfxHDL>(slot.texture.Get());
      // Each slot owns a standalone texture, so the subresource is always 0.
      slot.handle_pair.second = nullptr;
      slot.surface.Data.MemId = static_cast<mfxMemId>(&slot.handle_pair);
      slot.state = lifecycle::input_surface_state_e::free;
      slot.frame_index = 0;
    }
    return true;
  }

  Microsoft::WRL::ComPtr<ID3D11Texture2D> qsv_d3d11::create_input_surface_texture() {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    const auto hr = device->CreateTexture2D(&input_surface_desc, nullptr, texture.GetAddressOf());
    if (FAILED(hr) || !texture) {
      last_error_string = "failed to create an input surface texture";
      BOOST_LOG(error) << "QSV: failed to create a " << input_surface_desc.Width << 'x'
                       << input_surface_desc.Height << " input surface texture, HRESULT 0x"
                       << util::hex(hr).to_string_view();
      return nullptr;
    }
    return texture;
  }

  bool qsv_d3d11::allocate_input_surfaces() {
    const auto &frame_info = requested_param.mfx.FrameInfo;
    const auto format = dxgi_format_from_fourcc(frame_info.FourCC);
    if (format == DXGI_FORMAT_UNKNOWN) {
      last_error_string = "no D3D11 format for the requested input FourCC";
      BOOST_LOG(error) << "QSV: no D3D11 texture format for FourCC 0x" << std::hex
                       << frame_info.FourCC << std::dec;
      return false;
    }

    input_surface_desc = {};
    // The aligned size, not the visible one: oneVPL reads the full surface and
    // takes the visible rectangle from CropW/CropH.
    input_surface_desc.Width = frame_info.Width;
    input_surface_desc.Height = frame_info.Height;
    input_surface_desc.MipLevels = 1;
    input_surface_desc.ArraySize = 1;
    input_surface_desc.Format = format;
    input_surface_desc.SampleDesc.Count = 1;
    input_surface_desc.Usage = D3D11_USAGE_DEFAULT;
    // The converter renders directly into these textures, and the QSV encoder
    // requires its input to be bindable as a render target - display_vram sets
    // the same flag on the frames context of the FFmpeg QSV path.
    input_surface_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    std::size_t surface_count = 4;
    mfxFrameAllocRequest request {};
    const auto status = MFXVideoENCODE_QueryIOSurf(session, &requested_param, &request);
    if (status == MFX_ERR_NONE && request.NumFrameSuggested > 0) {
      // What the runtime asks for plus one, so a surface is free for the
      // converter while the encoder holds its full working set.
      surface_count = static_cast<std::size_t>(request.NumFrameSuggested) + 1u;
    } else if (status != MFX_ERR_NONE) {
      BOOST_LOG(warning) << "QSV: MFXVideoENCODE_QueryIOSurf returned status "
                         << static_cast<int>(status) << "; using " << surface_count
                         << " input surfaces";
    }
    active_input_surface_count = std::clamp(surface_count, std::size_t {4}, INPUT_SURFACE_RING_SIZE);

    for (auto &slot : input_surface_ring) {
      slot.texture.Reset();
      slot.surface = {};
      slot.handle_pair = {};
      slot.state = lifecycle::input_surface_state_e::free;
      slot.frame_index = 0;
    }
    next_input_surface_slot = 0;
    prepared_input_surface_slot.reset();
    last_rendered_input_surface_slot.reset();

    if (!ensure_input_surface_count(active_input_surface_count)) {
      return false;
    }
    BOOST_LOG(debug) << "QSV: allocated " << active_input_surface_count << " input surfaces of "
                     << input_surface_desc.Width << 'x' << input_surface_desc.Height;
    return true;
  }

  bool qsv_d3d11::allocate_output_tasks(const mfxVideoParam &actual) {
    const auto multiplier = std::max<mfxU32>(1, actual.mfx.BRCParamMultiplier);
    std::size_t buffer_bytes = static_cast<std::size_t>(actual.mfx.BufferSizeInKB) * multiplier * 1000u;
    // BufferSizeInKB is only meaningful for the bitrate-driven methods; the
    // constant-QP and constant-quality ones can leave it at zero, and an IDR
    // that outgrows its buffer answers MFX_ERR_NOT_ENOUGH_BUFFER, which fails
    // the session closed. The floor therefore scales with the frame.
    const auto frame_floor = static_cast<std::size_t>(std::max(1, encode_width)) *
                             static_cast<std::size_t>(std::max(1, encode_height)) / 2u;
    buffer_bytes = std::max({buffer_bytes, MINIMUM_BITSTREAM_BYTES, frame_floor});

    // One buffer per pipelined operation plus two, so a submission is never
    // blocked purely because the pump has not retired the oldest sync point.
    const std::size_t task_count = std::clamp<std::size_t>(
      static_cast<std::size_t>(actual.AsyncDepth) + 2u,
      4u,
      16u
    );

    std::lock_guard lock(state_mutex);
    in_flight_tasks.clear();
    output_tasks.clear();
    output_tasks.resize(task_count);
    for (auto &task : output_tasks) {
      task.buffer.assign(buffer_bytes, 0);
      task.bitstream = {};
      task.bitstream.Data = task.buffer.data();
      task.bitstream.MaxLength = static_cast<mfxU32>(task.buffer.size());
    }
    BOOST_LOG(debug) << "QSV: allocated " << task_count << " bitstream buffers of "
                     << (buffer_bytes / 1024u) << " KiB";
    return true;
  }

  void qsv_d3d11::output_pump(std::stop_token stop_token) noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    try {
      while (!stop_token.stop_requested()) {
        std::size_t task_index = 0;
        {
          std::unique_lock lock(state_mutex);
          state_cv.wait(lock, [&]() {
            return stop_token.stop_requested() || output_fatal || !in_flight_tasks.empty();
          });
          if (stop_token.stop_requested() || output_fatal) {
            break;
          }
          task_index = in_flight_tasks.front();
          in_flight_tasks.pop_front();
        }

        auto &task = output_tasks[task_index];
        const auto status = MFXVideoCORE_SyncOperation(session, task.sync_point, SYNC_OPERATION_TIMEOUT_MS);
        if (stop_token.stop_requested()) {
          break;
        }

        if (status == MFX_WRN_IN_EXECUTION) {
          bool give_up = false;
          {
            std::lock_guard lock(state_mutex);
            in_flight_tasks.push_front(task_index);
            if (++consecutive_sync_timeouts >= MAX_CONSECUTIVE_SYNC_TIMEOUTS) {
              BOOST_LOG(error) << "QSV: no encoded output for "
                               << (MAX_CONSECUTIVE_SYNC_TIMEOUTS * SYNC_OPERATION_TIMEOUT_MS)
                               << " ms; the native session is stalled";
              output_fatal = true;
              give_up = true;
            }
          }
          if (give_up) {
            state_cv.notify_all();
            break;
          }
          continue;
        }

        if (status != MFX_ERR_NONE) {
          {
            std::lock_guard lock(state_mutex);
            task.claimed = false;
            task.sync_point = nullptr;
          }
          handle_failed_status(status, "MFXVideoCORE_SyncOperation");
          break;
        }

        // Extracted outside state_mutex: an IDR bitstream is multiple megabytes
        // and encode_frame takes the same mutex as its first action.
        qsv_encoded_frame frame;
        frame.frame_index = task.frame_index;
        frame.idr = (task.bitstream.FrameType & MFX_FRAMETYPE_IDR) != 0;
        frame.after_ref_frame_invalidation = task.after_ref_frame_invalidation;
        if (task.bitstream.DataLength > 0) {
          const auto *begin = task.bitstream.Data + task.bitstream.DataOffset;
          frame.data.assign(begin, begin + task.bitstream.DataLength);
        }

        // A recovery frame that predicted from something other than the
        // requested anchor is indistinguishable from a working recovery until
        // the client shows the corruption, so it is checked here.
        bool anchor_mismatch = false;
        if (task.expects_ltr_anchor) {
          const auto &used = task.encoded_info.UsedRefListL0[0];
          anchor_mismatch = used.FrameOrder != static_cast<mfxU32>(task.expected_anchor_frame);
          if (anchor_mismatch) {
            BOOST_LOG(error) << "QSV: recovery frame " << task.frame_index
                             << " referenced frame " << used.FrameOrder << " instead of the requested anchor "
                             << task.expected_anchor_frame << " (long-term index "
                             << task.expected_anchor_ltr_index << ')';
          }
        }

        {
          std::lock_guard lock(state_mutex);
          if (anchor_mismatch) {
            // Stop offering RFI: invalidate_ref_frames now answers false and
            // the caller recovers with an IDR instead.
            rfi_enabled = false;
            rfi_pending = false;
            ltr_slots_valid.fill(false);
            frame.after_ref_frame_invalidation = false;
          }
          task.expects_ltr_anchor = false;
          task.after_ref_frame_invalidation = false;
          task.bitstream.ExtParam = nullptr;
          task.bitstream.NumExtParam = 0;
          consecutive_sync_timeouts = 0;
          task.bitstream.DataOffset = 0;
          task.bitstream.DataLength = 0;
          task.bitstream.FrameType = 0;
          task.sync_point = nullptr;
          task.claimed = false;

          if (frame.data.empty()) {
            if (++consecutive_empty_outputs >= MAX_CONSECUTIVE_EMPTY_OUTPUTS) {
              BOOST_LOG(error) << "QSV: the encoder returned " << consecutive_empty_outputs
                               << " empty bitstreams in a row; the native session is unusable";
              output_fatal = true;
            }
          } else {
            consecutive_empty_outputs = 0;
            ++completed_output_count;
            last_completed_frame_index = std::max(last_completed_frame_index, frame.frame_index);
            completed_outputs.emplace_back(std::move(frame));
          }

          reclaim_released_input_slots_locked();
          if (drain_requested && in_flight_tasks.empty()) {
            drain_complete = true;
          }
        }
        state_cv.notify_all();
      }
    } catch (const std::exception &ex) {
      BOOST_LOG(error) << "QSV: output pump failed: " << ex.what();
      {
        std::lock_guard lock(state_mutex);
        output_fatal = true;
      }
      state_cv.notify_all();
    } catch (...) {
      BOOST_LOG(error) << "QSV: output pump failed with an unknown exception";
      {
        std::lock_guard lock(state_mutex);
        output_fatal = true;
      }
      state_cv.notify_all();
    }
  }

  std::unique_ptr<qsv_d3d11> create_qsv_d3d11(ID3D11Device *d3d_device) {
    if (!d3d_device) {
      return nullptr;
    }

    auto &gate = runtime_gate();
    if (!gate.try_begin_initialization()) {
      BOOST_LOG(warning) << "QSV: native encoder initialization refused ("
                         << (gate.is_quarantined() ? "runtime quarantined" : "initialization already in progress")
                         << ')';
      return nullptr;
    }
    // Paired on every exit path, including an allocation failure.
    auto gate_guard = util::fail_guard([&gate]() {
      gate.end_initialization();
    });

    return std::make_unique<qsv_d3d11>(d3d_device);
  }

}  // namespace qsv
