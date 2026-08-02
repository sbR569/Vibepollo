# Nativer Intel-QSV-Encoder (oneVPL)

Datum: 2026-08-02
Status: Entwurf, zur Umsetzung freigegeben

## Ziel

Intel-GPUs erhalten denselben Funktionsumfang wie AMD und NVIDIA. Der bestehende
FFmpeg-basierte `quicksync`-Pfad wird durch einen nativen oneVPL-Encoder ersetzt,
der Reference-Frame-Invalidation, Intra-Refresh, dynamische Bitrate, HDR-Metadaten
und gehärtetes Lifecycle-Management bietet — die Fähigkeiten, die der avcodec-Pfad
prinzipiell nicht erreichen kann.

Vorlage ist `c5e17b25 feat(amf): add native AMD AMF encoder (#342)`. Wo die
AMD-Implementierung eine Entscheidung getroffen hat, wird sie hier gespiegelt,
sofern oneVPL nichts Besseres anbietet.

## Ausgangslage

`quicksync` (`src/video.cpp:1596`) ist heute ein reiner avcodec-Pfad über
`h264_qsv` / `hevc_qsv` / `av1_qsv` mit drei Config-Optionen (`qsv_preset`,
`qsv_coder`, `qsv_slow_hevc`) und den Flags
`PARALLEL_ENCODING | CBR_WITH_VBR | RELAXED_COMPLIANCE | NO_RC_BUF_LIMIT | YUV444_SUPPORT`.

Es fehlen gegenüber `amdvce` und `nvenc`: `REF_FRAMES_INVALIDATION`,
`ASYNC_TEARDOWN`, Intra-Refresh, live gesetzte HDR-Metadaten und dynamische
Bitrate ohne Neuaufbau.

oneVPL 2.16 liegt als Build-Dependency vor (`mingw-w64-*-onevpl`), FFmpeg linkt
`vpl` auf Windows bereits (`cmake/dependencies/ffmpeg.cmake:10`). Die
Header-Referenzen in diesem Dokument beziehen sich auf
`C:/msys64/ucrt64/include/vpl/mfxstructures.h`.

## Umfang

Enthalten: H.264, HEVC und AV1, SDR und HDR, YUV 4:2:0 und 4:4:4, RFI,
Intra-Refresh, dynamische Bitrate, `REMOTE_GAMING`-Scenario-Hint,
Bitraten-Bändigung, MTU-Slicing, Partial Bitstream Output, Hyper Encode.

Nicht enthalten: `mfxExtDirtyRect`. Im Capture-Pfad existiert kein
Dirty-Rect-Plumbing, und der primäre Pfad ist WGC, das anders als DXGI Desktop
Duplication keine Dirty Rects liefert. Das wäre ein Capture-Projekt, kein
Encoder-Feature.

Nicht enthalten: alles hinter `ONEVPL_EXPERIMENTAL`
(`mfxExtTuneEncodeQuality` mit PSNR/SSIM/VMAF-Tuning, `mfxExtAIEncCtrl`,
`mfxExtEncodeStats`). Kandidaten für später, sobald sie stabil sind.

## Architektur

### Neue Dateien

Spiegelbild von `src/amf/`:

| Datei | Rolle | AMD-Vorlage |
|---|---|---|
| `src/qsv/qsv_config.h` | Config-Struct, HDR-Metadaten | `amf_config.h` |
| `src/qsv/qsv_encoder.h` | abstraktes Encoder-Interface | `amf_encoder.h` |
| `src/qsv/qsv_encoded_frame.h` | Encode-Ergebnis | `amf_encoded_frame.h` |
| `src/qsv/qsv_d3d11.{h,cpp}` | oneVPL-Session, Surface-Pool, Encode-Loop | `amf_d3d11.*` |
| `src/qsv/qsv_lifecycle.h` | Watchdog, Quarantäne, Rebuild | `amf_lifecycle.h` |

Das Interface in `qsv_encoder.h` folgt `amf::amf_encoder` (`src/amf/amf_encoder.h`):
`create_encoder`, `destroy_encoder`, `encode_frame`, `drain_output`,
`has_output_due`, `has_completed_output`, `begin_drain`, `invalidate_ref_frames`,
`set_bitrate`, `set_hdr_metadata`, `get_input_texture`.

`has_retained_preanalysis_tail()` entfällt — das ist ein AMF-PreAnalysis-Spezifikum.
Das oneVPL-Pendant ist die reguläre `MFX_ERR_MORE_DATA`-Semantik und wird über
`has_output_due()` abgedeckt.

### Anbindung an den bestehenden Baum

Vier lokalisierte Eingriffe, jeweils analog zur AMF-Variante:

1. `encoder_platform_formats_qsv` in `src/video.h:150` (Subclass wie
   `encoder_platform_formats_amf`, ~14 Zeilen).
2. `platf::qsv_encode_device_t` in `src/platform/common.h:469` und
   `make_qsv_encode_device()` bei `src/platform/common.h:568`.
3. `display_vram_t::make_qsv_encode_device()` in
   `src/platform/windows/display_vram.cpp:3183`. Dieser Pfad bleibt frei von
   Treiberaufrufen — die Geräteerstellung gehört dem Watchdog der Video-Schicht,
   exakt wie im AMF-Kommentar bei `display_vram.cpp:3185` festgehalten.
4. `qsv_encode_session_t` und `make_qsv_encode_session()` in `src/video.cpp:1184`
   bzw. `:3795`, plus Dispatch bei `src/video.cpp:3968` und `:5006`.

### Encoder-Registrierung und Rollback

`quicksync` wird der native Encoder. Der heutige avcodec-Block wird unverändert zu
`quicksync_legacy`.

Die Rollback-Regeln sind die von `amdvce` / `amdvce_legacy`:

- `quicksync_legacy` erscheint im Encoder-Dropdown und in der Doku.
- Automatisches Probing wählt `quicksync_legacy` **nie**.
- Eine explizite `quicksync`-Wahl schlägt bei Feature-, Initialisierungs- oder
  Laufzeitfehlern fehl, statt die Implementierung hinter dem Rücken des Nutzers
  zu wechseln.

Encoder-Flags des nativen Pfads:
`PARALLEL_ENCODING | REF_FRAMES_INVALIDATION | YUV444_SUPPORT | ASYNC_TEARDOWN`.

## Design-Contracts

### Read-back

Bei AMF war „jede Property setzen und zurücklesen" Handarbeit. oneVPL hat das
eingebaut: `MFXVideoENCODE_Query` liefert die vom Treiber korrigierten Parameter
zurück. Weicht die Rückgabe von der Anforderung ab, schlägt die Encoder-Erzeugung
fehl. Es wird nie eine andere Konfiguration gestreamt als die angeforderte.

Verifikation erfolgt zweimal mit derselben Vergleichsfunktion: nach `Query` und
nach `Init` über `MFXVideoENCODE_GetVideoParam`. Ein Parameter, der zwischen Init
und Betrieb driftet, ist ein Fehler, kein Hinweis.

### Status-Mapping

Das Pendant zur AMF-Retry-Regel. Nur diese Zuordnung gilt:

| oneVPL-Status | Bedeutung | Reaktion |
|---|---|---|
| `MFX_ERR_MORE_DATA` | Input konsumiert, Output später (≙ `AMF_NEED_MORE_INPUT`) | Surface **nicht** erneut einreichen |
| `MFX_WRN_DEVICE_BUSY` | Treiber voll (≙ `AMF_INPUT_FULL`) | gebundener Retry |
| `MFX_ERR_GPU_HANG`, `MFX_ERR_DEVICE_FAILED` | TDR | Session-Rebuild |
| `MFX_WRN_INCOMPATIBLE_VIDEO_PARAM` | Treiber hat korrigiert | fail-closed |
| `MFX_ERR_UNDEFINED_BEHAVIOR`, `MFX_ERR_MEMORY_ALLOC` | unrettbar | Quarantäne |

Das erneute Einreichen einer Surface nach `MFX_ERR_MORE_DATA` ist der Fehler, den
die AMD-Implementierung ausdrücklich als Fallstrick dokumentiert hat. Er gilt hier
genauso.

### Begrenzung und Quarantäne

Surface-Pool, Submit-Retries, Teardown-Fence und Destruction-Watchdog sind
einzeln begrenzt. Ein hängender Treiber stellt nativen QSV für die Lebenszeit des
Hosts unter Quarantäne, statt den Prozess zu blockieren. Solange die Quarantäne
gilt, bleibt der Encoder fail-closed.

Laufzeit-Fatals (TDR, anhaltender Backpressure, Output-Stillstand) bauen dieselbe
native Session neu auf, begrenzt auf drei Versuche.

Input-Surface-Reservierungen werden generationsmarkiert, damit ein verzögerter
Release-Callback keine Surface recycelt, die die Encode-Engine noch liest. Das ist
die AMD-Lösung für dasselbe Problem und gilt bei oneVPL gleichermaßen, weil
`mfxFrameSurface1.Data.Locked` asynchron fällt.

### Zero-Copy

Die vorhandene D3D11-Textur aus `display_vram` wird als `mfxFrameSurface1` mit
`mfxHDLPair` eingereicht. Kein Kopieren, kein VPP-Zwischenschritt. Die
oneVPL-Session bindet das D3D11-Device über `MFXVideoCORE_SetHandle` mit
`MFX_HANDLE_D3D11_DEVICE`.

### Nebenläufigkeit

`MFXVideoENCODE_EncodeFrameAsync` plus `MFXVideoCORE_SyncOperation`.
Bitstream-Extraktion und Pool-Allokation laufen außerhalb des Encoder-State-Locks,
die Output-Pumpe wartet unterbrechbar statt in festen Quanten zu schlafen — beides
Konsequenzen aus den AMD-Contracts.

## Feature-Umsetzung

| Feature | oneVPL-Mechanismus | Header-Beleg |
|---|---|---|
| RFI | `mfxExtAVCRefListCtrl.RejectedRefList` + `LongTermRefList` per Frame über `mfxEncodeCtrl`; `mfxExtEncodedFrameInfo` bestätigt die tatsächlich benutzte Referenz | `:3091-3098`, `:4302-4306`, `:2150` |
| Intra-Refresh | `CO2.IntRefType` (`MFX_REFRESH_VERTICAL`/`HORIZONTAL`/`SLICE`), `IntRefCycleSize`, `IntRefQPDelta`, `CO3.IntRefCycleDist` | `:1539-1580`, `:1800` |
| HDR live | `mfxExtMasteringDisplayColourVolume` + `mfxExtContentLightLevelInfo`, `InsertPayloadToggle` pro Frame | `:3186-3251` |
| Dyn. Bitrate | `MFXVideoENCODE_Reset` + `mfxExtEncoderResetOption.StartNewSequence` | `:3340-3396` |
| YUV 4:4:4 | `CO3.TargetChromaFormatPlus1` + Profile: HEVC `rext`, AV1 `high`, H.264 `high_444p` | `:1921-1925` |
| AV1 | `MFX_CODEC_AV1`, `mfxExtAV1ScreenContentTools` (Palette, IntraBC) | `:1087`, `:2466` |
| Scenario-Hint | `CO3.ScenarioInfo = MFX_SCENARIO_REMOTE_GAMING`, `CO3.ContentInfo` | `:1731-1749`, `:1868` |
| Bitraten-Bändigung | `CO2.MaxFrameSize`, `CO3.MaxFrameSizeI/P`, `AdaptiveMaxFrameSize`, `WinBRCSize`, `WinBRCMaxAvgKbps` | `:1588`, `:1887-1893`, `:1950`, `:1779-1786` |
| VUI | `mfxExtVideoSignalInfo` — der Colorspace wird explizit signalisiert | `:2084` |

Intra-Refresh folgt `enableIntraRefresh == 1` aus der Client-Konfiguration, wie bei
AMD. Wo der Treiber die angeforderte Kombination ablehnt, scheitert die Session,
statt die Anforderung still zu ignorieren.

## Config-Fläche

Leitlinie von AMD übernommen: nur Optionen, über die ein Nutzer eine begründete
Entscheidung treffen kann. Treiberinterna, die der Encoder korrekt auflöst, werden
nicht exponiert.

### Bestehende Keys, unverändert gültig

| Key | Abbildung im nativen Encoder |
|---|---|
| `qsv_preset` | `TargetUsage` — die vorhandenen Werte `1..7` (`src/config.cpp:393-401`) entsprechen exakt dem oneVPL-Bereich (1 = Qualität, 7 = Speed). Keine Migration nötig. |
| `qsv_coder` | CABAC/CAVLC über `CO.CAVLC` |
| `qsv_slow_hevc` | `LowPower` aus, damit die VME-Pipeline statt VDENC verwendet wird |

### Neue Keys

| Key | Zweck |
|---|---|
| `qsv_rate_control` | `MFX_RATECONTROL_*`: CBR, VBR, QVBR, ICQ, VCM, CQP |
| `qsv_qvbr_quality` | `mfx.QVBRQuality` 1-51, nur bei QVBR wirksam |
| `qsv_lookahead_depth` | `CO2.LookAheadDepth`, 0 = aus |
| `qsv_ltr_frames` | Long-Term-Referenzen für RFI, 0 = aus (Semantik wie `amd_ltr_frames`) |
| `qsv_async_depth` | `mfxVideoParam.AsyncDepth` |
| `qsv_max_frame_size_mode` | Frame-Size-Cap: aus, automatisch aus Bitrate, oder fest |
| `qsv_win_brc` | gleitendes Fenster-Bitratenlimit, 0 = aus |
| `qsv_max_slice_size` | MTU-Slicing, 0 = aus (siehe Meilenstein 2) |
| `qsv_partial_output` | Partial Bitstream Output, aus/Slice/Block (siehe Meilenstein 3) |
| `qsv_hyper_mode` | aus / adaptiv (siehe Meilenstein 4) |

Die drei mit einem Meilenstein markierten Keys (`qsv_max_slice_size`,
`qsv_partial_output`, `qsv_hyper_mode`) entstehen erst mit dem jeweiligen
Meilenstein, nicht schon im Kern.

Jeder neue Key braucht die drei üblichen Stellen: `src/config.{h,cpp}`,
`src_assets/common/assets/web/configs/configSelectOptions.ts` samt Einbindung in
`configs/tabs/encoders/IntelQuickSyncEncoder.vue`, und `en.json`. Nur `en.json`
wird von Hand gepflegt, die übrigen Locales kommen über CrowdIn.

### Nebenbefund

Die UI bietet für `qsv_preset` den Wert `slowest` an
(`configSelectOptions.ts:295`), `preset_from_view` (`src/config.cpp:413-419`) kennt
aber nur `veryslow`. Der Wert fällt still auf `nullopt` zurück. Da dieses Mapping
ohnehin angefasst wird, wird der Fehler dabei behoben — die Optionsliste und der
Parser werden auf denselben Wertesatz gebracht.

## Meilensteine

Die drei Features, die außerhalb von `src/qsv/` wirken, werden nach dem Kern
umgesetzt, damit dieser eigenständig lauffähig bleibt.

**Meilenstein 1 — Encoder-Kern.**
`src/qsv/` vollständig, Anbindung an `video.cpp` / `common.h` / `display_vram.cpp`,
`quicksync_legacy` als Rollback, Config-Fläche ohne die drei Grenzgänger.
H.264/HEVC/AV1, SDR/HDR, 4:2:0 und 4:4:4, RFI, Intra-Refresh, dynamische Bitrate,
Scenario-Hint, Bitraten-Bändigung. Ab hier ist der native Encoder benutzbar.

**Meilenstein 2 — MaxSliceSize.**
`CO2.MaxSliceSize` muss gegen die bestehende Slice- und Paketlogik in
`src/stream.cpp` abgestimmt werden, sonst setzen zwei Stellen widersprüchliche
Slice-Grenzen. Zu klären ist, welche Grenze gewinnt, wenn der Client eine eigene
Slice-Anzahl anfordert.

**Meilenstein 3 — Partial Bitstream Output.**
`mfxExtPartialBitstreamParam` (`:4724-4739`). Größter Latenzhebel, greift aber in
die Output-Pumpe und die Paket-Pipeline ein. `Query` muss die Unterstützung
bestätigen; wo sie fehlt, bleibt das Feature aus, ohne die Session zu gefährden.

**Meilenstein 4 — Hyper Encode.**
`mfxExtHyperModeParam` mit `MFX_HYPERMODE_ADAPTIVE` (`:5058-5071`). Fällt bei
Initialisierungsproblemen von selbst auf Einzel-GPU zurück. Kollidiert potenziell
mit der GPU-Auswahl nach stabiler Identität
(`2176a950 feat(web): select Windows GPUs by stable identity`): Hyper Encode zieht
eine zweite GPU heran, die der Nutzer nicht gewählt hat. Regel: die explizite
GPU-Wahl gewinnt, Hyper Encode wird nur aktiv, wenn der Nutzer es ausdrücklich
einschaltet.

## Verifikation

**Hardwarefrei, in CI.** Ein Standalone-Test analog
`tests/unit/platform/windows/test_native_amf_review.cpp`, der wie dort mit einem
eigenen Define kompiliert und in `.github/workflows/ci-windows.yml` als eigener
Schritt läuft. Er prüft die Contracts, die keine GPU brauchen: Status-Mapping,
Retry-Grenzen, Quarantäne-Übergänge, Generationsmarkierung der Surfaces,
Rebuild-Zähler.

Zu beachten: `BUILD_TESTS` ist per `FORCE` auf `OFF`
(`cmake/prep/options.cmake`), der GoogleTest-Baum wird nicht gebaut. Der Test muss
darum wie die AMD-Vorlage eigenständig kompilierbar sein.

**Auf Hardware (Arc/Xe2).** End-to-End für H.264, HEVC und AV1, jeweils SDR und
HDR, 4:2:0 und 4:4:4; RFI unter provoziertem Paketverlust; dynamische
Bitratenänderung im Betrieb; Rebuild nach ausgelöstem TDR; Verhalten bei
Quarantäne. Für Meilenstein 4 zusätzlich ein Hybrid-Setup mit iGPU und dGPU.

**Frontend.** `tests/frontend/config-field-schema.test.ts` deckt neue Config-Felder
ab, wie es die AMD-Änderung getan hat. `npm run l10n:audit` muss sauber
durchlaufen.

## Risiken

- **Generationsabhängigkeit.** Nicht jede Intel-Generation unterstützt jedes
  Feature. Jede optionale Fähigkeit wird über `Query` erfragt und bei fehlender
  Unterstützung abgeschaltet, statt die Session scheitern zu lassen. Ausgenommen
  sind ausdrücklich vom Nutzer angeforderte Features — die scheitern fail-closed.
- **LowPower/VDENC.** Ein Teil der Optionen ist mit `LowPower = ON` unvereinbar
  (im Header etwa bei `AdaptiveMaxFrameSize` vermerkt, `:1951`). Die
  Unvereinbarkeiten werden vor `Init` geprüft und als Konflikt gemeldet.
- **Umfang.** Meilenstein 1 entspricht größenordnungsmäßig der AMD-Änderung
  (~6.800 Zeilen). Die Meilensteine 2 bis 4 kommen darüber hinaus und berühren
  Code außerhalb des Encoders.
