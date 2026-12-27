# VectorXR — fork with DLSS motion vectors for Frame Generation

Fork of [DienerTech/vectorxr](https://github.com/DienerTech/vectorxr). This file lists **only what differs from the
original**; everything else (features, UI, installer, docs) is upstream's, and the original README is at
<https://github.com/DienerTech/vectorxr#readme>.

Goal: frame generation in DCS World (Direct3D 11, VR) driven by the **motion vectors the game hands to DLSS**, in
place of the NVIDIA optical flow hardware, with fewer artifacts.

Branches are named `temp-port-<upstream version>` (each one is the previous one merged with the official release).
The old `game-motion-vectors` branch is kept as history.

## What the fork adds

1. **`mvcapture`** (`mvcapture/`): a DLL for the game's folder that hooks `NVSDK_NGX_D3D11_EvaluateFeature`, copies
   the DLSS motion vectors (and, optionally, the depth) into shared textures with the jitter, the vector scale and
   the render subrect, and publishes them to the layer. It captures no game image. See `mvcapture/README.md`.
2. **`FLOW_GAME`** (new compute pass, last in the pass enum): uses the captured vectors as the flow field. For each
   cell it picks, by luma match cost, between the game vector (tested at 5 spots) and no motion. The head's own
   movement is already undone, so the vectors carry the content's motion. When vectors are available they override
   the hardware optical flow.
3. **`HOLD_UNTRUSTED`** (synthesis, interpolation only): where the photometric check disagrees (menu, HUD and MFD
   text, where the vector does not describe the pixel), the pixel is held from the nearest real frame instead of
   being moved. Not applied when extrapolating.
4. **Photometric neighbourhood** (synthesis, interpolation only): the photometric check takes the minimum difference
   over the previous pixel and its 4 neighbours, so sub-pixel vector error does not read as disagreement. On by
   default.
5. **OSD**: the Frame Generation row adds " · Using Vectors" while the game's vectors are in use.
6. **A/B switch**: `VECTORXR_FRAMEGEN_GAME_MOTION_WITH_OSD=1` turns the vectors, `HOLD_UNTRUSTED` and the
   neighbourhood on only while the OSD is shown.
7. **Build script**: `scripts/Build-And-Install-Layer.ps1` gains `-ExportDir` (or `VECTORXR_EXPORT_DIR`), which
   copies the built layer DLL and manifest to a folder, and `-SkipTests`.
8. **`mvviewer/`**: a Python viewer for the captured vectors.

The Tauri UI is not changed (only the layer DLL is distributed).

## Using it

1. Build and install the layer: `scripts\Build-And-Install-Layer.ps1 -Configuration Release` (add `-SkipTests` to
   skip the slow tests). Relaunch the VR app and DCS afterwards.
2. Build `mvcapture` (see its README; it needs NVIDIA's NGX headers from <https://github.com/NVIDIA/DLSS>).
3. Copy the DLL to DCS's `bin` folder. As `dxgi.dll` it is a DXGI proxy. If another project already uses
   `dxgi.dll`, rename it to `mvcapture.dll`: the author's `ntc` proxy loads a `mvcapture.dll` placed next to it.
4. Turn DLSS on in DCS and Frame Generation on in VectorXR.

## Environment variables

### Minimum run

**None are required.** With `mvcapture` in the game's folder and DLSS on, the layer uses the game's vectors
automatically, and `HOLD_UNTRUSTED` and the photometric neighbourhood are on by default. Without the DLL the layer
measures the motion as upstream does.

### Optional

Read by the **layer** (the VR app's process):

| Variable | Effect |
| --- | --- |
| `VECTORXR_FRAMEGEN_GAME_MOTION=0` | Do not use the game's vectors, even with the DLL present. |
| `VECTORXR_FRAMEGEN_GAME_MOTION_WITH_OSD=1` | Fork changes live only while the OSD is shown (A/B). |
| `VECTORXR_FRAMEGEN_HOLD_UNTRUSTED=0` | Turn `HOLD_UNTRUSTED` off. |
| `VECTORXR_FRAMEGEN_PHOTOMETRIC_NEIGHBORHOOD=0` | Turn the photometric neighbourhood off. |
| `VECTORXR_FRAMEGEN_CONFIDENCE_FACTORS=1` | Debug view of the confidence factors (red = photometric disagreement). |
| `VECTORXR_FRAMEGEN_GAME_MOTION_ONLY=1` | Without the vectors nothing is generated; real frames are shown as they are. |
| `VECTORXR_FRAMEGEN_GAME_MOTION_FORCE=1` | Experiment: keep the best game vector even where no motion matches better. |
| `VECTORXR_FRAMEGEN_GAME_MOTION_FLIP=1` | Experiment: reverse the vectors' direction. |
| `VECTORXR_FRAMEGEN_GAME_MOTION_SWAP=1` | Experiment: swap the eyes' vector slots. |
| `VECTORXR_FRAMEGEN_GAME_DEPTH=<near>[,<far>]` | Use the shared depth as the view's depth (meters; far omitted or 0 = infinite). Needs the depth export on. |
| `VECTORXR_EXPORT_DIR` | Default for the build script's `-ExportDir`. |

Read by the **game** (`mvcapture`): `VECTORXR_MVCAPTURE=0` turns capture off; `VECTORXR_MVCAPTURE_DEPTH=1` turns the
depth export on (off by default). Set them before the game starts; `setx` only affects processes started afterwards.

## Known limits

* Direct3D 11 DLSS only, and only when the game evaluates DLSS through the NGX core library's exported function.
* `HOLD_UNTRUSTED` and the photometric check do not run in extrapolation, so HUD and MFD text move with the vectors
  there.
* Distant buildings can turn red in the confidence view during fast movement. It also happens with the hardware
  optical flow, so the vectors are not the cause.
* Rotor and sky artifacts in helicopters are an upstream known issue.
* The depth is off: it disagrees with the other eye about half the time, and nothing in the layer compensates the
  DLSS jitter yet.
* The shaders are checked by reading and by C++ compile checks only; the author tests in the game.

## Merging a new upstream release

Create `temp-port-<version>` from the previous branch and merge the release tag into it. Points that need care:

* `README.md` conflicts every time: keep this file (`git checkout --ours README.md`).
* `kFrameGenPassCount` includes `FLOW_GAME`, which stays **last** in the pass enum, in the `_framegen_passes` list of
  `layer/CMakeLists.txt` and in the name list of `layer/tests/framegen_backend_tests.cpp` (before `"source copy"`).
* The fork's three flags (`HoldUntrusted` bit 28, `PhotometricNeighborhood` bit 29, `ConfidenceFactors` bit 30 of
  `options[1]`) reuse bits that upstream uses in single passes (search, refine, filter). They are ORed in by
  `ApplyFrameGenForkFlags` on the synthesis dispatches only, never in the shared base. Check upstream's bit use again
  at each merge; `options.w` is not free in synthesis.
* The texture kind `kGameMotion` is appended after upstream's kinds.
