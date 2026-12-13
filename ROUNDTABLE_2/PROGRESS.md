# Roundtable production readiness

December 13, 2026 · [Launch Roundtable](../launch.vbs) · [Dialogue and retake](validation/delivery-b0abc231bde44ab989a7afcca9fb3606/1.mp4) · [Generated shots](validation/delivery-ada1d14d452043969b0c64407ed8d4aa/1.mp4) · [Full August export](validation/delivery-f9b27649527e40a5b496f707c632c818/1.mp4)

**My estimate is roughly 60% toward a dependable production replacement.** The normal Windows launcher now opens the upgraded build. Use working copies for active episodes until full-show edits and portability are proven. The strongest evidence is a reproducible episode export and a shorter edit that survives a script change, a replacement performance, saving and reopening.

## What counts toward the estimate

These are judgment calls based on the workflows demonstrated. A short fixture earns partial credit. Remaining effort can vary considerably, especially for performance and hardware issues.

| Workflow | Estimate / weight | Demonstrated | Remaining proof |
| --- | ---: | --- | --- |
| Script, recording and shot assembly | 20 / 30 | Local transcription, placeholder, inserted same-speaker line, selected retake, saved custom framing and expression, Raw Audio and a finished short export | Revise an entire show in multiple recording sessions with repeated lines and older projects |
| Editing feel and layout | 10 / 20 | Seven imported layouts, separate Characters and Shot Composer, persistent sidebar, faster initial Timeline entry, dock recovery and undo/redo | Measure visible playback and interaction across a long edit, repeated floating panels and physical mixed-DPI displays |
| Video-driven shows | 8 / 15 | Short synthetic SCAIL generation, 48-shot template round trip, two selected segments with transparent video and audio, missing render protection | Run a full episode with newly generated versions, retries, cancellation and visual review |
| Project safety and output | 15 / 20 | Four actual episode copies, complete August delivery, restored autosave and media checks, verified dialogue and title timing | Check ranking, effects, sound, alternative output formats and interrupted edits on production projects |
| Portable installation | 7 / 15 | Two editor-only copies reproduced both short exports byte for byte. A prior August collection verified 234 file hashes | Clean second Windows machine, optional packs without old paths, update and recovery |
| **Total** | **60 / 100** | | |

## Is the upgrade worth continuing?

Yes. The new retake workflow tackles the need to create a second timeline and copy clips back. Tests caught an invisible title, a redo failure and a crash when closing Script Sync. The next milestones should be completing a long revised episode and a video-driven episode, checking real display and audio performance and moving the installation to a second computer. A passing export alone cannot establish that using the editor feels better.

Development now upgrades Roundtable directly. Both the normal Windows editor and the portable package compile all 495 application and library implementation files from the shared source tree, including the UI and entry point. The 42 former build-time adaptations are gone. Run `python ROUNDTABLE_2/tests/source-inventory.py` with or without `--portable` to inspect the configured projects. This counts implementation files, excluding headers, shaders, workers and tests.

See the [acceptance checklist](PARITY.md), [editor guide](EDITOR.md) and [verification notes](VERIFICATION.md). The latter include six differences from legacy test expectations and tests still requiring physical hardware.
