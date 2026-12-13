# Roundtable verification

## Standard Windows build

The [usual launcher](../launch.vbs) started the upgraded Release binary in a disposable profile. GPU initialization, the persistent Script Sync sidebar, separate Characters and Shot Composer actions, Timeline entry, working copy and collection actions and a clean exit passed. Use `cscript //nologo launch.vbs --check-workspace` to repeat this narrow check. No episode was opened. The standard Release SHA-256 is `f7511b80e3084a725217c1082b86fbb86b885a3b4fee7cd4cb790609f526bf39`.

The standard and portable configurations select the same 495 implementation files, including the application entry point and workspace. The regular app retains the existing Windows preferences and project locations. The portable option keeps data beside the executable. Only the standard app was rebuilt in this step. Earlier workflow and export results below belong to the indicated builds.

## Previous portable build

The portable editor now includes **Add new confirmed lines to end**. The focused Script Sync check passed, including selecting only new confirmed lines, blocking duplicates, undo/redo and replacing an added take. The installed and built SHA-256 hashes match at `634b1c06251ad609fc040eacf920eef78e37f0ec49ba657dc91e55e819ee4783`. The full release checks and show renders below were run on the preceding build.

## After consolidation

The [portable editor](Portable/Roundtable%202/Roundtable2.exe) now compiles the same 492 implementation files as the shared engine and UI libraries. The other three files provide the application shell. The 42 source transformations formerly run during configuration have been removed. The installed executable matches the integrated Release build with SHA-256 `a3d652c18b8a578c292039caa39c2bf3d86ecdba8900aaeadf4b1686d2aa26b8`.

All ten Studio checks passed. The packaged GPU startup and [two workflow checks](validation/production-581bacd40908406a80727a897773b30f.json) passed. Both the [dialogue edit](validation/delivery-b0abc231bde44ab989a7afcca9fb3606/1.mp4) and [generated-shot sequence](validation/delivery-ada1d14d452043969b0c64407ed8d4aa/1.mp4) have identical SHA-256 hashes to their respective outputs from the previous build. The complete August export and the wider regression runs below were recorded before consolidation.

The 12 files that select different defaults in the original configuration passed a syntax-only check using the original Release project settings. The installed production executable was left in place. Its full build and runtime were not retested. The [verified pre-integration backup](validation/before-integration-20261213-042850.zip) contains 1,385 source, test and build-related files. It excludes project media and installed applications.

## Before source consolidation

The previous portable editor has SHA-256 `4b4425b4f34a74793f8ae8d2afe1faffa65122c2ae0366992822cc48a5eb6930`. The staged executable matched the Release build. All ten Studio checks passed. The targeted [regression results](validation/full-e279fed97981434d9f9a01fd32317518/summary.json) cover project format (22), export planning (7), audio sync (34) and commands (41). An earlier pass also ran Timeline UI (65) and the Comfy panel (19). The historical 94-program results below have not been rerun in full.

The [full August queue export](validation/delivery-f9b27649527e40a5b496f707c632c818/1.mp4) matched the [earlier relocated output](validation/delivery-34cc358d4beb4a67af14407235d1a2b3/1.mp4) byte for byte. SHA-256 was `84748a24e268fa670fb66753356950862c4fd0ef4e90c373ad09653c492db917`. This checks 28,776 frames at 30 fps, covering 959.2 seconds of the pre-existing sequence. It establishes reproducibility on this machine. It does not cover creating or revising an entire episode from scratch.

### Dialogue and generated footage

[Dialogue export](validation/delivery-407c93d137cb4cb8a2379bedc3225a54/1.mp4) · [Motion export](validation/delivery-cfc1ff16324e4805b2ecde49b38d819b/1.mp4) · [Decoded results](validation/production-76059fc6f50c4dafbe4b9a94f0887145.json)

The C++ test drivers automate editing operations using the same engine, serializer and command stack. They set selections, trim points and confirmed matches directly. The installed application opens copies and renders. These are workflow tests, with separate GUI tests for selected controls. There was no full episode edited with a mouse.

- The dialogue test uses Windows speech and local Whisper. It trims the first recording, assembles the show's default shot, places a temporary read, switches Crown to a close-up and changes the expression. The test adds a title and exercises two undo/redo cycles. It saves, reopens, inserts another Kilo line before the existing Kilo line and replaces the retake using the new line number. A duplicate is rejected. A wrong-line replacement after reopening leaves the undo depth untouched. The saved project retains both original recordings under Raw Audio and preserves the shot, title, expression and clip IDs.
- A failed redo previously left a track or its graphic missing. The command stack now resets the already-executed child count on undo. New text layers in empty space go above the picture and below pinned captions. Across 199 decoded frames the median number of changed pixels against the obscured-title control was 6,781 during the title and zero outside. Both recordings matched with zero sample offset in the measured windows.
- The motion check uses two ranges of a synthetic driving video and an existing locally generated transparent SCAIL calibration. It tests missing selections, choosing a version, undo/redo and reopening. The queued one-second export has 30 frames. Both shots move over the expected background with a 440 Hz tone. A missing explicit choice stops assembly. Automatic selection still allows fallback. This test reuses generated footage and does not measure new generation quality or throughput.

The fresh editor-only [relocation test](validation/delivery-31a709942b7644cdacad786172fedcfa/1.mp4) collected all five media files, verified their hashes and reproduced the entire dialogue export byte for byte. A [second editor-only copy](validation/delivery-12ca11de015443008bb8cb2cc0e8bb22/1.mp4) collected three media files from `show-590eee1a88e8` and reproduced the 30-frame generated-shot export byte for byte. Each transfer used a new 7.46 GiB installation with a restricted PATH and without the optional generation runtimes. Both transfers were on this workstation, where the original files still exist.

### First Timeline visit and shutdown

An initial test with the July episode exposed an access violation during shutdown. The file list emitted a model reset after the Script Sync sidebar's member timer had been destroyed. Refresh connections now end with the timer. All four project copies then opened, switched modes and exited cleanly on two consecutive builds. Source RTP hashes were checked.

| Episode | Earlier Timeline ms | After timer fix ms | Current build ms | Hidden layout preparation ms | Current dock restore ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| August | 2529 | 1090 | 1810 | 259 | 39 |
| July | 1884 | 1063 | 1310 | 236 | 42 |
| June | 2205 | 1377 | 1345 | 211 | 31 |
| May | 3081 | 2937 | 1454 | 282 | 50 |

One pass per episode per build. First Timeline entry through the first UI event pass had a median of 2,367 ms before and 1,400 ms on the current build. Layout preparation now happens at startup. The figures exclude that work, project opening and display presentation. Other tests were running, cache state varied and some return switches were slower. Do not infer a playback frame rate or total startup improvement.

Repeat with `python tests/workspace-report.py --columns 2 --startup validation/open-a8bff2976bc14b28aee0afcca764ba6f`. The earlier logs are `open-5626b2411e52441598771cb2b92bdc3a` and `open-0b771c238b8e4fed94309cb3a139ef55`. For the show fixtures run `python tests/production.py --calibration scail-e452505501a0401aa7da290903c609de --underlay validation/delivery-bc2a5646264344f5b1f7d694a265a5c4` from this directory with the archived calibration and control present. Use `tests/relocate.ps1 -Fixture show-8ffdd6a4eda8` to repeat the dialogue transfer in a fresh folder.

## Prior installed build

The [portable editor](Portable/Roundtable%202/Roundtable2.exe) and [full August export from the relocated copy](validation/delivery-34cc358d4beb4a67af14407235d1a2b3/1.mp4) are local to this workstation. The final executable reproduced the previous direct and queued MP4s byte for byte after the placeholder updates. The project hash remained unchanged. See [portable installation results](#portable-installation-after-the-timing-safeguards) and [remaining coverage](PARITY.md).

## Existing episode data

| Roundtable Talk 2026 | Sequences | Tracks | Clips | Bin items |
| --- | ---: | ---: | ---: | ---: |
| May | 3 | 37 | 714 | 60 |
| June | 4 | 58 | 1,429 | 121 |
| July | 5 | 79 | 2,069 | 160 |
| August | 6 | 97 | 2,851 | 236 |
| Total | 18 | 271 | 7,063 | 577 |

The episode check loads each project, makes two working copies with distinct names, changes one clip label through the command stack, compares serialized state after undo and redo, saves to a new file, checks refusal to overwrite, and reloads the result. It compares the saved state and Script Sync data and checks the original file's SHA-256. A passing result covers these edits and serialization. Effects, every media link and every rendered frame still require separate checks.

## Workflow checks

The sync test uses synthetic tones and actual local Windows speech. It tests generation of a timing read, an independent placed file, refusal to overwrite an existing line link, replacement by a confirmed recording, and undo and redo. A shorter take in a separate fixture preserves the original custom-shot and audio IDs, resizes the shot and moves the next linked performance. The test blocks unsafe changes across locked tracks, markers and unrelated graphics. An equal-duration retake leaves unrelated graphics in place.

A waveform regression test keeps a candidate on a script line while setting its match state and confidence to zero. The original code used an invalid clip index when no score exceeded zero. Six of eight trials on the intermediate build crashed. After selecting the first valid candidate before ranking the rest, twelve consecutive runs completed successfully.

The recording-list test uses synthetic recordings. It covers a single visible recordings list, partial recordings, appending confirmed lines, repeated use, locked tracks, undo and redo, and avoiding duplicate imports in Raw Audio or older VO folders. It checks discovery of an optional local ComfyUI launcher with inert files. The docking checks simulate drag cases. Moving windows across physical monitors with different scaling remains unverified.

## December 13, 2026

The ten Studio checks passed in the release build. These include deliberately long Windows paths for save, reopen and autosave recovery, duplicate filenames during media collection, moving the collected copy, cancelling a copy, skipping missing sources, avoiding overwrites and detecting timing reads in the delivery range. The tests exercise offscreen placement math and simulated dock drops. One test detected a Vulkan crash when an offscreen Qt widget ID was used as a window handle. The viewport now verifies the Windows platform and native handle before creating a display surface.

### Regression results

Across 94 production test executables the combined results were **2,678 passes, 13 skips and six failing tests**. This is the initial suite plus targeted reruns of affected programs throughout the work. It is not a single clean run on the final executable. The ten Studio release checks, playback tests and separate decoder cases are accounted for independently.

| Failing legacy tests | Observed difference |
| --- | --- |
| Two AppPaths tests | Expect development files such as CMakeLists.txt under the runtime root and fallback to missing tools in the checkout. Roundtable 2 uses the executable folder and relocated tools. |
| Two dual-monitor tests | Expect the previous large navigation rail to reappear and hide the compact rail when leaving the workspace. This version keeps the left icon rail visible. |
| Two CrisperWhisper consent tests | Compare the default or fallback to Large v3 Turbo. The offline build uses the bundled Whisper Small. |

The original expectations remain intact. The additional StudioContracts program starts with private INI settings and checks the executable root from a different working directory, both present and missing tool paths, the bundled speech default and refusal persistence, and two navigation preferences through repeated Dual Monitors, Assembly and Editing changes. It checks that both monitor docks survive, the saved default stays unchanged and each thumbnail library loads on first use. The window test batch previously stopped at a compatibility advisory and crashed while reapplying an identical stylesheet. The test-only harness acknowledges the overlay advisory without changing the preference, initializes Qt once and uses the application theme. The editor skips a redundant global stylesheet update. The final window report had 74 passes and only the two legacy rail failures. Delete and Backspace after interacting with a floating Scopes panel passed.

Some skipped cases require special inputs such as reference image buffers, a specific source recording or a live external service. Separate runs covered the still-image assertion, episode playback, audio ranges and local generation. They do not change the counts from the 94 programs.

### Playback and accurate seeking

The profiling executable started at second 45 of each active timeline and submitted 1,500 requests at 60 per second. All four half-resolution tests had zero failed, blank or held results. A separate ten-second run measured the clock and scheduler, replacing the monitor with a test sink. It reported zero empty frames, repeated ticks or skipped tick intervals. The scheduler delivered fewer than 600 notifications in each ten-second window, including startup. These results do not establish sustained 60 fps on a physical monitor.

| Episode and quality | Ready | Pending | Median (ms) | 95th percentile (ms) | Slowest (ms) | Presentations |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| May half | 1,454 | 46 | 1.62 | 2.99 | 501 | 584 |
| June half | 1,459 | 41 | 1.08 | 2.33 | 422 | 576 |
| July half | 1,455 | 45 | 1.22 | 2.64 | 493 | 576 |
| August half | 1,453 | 47 | 1.60 | 3.45 | 526 | 575 |
| August full | 1,458 | 42 | 1.22 | 2.33 | 417 | 572 |

The initial playback fixture ran from a temporary directory and missed relative background paths. The repeat runs used the portable folder as the working directory, matching editor startup. August's cold start included opening the table and overlay files and setting up the first Spine layer. The half-resolution runs preceded the seek correction. The full-resolution run followed it. Cache state and background load varied, so avoid comparing those columns as a speedup. Use `python ROUNDTABLE_2/tests/playback.py --filter "*2026"` to repeat the short tests.

#### Cold playback follow-up

A one-time diagnostic in the compositor was opening CUDA interop on the first draw to report its availability. The renderer no longer requests CUDA for logging. Genuine hardware operations can still initialize it.

| Half-resolution episode | Slowest before (ms) | Slowest after (ms) | Pending before / after | Median after (ms) | P95 after (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| May | 429 | 319 | 41 / 41 | 1.46 | 3.50 |
| June | 370 | 313 | 38 / 49 | 1.04 | 2.02 |
| July | 630 | 368 | 55 / 49 | 1.41 | 2.63 |
| August | 478 | 396 | 45 / 51 | 1.51 | 2.70 |

One pair of runs per episode on the development machine, starting at 45 seconds with 1,500 requests per run. All eight runs reported zero blank, held and failed frames. The ten-second scheduler checks reported zero repeated, skipped or empty presentations. Cache state and concurrent work varied. The peaks decreased in this sample, while typical times and readiness varied in both directions. The test loads character data synchronously. The editor also preloads assets in the background. This benchmark does not measure the physical display.

The packaged NVIDIA encoder produced an MP4 whose first decode timestamp preceded presentation by three frames, although the codec reported two. The original index incorrectly listed keys at 23, 119 and 215. The decoder now uses the observed lead for the probe seek and checks the presentation timestamps. The failing case and four other frame-order variants passed the index and forward-seek comparisons. The single-image dimension test passed separately. Run `python ROUNDTABLE_2/tests/seek-matrix.py`.

### Gacha production template and local models

The Gacha recipe test built both versions of the show, with and without the mini-game section. A separate check assembled the captured 48-shot project into a new review timeline, verified five markers, saved a disposable copy and compared its contents after reopening. These tests use the source media available on this workstation.

The bundled H3 workflow converter produced five separate passes with internally resolved links. The H3 startup test used a private loopback port, a fresh offline cache and a Windows-only PATH. It found 63 workflow node types plus the two stage-transfer nodes, eight matching model entries and a local BiRefNet base. The initial startup also registered an unused SCAIL node with a missing dependency. The H3 copy now omits SCAIL-specific registrations. The repeat check passed with no failed imports or node schema errors. H3 inference and visual results remain unverified.

### Delivery on project copies

The packaged editor opened the four verified copies and switched from Projects to Timeline, Script Sync, Timeline and back. Each retained the two columns of the imported layout. It exported seconds 45 through 48 directly and via Add to Queue. Each of the eight MP4s decoded to 90 distinct video frames at 1920 × 1080 and non-silent AAC audio. FFmpeg hashes of full-resolution decoded video and decoded audio matched between the two paths for every project. All four original project hashes stayed unchanged. The final direct exports also matched the pre-correction video and audio for those excerpts. These results cover the YouTube 1080p 30fps preset and the selected excerpt.

| Episode | Open copy (ms) | First Timeline switch (ms) | Script Sync (ms) | Return to Timeline (ms) |
| --- | ---: | ---: | ---: | ---: |
| May | 434 | 2,324 | 503 | 191 |
| June | 611 | 2,441 | 555 | 247 |
| July | 749 | 2,770 | 467 | 221 |
| August | 892 | 3,101 | 739 | 450 |

Medians from the two final delivery runs after the MP4 seek correction, measured through the first event pass. Other tests ran at the same time. These times do not measure frame presentation, smoothness or audio drift.

### Startup and editing follow-up

The editor delays character, custom puppet, background and video thumbnail lists until first shown. Presets and aliases are still read at startup. The first visit to a library can therefore incur work. Both the previous and updated installations were timed twice per episode during direct and queued delivery. Each time is the median of two runs on a workstation also running tests.

| Episode | Panel build before (s) | Panel build after (s) | First Timeline switch after (s) | Dock restore within switch (s) |
| --- | ---: | ---: | ---: | ---: |
| May | 10.27 | 7.50 | 2.53 | 1.59 |
| June | 10.50 | 9.25 | 2.54 | 1.29 |
| July | 12.01 | 7.25 | 2.54 | 1.44 |
| August | 10.32 | 7.10 | 2.86 | 1.71 |

Startup video-thumbnail extractions dropped from four per run to zero. First Timeline display still takes seconds. Run tests/workspace-report.py with --columns 2 --startup to reproduce this breakdown. All eight excerpts decoded successfully. Video and audio hashes matched between paths and against the earlier direct exports.

The retake test opens the actual selection dialog after a partial replacement. It checks the shifted position and incoming source range, searches by the old recording, selects the changed row, verifies the hidden unchanged take is unchecked and cancels. It then verifies undo and redo on the existing clips. The file comparison uses paths and source trims. It cannot detect audio replaced in-place under the same filename and range.

### Bundled layout and extended export

The fresh-settings test exposed a fallback while importing the bundled default. Its 1,860 bytes encoded a Qt byte-array wrapper in UTF-16LE. The reader recovers the 918-byte window state without rewriting the file. The release log confirms a successful two-column restore with no programmatic fallback. The separate import test checks all three splitter widths and two columns in the bundled file, normal Qt bytes, wrapped bytes for both the main window and its edge column, and refusal of damaged input. Original layouts still load through their own settings.

The package with the layout fix ran the August sequence from 45 to 105 seconds through both direct and queued delivery. Each produced 1,800 distinct frames, H.264 video at 1920 × 1080 and non-silent AAC with the expected duration. Full decoded image and audio hashes matched between paths. Repeat with `tests/delivery.ps1 -Filter "*AUGUST*" -Start 45 -Seconds 60`, then add `-Queue`. The harness works on isolated copies and verifies source project hashes.

The direct In/Out export from the start of August through second 959 produced 28,770 decoded frames. The scaled comparison found 28,723 distinct images and a longest run of two identical consecutive images. The audio and video packet timelines were continuous and their end times matched. These timing checks cannot establish subjective lip sync or the intended placement of a graphic.

The [complete queued August export](validation/delivery-bc0db658aad54ec682b2edd25831f6d9/1.mp4) used Entire Sequence on an earlier package. Its 46,041,600 ticks produced 28,776 frames of 1920 × 1080 video at 30 fps, with video and audio both starting at 0 and ending at 959.200 seconds. The two-column workspace restored, the source project hash stayed unchanged and both packet timelines passed the continuity check. The longest run of identical scaled frames was two frames.

In comparison with the preceding 959-second In/Out run, 28,255 of 28,770 shared frames had identical scaled checksums. Full-resolution decoded BGR comparisons of frames 7,593–8,150 and 28,767–28,769 covered all 515 flagged frames. The largest per-frame mean absolute difference was 0.02808 on an 8-bit scale. The first different 48 kHz mono sample was at 958.95477 seconds, about 45 ms before the earlier cut ended. The comparison uses different output lengths and builds. It does not prove a particular cause. The equal-length one-minute direct and queue comparison above did match exactly.

For complete episodes use `tests/delivery.ps1 -Filter "*AUGUST*" -Whole -Queue`. Drop -Queue for direct export. The full-sequence check reads the timeline duration from the working copy in ticks and checks the 30 fps frame count, stream durations, decoded output and source file hash. To check packet timestamp continuity and repeated frames, run `python ROUNDTABLE_2/tests/verify-range.py <run>/1.mp4` using the validation directory from the delivery check. An optional second video compares overlapping frames at 160 × 90 and 48 kHz mono samples for two exports starting at the same point. These comparisons use the adjacent .frames and .pcm files. Use compare-delivery.py for full-resolution hashes on equal ranges.

### Nonzero MP4 start times

An earlier comparison between two complete August exports flagged 195 different scaled frames near 03:39. The inset in this section starts one frame after the container origin. A decoder probe compared sequential decoding with precise seeks using presentation times and SHA-256 of each picture's luma plane. All 30 comparisons failed on the copied inset before correcting the time origin. All 30 passed afterward, covering software decoding and hardware-enabled decoding.

Two more generated clips had an average rate near 24.17 fps despite a regular 24 fps decode index. Eight of 30 comparisons failed on each. The editor uses the indexed rate only when the entire MP4 index agrees with the nominal rate and the stream duration is short by one frame. It keeps native packet timestamps and normalizes small positive integral frame offsets for constant-rate MP4 footage. Long offsets and material identified as variable-rate retain the previous policy.

Run `python ROUNDTABLE_2/tests/seek-matrix.py` on the NVIDIA test machine after building StudioSync and test_decoder. All 210 position and luma comparisons passed across seven generated videos, including both positive offsets. All 15 targeted keyframe, fresh seek and still-image checks passed. The decoder regression executable separately reported 52 passes and one skipped case.

Two 15-second exports starting at 03:35 used the original sources with direct export and the relocated media with the queue. The H.264 and AAC packet hashes matched across both exports. All 450 scaled frames and 720,896 mono samples matched. The direct and relocated project hashes were unchanged.

The [direct August export](validation/delivery-fa8c671e299e4ad7975265ebb997bb46/1.mp4) and [queued export from the collected copy](validation/delivery-0f835a1d810f4f1fb0038d583ad42d9d/1.mp4) were byte-for-byte identical. Both MP4s had SHA-256 `84748A24E268FA670FB66753356950862C4FD0EF4E90C373AD09653C492DB917`. Packet continuity, all 28,776 frame checksums at 160 × 90, all 46,042,112 decoded 48 kHz mono samples including the padded block and both stream endpoints passed. Both restored the two-column layout. These were full exports on the same workstation with executable `75079ADE152D8BF453934EE3B4348BBD2B689D07C9A1AC7DBE1937CD2FB005E8`, before the later placeholder safeguards.

Compared with a full pre-correction run on the relocated copy, 2,059 scaled frame hashes changed. The changes include two inset videos with positive start times. Both sources now passed 30 sequential-versus-seek checks apiece. The comparison with the old build does not establish that every frame is visually correct.

### Protecting temporary voices

The Script Sync test placed a new timing read, changed its display label, and checked recognition with a collected path and again with only the generated filename. It also checked a normal recording, a disabled clip and an excluded range. A temporary voice for revised dialogue at the same line number failed the replace operation without changing the clip or adding an undo step. The matching original succeeded and survived undo and redo. Older takes and actual recordings still use speaker track and line number. Review the replacement list after script changes.

### Docking and workspace changes

The side-column tests reproduced a split above Project Bin breaking its existing tab group with Effects. Scopes occupied only 82 pixels of a 329-pixel column. After the fix, tab, upper split, lower split and cancelled drops in both columns retained their intended grouping. A stricter check also exposed a tab that joined its group but remained behind the previous selection. The incoming tab now occupies the visible dock rectangle after the drop. Floating window checks cover an off-screen title, intentional hide and reopen, and docking during a pending recovery. The tests drive actual hidden Qt widgets and synthesize drop positions. `tests/dock-matrix.ps1` passed at scale factors 1, 1.25, 1.5, 1.75 and 2. Physical mixed-DPI display changes are untested.

During a synchronous dock restore, the monitor and Vulkan viewport now defer redundant redraws until the layout settles. Mouse-driven resizing outside layout restoration keeps its immediate redraw. In the August build-tree test, the number of swapchains created during restore decreased from two to zero. First Timeline display through one event pass measured 2,346 ms before and 2,324 and 2,512 ms on two follow-up runs. An overlapping run took 5,544 ms. This shows reduced intermediate GPU work. Total UI delay varies with load.

### Collection on actual episodes

The first audit missed background assets identified by library names, including names without an extension. It also tried to locate synthetic adjustment layers on disk. Collection now resolves bare asset keys, skips the adjustment placeholder and leaves explicit missing paths unresolved. The repeat audit found no unresolved references among the media types handled by Collect.

| 2026 episode | Distinct media files | Bytes |
| --- | ---: | ---: |
| May | 68 | 3,630,111,664 |
| June | 134 | 4,351,973,338 |
| July | 173 | 4,612,431,108 |
| August | 234 | 5,419,116,902 |

The August test collected a copy under a new editor-only installation on this workstation. The harness reopened the project, verified all 234 sources resolve inside its Media folder, rechecked SHA-256 for every copied file and checked the original project hash. Script Sync read its WAVs there. The three-second comparison against the original August source matched by full-resolution decoded video and audio hashes. The first attempt to rename the fresh installation after copying 1,454 files hit a temporary access denial. The same rename succeeded on retry. The copy utility now retries a limited number of times with destination collision and staging checks. The fixture passed all three modes including injected sharing and permission errors.

Run `tests/media-audit.ps1` for a read-only inventory. For a real editor-only copy plus collected media and a short export, run `tests/relocate.ps1 -Episode "*AUGUST*"` from ROUNDTABLE_2 in PowerShell. This uses a fresh folder under validation and requires room for both the editor and media. Test files stay in the validation folder.

### Personal runtime and relocation

The private installed directory measured 138.02 GiB. The inventory found no reparse points or symbolic links. It checked filesystem entries, which do not cover references stored inside projects or templates. The three copy profiles measured 7.46 GiB for the editor, 80.36 GiB with the local tools, and 137.64 GiB for the full installation including H3. Repeat with `python ROUNDTABLE_2/tests/package-inventory.py`. The editor-only fresh copy moved 1,454 files totaling 7.46 GiB, then passed the GPU and workspace startup test from the new location with only Windows system directories on PATH. All three copy profiles passed the selection, exclusion and collision checks on small fixtures. The form was constructed in a test with no user interaction. No second computer was involved.

The local SCAIL test generated a short synthetic shot, including movement, cleanup and transparent ProRes output with audio. The first run identified a missing BiRefNet dependency. A new offline cache and the local pinned model passed the second run. See [the motion test](MOTION.md).

The portable OmniVoice and Fish S2 workers synthesized a generic test sentence without a reference recording. Both WAV files decoded with nonzero samples, measuring 1.44 and 1.72 seconds respectively. Fish initially failed during model setup. The private copy now binds the checkpoint weights without allocating a temporary full-sized model. CorridorKey processed four calibration frames and wrote four ProRes frames with an alpha channel. Its private copy loads the setuptools compatibility layer for a Python 3.12 dependency. All three checks used a Windows-only PATH and a fresh offline model cache. The personal CrisperWhisper pack verified its eleven cached files by hash and imported its libraries using a private offline cache. No consent setting was changed and no inference was performed with this personal model.

The installed executable matched the source-build binary by SHA-256. The digest was `1FE41A166C4D433D2365AB37F26B557F4314EF50B740B9E319E064E4BDFE76F4`.

### Portable installation after the timing safeguards

The source build, portable executable and isolated editor-only copy had the same SHA-256. All ten Studio release tests passed again. The packaged GPU launch and all four working-copy checks passed with no logged errors and unchanged source hashes. All four restored the imported two-column workspace without creating a swapchain during restoration. During concurrent work, first Timeline dispatch through the first event pass ranged from 3,064 to 4,625 ms and returning from Script Sync took 276 to 923 ms. This is still perceptible. The [15-second direct export](validation/delivery-b3acb37a01874c80bca122ad1ba84bb0/1.mp4) and [relocated queue export](validation/delivery-21b97c905a614b8aa98bc854c5332493/1.mp4) matched by full-resolution decoded video and audio hashes.

The final relocated queue run again produced 28,776 frames, 28,729 unique scaled checksums and the same full-file digest as both complete runs in the [timing comparison](#nonzero-mp4-start-times). Both edge columns restored. The videos share a renderer and hardware on one computer. Exact output agreement checks repeatability across the two installations and cannot establish visual parity with the old editor by itself.

`tests/seek-collected.ps1 -Moved moved-724e0dad` compares each eligible collected source against sequential decoding. Fourteen MP4 and MOV sources passed 420 comparisons, including HEVC and alpha overlays. The Matroska calibration source had no declared frame count. After adding a bounded frame count probe, the separate `-Filter "*.mkv"` run passed all 30 comparisons. The 450 checks sample positions within each video's first 120 frames. They check presentation time and luma, leaving chroma, alpha and later frames outside that specific test.

Staging initially tried to overwrite an identical FFmpeg library while the video checker held it open. Repeating the stage with the codec deliberately locked for reading succeeded after making the copy conditional on SHA-256. All nine FFmpeg binaries matched the source versions.

### Repeat these checks

Build the StudioRegression target for the broader regression suite. Use `python ROUNDTABLE_2/tests/regression.py` for the test programs or pass individual executable names. Run tests/delivery.ps1 twice, once with -Queue, then pass both output folders to tests/compare-delivery.py and tests/workspace-report.py --columns 2. The tests/relocate.ps1 check creates another physical copy on the development drive. Run it only with enough spare disk space. The source and packaged verification commands are in [the guide](EDITOR.md).

## Historical results on December 12, 2026

All nine editor checks passed in the source build. PortAudio uses the same runtime as Qt. The original link warning about LIBCMT disappeared. The editor checks cover startup, episode data, sync, docking, GPU startup and opening a working copy through the UI. The four expected destination-exists messages in the serializer test come from deliberately attempting to overwrite disposable files.

The speech check used the Windows speech engine to create a five-second file named `The recording.wav`. The editor used the local Whisper Small and Silero models without requesting a download. The sidebar Speaker selector assigned the file to Crown. Both text-only matching and word-timed matching associated the recording with the first line, leaving the second character unvoiced. The check verified the original path and clearing the override. A separate standalone run used only Windows folders on PATH.

The layout checks verified the seven original arrangements through the actual Window menu and compared edge dock membership and hidden panels. The importer test also verified a fresh default, a preserved prior session, an existing user default, malformed input and a saved binary layout. The former bundled layout produced restore failures on these episodes. The personal startup preset restored with both side columns.

Eight additional export decoding tests passed using synthetic video. These cover repeated and skipped frames, backwards seeks, timestamp matching, scrub decoding, reopening released decoders, decode-ahead and GPU readback.

After the speaker assignment change, all twelve rebuilt comparison suites matched the original editor's recorded results by individual test name and outcome. Each had 524 passes, 4 skips and no failures across 12 suites. The skipped cases required a Marian audio fixture, a Hologram raw audio file, a live H3 workflow and an optional project export. The last case ran separately in an earlier comparison on all four episode copies in both builds. Four seconds of stereo audio from 10 seconds into each episode decoded to 192,000 frames with a peak of 0.581818. This measures a short section of the shared intro. Sample-by-sample comparisons of dialogue and final video exports remain open.

### Packaged editor

That earlier package was approximately 41.1 GB including the personal SCAIL pack. GPU startup passed from an unrelated working directory with just Windows system folders on PATH. All four disposable copies opened through the normal controller, switched to Timeline, Script Sync, Timeline and Projects, and closed with no logged errors. Each restored the imported 1,098-byte startup layout with both edge columns. The original .rtp hashes were unchanged. The packaged editor executable, original layout library, Whisper Small and Silero files matched the tested build by SHA-256.

| Episode | Open copy (ms) | First Timeline switch (ms) | Script Sync (ms) | Return to Timeline (ms) |
| --- | ---: | ---: | ---: | ---: |
| May | 390 | 4,309 | 508 | 213 |
| June | 590 | 2,370 | 637 | 415 |
| July | 858 | 2,588 | 584 | 221 |
| August | 833 | 2,697 | 649 | 463 |

One hidden run per project on the same PC with other tests running. Run `python ROUNDTABLE_2/tests/workspace-report.py --columns 2` after the packaged check to verify that the two side columns restored before entering Timeline. The script accepts multiple run directories for median timings. It passed on both the latest and previous sets of episode logs. Opening starts after file copying. Workspace times cover the switch and first event pass. The first switch after project load is slow. Measure time to the first correct displayed frame, playback stalls and audio drift in a visible session before drawing conclusions about editing responsiveness.

### Personal runtime and fresh copy

The portable SCAIL server launched with the bundled embedded Python interpreter, a loopback test port and a Windows-only PATH. The check found all 29 workflow node types and six model files in the server inventory, then stopped its own test process. SHA-256 comparisons against the original files on the F drive passed for all six models. These checks do not generate a shot. The target machine still needs suitable NVIDIA hardware and drivers.

Both copy modes passed the fixture checks in `tests/copy-check.ps1`, including personal file exclusions and refusing to replace an existing folder. The test used a small sample directory tree. Copying and running the entire installation on another PC remains unverified.

### Remaining risks from the earlier build

The full August delivery runs are described above. Keep using working copies. Other entire episodes, production performance-transfer quality, external H3, optional providers, sustained playback benchmarks, physical multi-monitor drags and the second-machine test remain open. Partial retakes rely on line numbers and speaker tracks. Complex edits may require manual placement. The portable copy utility does not register Windows file associations. Automatic progress through the tests does not establish full production parity.

## Repeating the comparisons

Run the [editor build, package and portable checks](EDITOR.md) first. For comparison with the existing editor, run these commands from the repository root in PowerShell with the configured local toolchain.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\ROUNDTABLE_2\editor-build.ps1 -Compare
powershell -NoProfile -ExecutionPolicy Bypass -File .\ROUNDTABLE_2\tests\reference.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File .\ROUNDTABLE_2\tests\reference.ps1 -Studio
powershell -NoProfile -ExecutionPolicy Bypass -File .\ROUNDTABLE_2\tests\audio-range.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File .\ROUNDTABLE_2\tests\audio-range.ps1 -Studio
python ROUNDTABLE_2/tests/compare.py
python ROUNDTABLE_2/baseline.py
```

The latest local reports live under `out/Testing/Temporary`, `out/bin/Release/compatibility.txt` and `validation`. The [feature checklist](PARITY.md) includes untested paths. The source inventory of 2,686 test declarations is a coverage index. Only the tests listed here were exercised.
