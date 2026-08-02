# Handoff: Nativer Intel-QSV-Encoder (oneVPL) — Meilenstein 1

Stand: 2026-08-02. Branch `feat/qsv-native-encoder`. Tasks 1–13 abgeschlossen,
Task 14 nur zur Hälfte: die Doku steht, die Hardware-Matrix nicht. Danach lief
ein Review über den gesamten Meilenstein; seine Befunde sind eingearbeitet.

Dieses Dokument ist dafür gedacht, die Arbeit in einer frischen Claude-Sitzung
fortzusetzen. Es enthält alles, was nicht schon aus dem Code oder der Git-Historie
hervorgeht.

---

## 1. Worum es geht

Vibepollo (Sunshine/Apollo-Fork) unterstützt Hardware-Encoding auf NVIDIA (nativ,
`src/nvenc/`) und AMD (nativ, `src/amf/`). Intel läuft dagegen bis heute über den
FFmpeg-Wrapper `h264_qsv`/`hevc_qsv`/`av1_qsv` und hat deshalb weder
Reference-Frame-Invalidation noch Intra-Refresh, gehärtetes Lifecycle-Management
oder live gesetzte HDR-Metadaten.

Ziel: ein **nativer oneVPL-Encoder** unter `src/qsv/`, der Intel auf denselben
Funktionsstand hebt. Vorlage ist der AMD-Commit `c5e17b25 feat(amf): add native
AMD AMF encoder (#342)` — wo dieser eine Entscheidung getroffen hat, wird sie
gespiegelt, sofern oneVPL nichts Besseres bietet.

**Die drei maßgeblichen Dokumente:**

| Dokument | Pfad |
|---|---|
| Design-Spec | `docs/superpowers/specs/2026-08-02-intel-qsv-native-encoder-design.md` |
| Implementierungsplan Meilenstein 1 | `docs/superpowers/plans/2026-08-02-qsv-native-encoder-milestone-1.md` |
| Fortschritts-Ledger (git-ignoriert!) | `.superpowers/sdd/2026-08-02-qsv-native-encoder-milestone-1/progress.md` |

Das Ledger liegt unter `.superpowers/`, ist **nicht in Git** und geht bei einem
frischen Clone verloren. Die wesentlichen Inhalte stehen deshalb hier.

---

## 2. Stand der Arbeit

Alle Commits auf `feat/qsv-native-encoder`, neueste zuerst:

```
ab5c3d7f fix(qsv): scale the bitstream buffer floor with the frame size
72535a3a fix(qsv): request only the rate-control fields the selected method honours
c7b020bd fix(web): offer the legacy QSV encoder in the encoder dropdown
e3107431 docs(qsv): record tasks 10 to 14 in the handoff
a4f14237 docs(qsv): document the native encoder settings and legacy rollback
2a07d796 feat(qsv): expose native encoder settings in the web UI
e475286a feat(qsv): add native encoder settings and fix the slowest preset alias
0610b8b8 feat(qsv): register the native encoder and demote the avcodec path to legacy
0d8740e5 feat(qsv): wire the native encoder into the D3D11 display backend
f136ceea docs(qsv): record tasks 8 and 9 in the handoff
faffb003 feat(qsv): add reference-frame invalidation, HDR metadata and dynamic bitrate
f6fd506f feat(qsv): add zero-copy surface pool and asynchronous encode loop
57e2fbc1 fix(qsv): restore GOP read-back rule and give the LUID filter a stable buffer
c21c703c fix(qsv): pin the oneVPL session to its adapter and per-codec buffers
37f3151d feat(qsv): create verified oneVPL sessions with D3D11 handles
3c571e2d feat(qsv): add native encoder config, frame types and interface
af4a65df ci(qsv): run the native QSV lifecycle test on Windows builds
7dd3eebb feat(qsv): add preset mapping, selection policy and intra-refresh interlock
b8d30c7f feat(qsv): bound session rebuilds and make quarantine permanent
88c5c2fe feat(qsv): generation-tag input surface slots against stale releases
c5236b6d docs(qsv): scope formatting to changed files instead of the whole tree
ac481169 feat(qsv): add status classification and bounded submit retry
93757758 docs(qsv): drop the self-referential LTR test and label the task 8 contract test
496d09b4 docs(qsv): add milestone 1 implementation plan
658579c0 docs(qsv): add native Intel QSV encoder design spec
```

| Task | Inhalt | Status |
|---|---|---|
| 1 | Status-Klassifikation, gebundener Retry | ✅ |
| 2 | Surface-Slots mit Generationsmarkierung | ✅ |
| 3 | Quarantäne-Gate, Rebuild-Budget | ✅ |
| 4 | Parameter-Mapping, Auswahlregel, Intra-Refresh-Interlock | ✅ |
| 5 | CI-Schritt für den Standalone-Test | ✅ |
| 6 | Config-, Frame- und Interface-Header | ✅ |
| 7 | oneVPL-Session mit Read-back-Contract | ✅ (2 Fix-Runden) |
| 8 | Surface-Pool und Encode-Loop | ✅ |
| 9 | RFI, HDR-Metadaten, dynamische Bitrate | ✅ |
| 10 | Plattform-Anbindung (`common.h`, `display_vram.cpp`) | ✅ |
| 11 | Encoder-Registrierung in `video.cpp` | ✅ |
| 12 | Config-Schlüssel | ✅ |
| 13 | Web-UI, Lokalisierung, Frontend-Test | ✅ |
| 14 | Doku ✅, Hardware-Matrix ⬜ | ⬛ **offen** |
| — | Review über den gesamten Meilenstein | ✅ (3 Fix-Commits) |

Dateibestand: rund 3.400 Zeilen (`src/qsv/` ≈ 2.900, Standalone-Test 318).

**Was Task 8 und 9 zusätzlich zum Plan entschieden haben:**

- **Externer Frame-Allocator.** Der Plan sagt nur „Textur als `mfxHDLPair`
  einreichen". Das reicht nicht: die Runtime löst `mfxFrameData::MemId`
  ausschließlich über `mfxFrameAllocator::GetHDL` auf. Ohne registrierten
  Allocator ist eine selbst erfundene MemId bedeutungslos. `GetHDL` füllt das
  `mfxHDLPair`, das der D3D11-Core übergibt (dieselbe Form wie FFmpegs
  `qsv_frame_get_hdl`); `Alloc` bedient zusätzlich die internen Frames der
  Runtime, damit sie auf dem gepinnten Adapter landen. `MFX_FOURCC_P8` wird dort
  bewusst nicht unterstützt — das bräuchte einen linearen `ID3D11Buffer`.
- **Slot-Freigabe.** Ein Slot wird erst wiederverwendet, wenn Buchführung *und*
  `mfxFrameData::Locked == 0` *und* kein eingereihter Sync-Point ihn noch nennt.
  `Locked` fällt asynchron; die Zustandsmaschine allein genügt nicht.
- **Input-Texturen** liegen auf der **ausgerichteten** `FrameInfo.Width/Height`,
  nicht auf der sichtbaren Größe, mit
  `BIND_RENDER_TARGET | BIND_SHADER_RESOURCE`. Task 10 muss deshalb mit
  `CropW/CropH` als Viewport rendern.
- **RFI ist zweifach abgesichert:** Query-Modus 1 auf
  `mfxExtAVCRefListCtrl::ApplyLongTermIdx` entscheidet, ob die Runtime explizite
  Long-Term-Indizes überhaupt honoriert; und `mfxExtEncodedFrameInfo` (separat
  geprobt) vergleicht bei jedem Recovery-Frame die tatsächlich benutzte Referenz
  mit der angeforderten. Bei Abweichung wird RFI abgeschaltet, nicht geraten.
- **HDR** hängt an `mfxEncodeCtrl` (IDR-Frames plus der erste Frame nach einer
  Änderung), nicht an `mfxVideoParam` — so braucht ein Live-Wechsel kein Reset.
  Nur HEVC und AV1; für H.264 liefert `set_hdr_metadata` `false`.

**Was das Review gefunden hat** (alles gefixt, `c7b020bd`, `72535a3a`, `ab5c3d7f`):

Vier Befunde derselben Form — der Read-back prüft jedes angeforderte Feld, und
oneVPL gibt null zurück für ein Feld, das der gewählte Rate-Control-Modus
ignoriert. **Ein Feld, das die Runtime ignorieren darf, darf gar nicht erst
angefordert werden.** Das ist dieselbe Fehlerklasse wie `RecoveryPointSEI` in
Task 7 und wird in diesem Projekt zuverlässig wiederkehren.

| Befund | Beleg |
|---|---|
| `TargetKbps`, `QPP` und `ICQQuality` liegen in **einer Union** — ICQ bekam die Bitrate als Qualitätsfaktor (gültig 1–51) | `mfxstructures.h:925-938` |
| `CO3.LowDelayBRC` für alle Modi außer CQP gesetzt, dokumentiert nur für VBR/QVBR/VCM | `:1938-1941` |
| `CO2.MaxFrameSize`/`CO3.MaxFrameSizeI/P` bedingungslos gesetzt, dokumentiert nur VBR-basiert | `:1583` |
| `CO3.WinBRCMaxAvgKbps` bedingungslos gesetzt | `:1777-1780` |

Dazu: `LookAheadDepth` war wirkungslos (greift nur in LA-Modi, keiner war
wählbar — LA und LA-ICQ sind jetzt angeboten); `quicksync_legacy` fehlte im
Encoder-Dropdown, obwohl es nie automatisch geprobt wird; der Bitstream-Puffer
fiel auf feste 2 MiB zurück, wenn die Runtime `BufferSizeInKB = 0` meldet, was
bei CQP/ICQ vorkommt — ein 4K-IDR hätte `MFX_ERR_NOT_ENOUGH_BUFFER` und damit
fail-closed ausgelöst.

**Eine Doku-Korrektur mit Substanz:** Intra-Refresh und LTR schließen sich aus,
aber `resolve_intra_refresh` behält die **LTR** und wirft Intra-Refresh weg. Text
und `configuration.md` behaupteten das Gegenteil. Der native AMD-Encoder löst
denselben Konflikt umgekehrt — das ist Absicht, nicht Inkonsistenz.

Geprüft und in Ordnung befunden: 4:4:4-Pfad (`display_vram` bildet `ayuv`/`y410`
auf dieselben DXGI-Formate ab, die der Encoder allokiert), Slot-Freigabe-
Reihenfolge, Pump- und Teardown-Locking, der Duplikat-Wiederholungspfad,
Drain-Buchführung.

---

## 3. Umgebung — das spart die meiste Zeit

Diese Punkte haben je einen Fehlschlag gekostet und sind jetzt eingerichtet:

**Submodule.** Ursprünglich war *keines* der 23 Submodule initialisiert. Für einen
Windows-Build ohne WebRTC werden gebraucht: `Simple-Web-Server`,
`moonlight-common-c` (**rekursiv** — enthält `enet` und `nanors/deps/simde`),
`libdisplaydevice`, `libvirtualdisplay`, `nanors`, `tray`, `ViGEmClient`, `nvapi`,
`nv-codec-headers`, `glad`, `build-deps`. Ein `--init` ohne `--recursive` lässt
`enet` aus und CMake bricht ab.

**Build.** Konfiguriert liegt `build-qsv/` (lokal über `.git/info/exclude`
ausgeschlossen, damit es nicht committet wird):

```bash
PATH="/c/msys64/ucrt64/bin:/c/Program Files/nodejs:$PATH" \
  cmake -B build-qsv -G Ninja -S . -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_DOCS=OFF -DSUNSHINE_ENABLE_WEBRTC=OFF

PATH="/c/msys64/ucrt64/bin:/c/Program Files/nodejs:$PATH" \
  cmake --build build-qsv --target sunshine -j
```

Baseline steht; inkrementelle Builds dauern Sekunden.

**Standalone-Test** (das einzige C++-Testverfahren, das in CI läuft, weil
`BUILD_TESTS` per Repository-Policy auf `OFF` gezwungen ist):

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" c++ -std=gnu++23 -O2 -pthread \
  -DSUNSHINE_QSV_LIFECYCLE_STANDALONE -I. \
  tests/unit/platform/windows/test_native_qsv_review.cpp \
  -o build/native-qsv-lifecycle-test.exe
PATH="/c/msys64/ucrt64/bin:$PATH" ./build/native-qsv-lifecycle-test.exe; echo "exit=$?"
```

Ohne den `PATH`-Präfix beendet sich der Compiler mit 1 und **ohne jede Ausgabe** —
ein sehr irreführender Fehlschlag.

**Formatierung.** `python scripts/update_clang_format.py` **niemals ausführen**: es
formatiert den gesamten Baum und schreibt u.a. 1.371 Zeilen in `src/amf/amf_d3d11.cpp`
um. Ein Lauf hat 359 fremde Dateien verschmutzt. Stattdessen:

```bash
PATH="/c/msys64/ucrt64/bin:$PATH" clang-format -i <nur die eigenen Dateien>
```

clang-format 22.1.4 ist installiert (`mingw-w64-ucrt-x86_64-clang-tools-extra`) und
meldet auf den QSV-Dateien 0 Abweichungen, ist für diese also kanonisch.

**oneVPL-Header:** `C:/msys64/ucrt64/include/vpl/`, Version 2.16. Feldnamen und
Semantik immer dort nachschlagen, nie aus dem Gedächtnis.

---

## 4. Architektur in Kurzform

`src/qsv/` spiegelt `src/amf/`:

| Datei | Rolle |
|---|---|
| `qsv_lifecycle.h` (252 Z.) | **Die gesamte hardwarefreie Logik.** Header-only, standalone testbar. |
| `qsv_config.h` (78) | `qsv_config`, `qsv_hdr_metadata` |
| `qsv_encoded_frame.h` (36) | `qsv_encoded_frame`, `qsv_encode_result` |
| `qsv_encoder.h` (67) | abstraktes Interface |
| `qsv_d3d11.h` / `.cpp` (133 / 980) | oneVPL-Session, Surface-Pool, Encode-Loop |

**Das tragende Prinzip:** alles, was ohne GPU entscheidbar ist, gehört in
`qsv_lifecycle.h`, weil nur das in CI verifizierbar ist. `qsv_d3d11.cpp` enthält
ausschließlich oneVPL-Aufrufe. Diese Trennung ist der Grund, warum 15 Tests bei
jedem Push laufen, obwohl keine Intel-Hardware in CI existiert.

Bereits in `qsv_lifecycle.h` verfügbar (Namespace `qsv::lifecycle`):
`classify_submit_status`, `submit_with_bounded_retry`, `input_surface_state_t` mit
`reserve_slot`/`on_input_accepted`/`on_surface_released`, `native_runtime_gate_t`,
`rebuild_budget_t` (`maximum_rebuild_attempts = 3`), `target_usage_from_preset`,
`encoder_selection_policy`, `resolve_intra_refresh`.

### Die Verträge, die nicht verhandelbar sind

1. **Read-back.** Jeder gesetzte Parameter wird nach `Query` *und* nach `Init`
   gegengeprüft. Abweichung ⇒ Session scheitert. Es wird nie eine andere
   Konfiguration gestreamt als die angeforderte.
2. **`MFX_ERR_MORE_DATA` heißt „Input konsumiert, Output später"** — die Surface
   darf **nicht** erneut eingereicht werden. Das ist die gefährlichste
   Verwechslung im ganzen Projekt.
3. **Fail-closed.** `quicksync` (nativ) fällt nie automatisch auf
   `quicksync_legacy` (FFmpeg) zurück. Der Legacy-Pfad ist nur explizit wählbar.
4. **Quarantäne ist endgültig.** Ein hängender Treiber kostet den Host den
   nativen QSV-Pfad, nicht seine Lauffähigkeit.

---

## 5. Offene Punkte, die beim Weiterarbeiten zählen

**Weiterhin offen — AV1-Farbraum-Signalisierung.** Task 9 hat das *nicht*
geschlossen. Die 2.16-Header haben schlicht keinen AV1-Puffer, der
Primaries/Transfer/Matrix trägt: `mfxExtAV1BitstreamParam` steuert nur
IVF-Header, `ResolutionParam`/`TileParam`/`Segmentation`/`FilmGrain`/
`ScreenContentTools` tragen keine Farbbeschreibung. Der einzige gangbare Weg
wäre, `mfxExtVideoSignalInfo` auch für AV1 anzuhängen und bei einem ablehnenden
`Query` auf einen Parametersatz ohne den Puffer zurückzufallen — eine Probe, kein
sicherer Weg. Bewusst nicht geraten.

**4:4:4 ist code-seitig durchgängig:** `build_video_param` übersetzt `ayuv`/`y410`
in `MFX_FOURCC_AYUV`/`MFX_FOURCC_Y410`, und `d3d_base_encode_device::init`
(`display_vram.cpp:1445-1455`) bildet dieselben `pix_fmt_e`-Werte auf dieselben
DXGI-Formate ab. Offen bleibt nur, ob der tatsächliche Adapter es kann.

**Weiterhin zurückgestellt** (bewusst, keine Blocker): der Runtime-Gate-Critical-
Section ist wirkungslos; `last_error_string` hat keinen Accessor; `set_bitrate`
überspringt einen Wechsel, statt auf die Pipeline zu warten, wenn nach vier
Frame-Perioden noch Output unterwegs ist.

**Für die Hardware-Verifikation (Task 14):**
- Die Arc B580 steht auf einem **anderen Rechner** als dieser Checkout. Tasks 1–13
  sind reine Code-Arbeit und davon unberührt.
- Die Dispatcher-Filter (`AccelerationMode` + `DeviceLUID`) setzen eine
  API-2.4+-Runtime voraus, die `MFX_IMPLCAPS_DEVICE_ID_EXTENDED` meldet. Sonst
  liefert `MFXCreateSession` `MFX_ERR_NOT_FOUND` und QSV ist nicht verfügbar,
  statt sich an eine beliebige GPU zu binden. Bewusst fail-closed.
- Akzeptiertes Restrisiko: Wählt der Treiber eigenmächtig ein endliches GOP, merkt
  der Verifier das nicht — `GopPicSize = 0` heißt laut Header schlicht „nicht
  spezifiziert". Folgenlos, weil Keyframes über `force_idr` gesteuert werden.

**Zurückgestellte Minor-Befunde:** der Runtime-Gate-Critical-Section ist faktisch
wirkungslos (`end_initialization()` feuert beim Verlassen von `create_qsv_d3d11`,
die eigentliche Session-Init in `create_encoder` läuft außerhalb);
`BitDepthLuma`/`BitDepthChroma` werden `always` verifiziert, obwohl der Header vor
nicht unterstützten Werten warnt; `last_error_string` hat keinen Accessor.

---

## 6. Fehler, die schon gemacht wurden — nicht wiederholen

**Ein Reviewer-Subagent führte `git checkout -- .` aus** und verwarf den gesamten
Working Tree. Kein Verlust, aber seither werden Reviewer ausdrücklich read-only
beauftragt, mit namentlichem Verbot von `git checkout`/`restore`/`reset`/`clean`.

**Eine Header-Behauptung wurde ungeprüft weitergereicht.** Ein Review nannte
`GopPicSize = 0` einen „echten Wunsch nach unbegrenztem GOP" und verlangte, ihn
immer zu verifizieren. Die Struktur-Doku sagt das Gegenteil
(`mfxstructures.h:830-831`: *„A zero value in any of these fields indicates that
the field is not explicitly specified"*, und `:905`: `IdrInterval` ist *undefined*,
solange `GopPicSize` null ist). Die Weitergabe baute exakt den Fehler wieder ein,
den die Runde davor entfernt hatte — einen Read-back-Vergleich, der jede Session
hätte scheitern lassen. **Header-Zitate immer selbst nachschlagen, bevor sie in
eine Fix-Anweisung wandern.**

**Zwei zu strenge Prüfungen wären auf echter Hardware sofort aufgeschlagen:**
`RecoveryPointSEI` wurde gesetzt, ohne Intra-Refresh aber vom Treiber ignoriert und
als 0 zurückgegeben — der Read-back hätte auf dem Standardpfad *immer* fehlgeschlagen.
Und `BRCParamMultiplier` wurde als eigenständiges Feld verglichen, statt als
Produkt mit den Kbps-Werten. Merksatz: eine zu strenge Prüfung ist genauso schädlich
wie keine.

**Ein Test, der nichts prüft, wurde vor Ausführungsbeginn gestrichen.** Der
ursprüngliche Task-9-Test baute die LTR-Slot-Rotation in lokaler Arithmetik nach und
assertete auf die eigene Schleifenvariable.

---

## 7. Arbeitsweise

Tasks 1–7 liefen nach `superpowers:subagent-driven-development`: pro Task ein
frischer Implementer-Subagent, danach ein Review (Spec-Compliance **und** Qualität),
bei Befunden eine Fix-Runde mit eng gefasstem Re-Review, Fortschritt im Ledger.

Tasks 8 und 9 wurden **inline** umgesetzt: die Sitzungsvorgaben untersagen das
Beauftragen von Subagents, solange der Nutzer es nicht ausdrücklich verlangt.
Ohne Review-Runde gilt dafür umso mehr, was Abschnitt 6 sagt — jede
Header-Behauptung wurde vor der Verwendung in `C:/msys64/ucrt64/include/vpl/`
nachgeschlagen, und Build (auch mit `-Werror`) sowie Test wurden nach jeder
Änderung selbst ausgeführt.

Bewährt hat sich:
- Implementer bekommen den per `scripts/task-brief` extrahierten Task-Auszug, nie
  den ganzen Plan.
- Tasks mit vollständigem Code im Plan (1–6) laufen auf dem günstigsten Modell;
  Tasks mit Prosa-Spezifikation (7–9) auf dem stärksten.
- Behauptungen von Subagents über Builds und Tests werden vom Controller selbst
  nachgeprüft, nicht geglaubt. Das hat mehrfach etwas zutage gefördert.

---

## 8. Nächster Schritt

**Task 14, Schritt 2 — die Hardware-Matrix auf der Arc/Xe2-Karte.** Der Code ist
vollständig und reviewt: `encoder = quicksync` wählt den nativen Encoder,
`quicksync_legacy` ist der ausdrückliche Rollback. Nichts davon lief bisher auf
Intel-Hardware — kein einziger Frame. Die Matrix steht in Task 14 des Plans.

Reihenfolge, die den ersten Lauf am schnellsten aussagekräftig macht: erst
H.264 SDR mit **Standardeinstellungen** (Rate Control auf `auto`, alle neuen
Knöpfe unangetastet) — das ist der Pfad, den das Review als einzigen als sauber
bestätigt hat. Erst wenn der steht, die Rate-Control-Modi einzeln durchgehen.

Was beim ersten Lauf zuerst zu prüfen ist, weil es hier nicht verifizierbar war:

1. **Der externe Frame-Allocator.** Fragt die Runtime überhaupt interne Frames an,
   und ist `D3D11_BIND_DECODER` das richtige Bind-Flag für die NV12/P010-Texturen,
   die sie dann bekommt? Symptom bei Fehler: `MFXVideoENCODE_Init` scheitert oder
   die Session liefert nur schwarze Frames.
2. **Die Dispatcher-Filter** (`AccelerationMode` + `DeviceLUID`) brauchen eine
   API-2.4+-Runtime mit `MFX_IMPLCAPS_DEVICE_ID_EXTENDED`. Sonst gibt es
   `MFX_ERR_NOT_FOUND` statt einer Session — bewusst fail-closed.
3. **Der Read-back-Contract** ist streng. Jeder Parameter, den der Treiber
   stillschweigend korrigiert, lässt die Session scheitern, mit genauer Angabe im
   Log (`QSV: the runtime did not honour the requested configuration at ...`).
   Genau dafür ist er da — aber der erste Lauf auf echter Hardware wird
   wahrscheinlich ein oder zwei zu strenge Vergleiche zutage fördern.
4. **RFI** meldet sich selbst ab, wenn `mfxExtEncodedFrameInfo` eine andere
   Referenz zurückgibt als angefordert. Im Log steht dann `QSV: recovery frame N
   referenced frame X instead of the requested anchor Y`.
