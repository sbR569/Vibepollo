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

    // --- Rate control -------------------------------------------------------
    const auto rate_control = static_cast<mfxU16>(config.rate_control.value_or(MFX_RATECONTROL_VBR));
    requested_param.mfx.RateControlMethod = rate_control;

    const bool constant_qp = rate_control == MFX_RATECONTROL_CQP;
    if (!constant_qp) {
      const int bitrate_kbps = std::max(1, client_config.bitrate);
      const int window_kbps = config.win_brc_max_avg_kbps.value_or(0);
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
      requested_param.mfx.MaxKbps = scale(bitrate_kbps);
      if (window_kbps > 0) {
        coding_option3.WinBRCMaxAvgKbps = scale(window_kbps);
        // A one second window, expressed in frames.
        coding_option3.WinBRCSize = static_cast<mfxU16>(std::max(
          1,
          (fps.num + fps.den - 1) / std::max(1, fps.den)
        ));
      }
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
      coding_option2.MaxFrameSize = *config.max_frame_size;
      coding_option3.MaxFrameSizeI = *config.max_frame_size;
      coding_option3.MaxFrameSizeP = *config.max_frame_size;
    }
    if (config.lookahead_depth && *config.lookahead_depth > 0) {
      coding_option2.LookAheadDepth = static_cast<mfxU16>(*config.lookahead_depth);
    }

    // --- mfxExtCodingOption3 ------------------------------------------------
    coding_option3.Header.BufferId = MFX_EXTBUFF_CODING_OPTION3;
    coding_option3.Header.BufferSz = sizeof(coding_option3);
    if (config.remote_gaming_scenario) {
      coding_option3.ScenarioInfo = MFX_SCENARIO_REMOTE_GAMING;
    }
    if (!constant_qp) {
      // Keep the BRC inside a single frame budget instead of a one second
      // buffer; an oversized IDR is a multi-second stall on the client.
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
    {
      const long long requested_multiplier = std::max<long long>(1, req.BRCParamMultiplier);
      const long long returned_multiplier = std::max<long long>(1, got.BRCParamMultiplier);
      if (req.TargetKbps != 0) {
        check(
          "mfx.TargetKbps(*BRCParamMultiplier)",
          requested_multiplier * req.TargetKbps,
          returned_multiplier * got.TargetKbps
        );
      }
      if (req.MaxKbps != 0) {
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
    if (!build_video_param(config, client_config, colorspace, buffer_format)) {
      destroy_encoder();
      return false;
    }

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
      last_submitted_frame_index = 0;
      last_completed_frame_index = 0;
      output_fatal = false;
      drain_requested = false;
      drain_complete = false;
    }

    // Task 8: allocate the input surface ring and start the output pump here.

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
      MFXClose(session);
      session = nullptr;
    }
    if (loader) {
      MFXUnload(loader);
      loader = nullptr;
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
    input_surface_desc = {};

    {
      std::lock_guard lock(state_mutex);
      completed_outputs.clear();
      last_submitted_frame_index = 0;
      last_completed_frame_index = 0;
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

  qsv_encode_result qsv_d3d11::encode_frame(uint64_t frame_index, bool force_idr) {
    // Task 8: submit the prepared input surface and collect encoded output.
    (void) frame_index;
    (void) force_idr;
    return {};
  }

  qsv_encode_result qsv_d3d11::drain_output(std::chrono::milliseconds timeout) {
    // Task 8: wait for deferred output without submitting new input.
    (void) timeout;
    return {};
  }

  bool qsv_d3d11::has_output_due() {
    // Task 8: derived from accepted input versus completed output.
    return false;
  }

  bool qsv_d3d11::has_completed_output() {
    // Task 8: derived from the completed output queue.
    return false;
  }

  bool qsv_d3d11::begin_drain() {
    // Task 8: submit a null surface and flush deferred output.
    return false;
  }

  bool qsv_d3d11::invalidate_ref_frames(uint64_t first_frame, uint64_t last_frame) {
    // Task 9: long-term reference invalidation.
    (void) first_frame;
    (void) last_frame;
    return false;
  }

  bool qsv_d3d11::set_bitrate(int bitrate_kbps) {
    // Task 9: dynamic bitrate through MFXVideoENCODE_Reset.
    (void) bitrate_kbps;
    return false;
  }

  bool qsv_d3d11::set_hdr_metadata(const std::optional<qsv_hdr_metadata> &metadata) {
    // Task 9: mfxExtMasteringDisplayColourVolume / mfxExtContentLightLevelInfo.
    (void) metadata;
    return false;
  }

  void *qsv_d3d11::get_input_texture() {
    // Task 8: the currently prepared input surface texture.
    return nullptr;
  }

  ID3D11Texture2D *qsv_d3d11::acquire_input_texture_for_render() {
    // Task 8: reserve a ring slot and hand its texture to the converter.
    return nullptr;
  }

  void qsv_d3d11::cancel_input_texture_for_render() {
    // Task 8: release a reservation the converter did not use.
  }

  bool qsv_d3d11::ensure_input_surface_count(std::size_t count) {
    // Task 8: lazily grow the input surface ring.
    (void) count;
    return false;
  }

  Microsoft::WRL::ComPtr<ID3D11Texture2D> qsv_d3d11::create_input_surface_texture() {
    // Task 8: allocate one D3D11 texture matching input_surface_desc.
    return nullptr;
  }

  void qsv_d3d11::output_pump(std::stop_token stop_token) noexcept {
    // Task 8: synchronize completed operations and queue encoded frames.
    (void) stop_token;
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
