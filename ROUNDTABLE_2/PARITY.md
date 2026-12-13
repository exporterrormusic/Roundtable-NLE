# Feature preservation and acceptance checks

The current application remains the reference. [Verification results](VERIFICATION.md) record which parts have been exercised on real episodes and which need follow-up. The table lists acceptance criteria. The results below cover parts of each workflow. A review screen, a matching menu item or an enum declaration alone cannot close a row. Before retiring any feature, attach a repeatable test, the old and new results, and any unresolved differences. Do not remove a workflow without an explicit decision.

[Source baseline](baseline.txt) records ordered type names, registered shortcuts and test declarations from the working tree. It includes project format 48, 11 clip types, 56 effect types, 40 transitions and 55 registered shortcut actions. The 2,686 test declarations are an index for finding coverage. They were not run as part of the preview. Additional menu commands, contextual keys, feature flags and runtime availability need separate checks.

| Area | Evidence needed in the replacement |
| --- | --- |
| Projects and recovery | Open copies of current and older RTP files, compare sequence settings, bins, references, nested sequences, edits and metadata. Reopen a newly saved copy in isolation. Test interrupted saves, autosaves, recovery and missing media. Verify hashes of originals. |
| General editing | Reproduce source marking, insert, overwrite, ripple, roll, slip, slide, split, trim, group movement, linked audio, locks, snapping, markers, track targeting, nests and undo/redo. Exercise all registered shortcuts and text focus. |
| Media and layout | Import stills, sequences, video, audio and multistream media. Relink moved sources, preserve labels, libraries, custom workspaces, tabs, keyboard mappings and panel focus across restarts and mixed DPI displays. |
| Script to show | Import script, transcribe, correct, match, audition and select takes. Assign shots, override per-line framing and trim. Round-trip repeated dialogue, script switching and per-show state. |
| Character work | Compare character downloads, variants, expressions, animations, PNG puppets, backgrounds, shared shot presets, Shot Composer, opacity, alpha and caches in preview and export. |
| Generated shots | Verify driving clips, masks, references, batch processing, cancellation, retries, review, chosen renders and undoable assembly. Existing generated media must open without a live backend. Never interrupt a separately managed server. |
| Ranking and commentary | Reproduce timed reveal, popup, drop, reorder, board layout, entry library, commentator shots and overlays. Check timing after edits and reopen. |
| Graphics and finishing | Compare legacy titles, graphic layers, keyframes, curves, masks, tracking, grading, LUTs, beat effects, transitions, retiming and captions including SRT. Test each listed type with defaults and nondefault settings. |
| Sound | Verify clip and track effects, recording and stream selection where supported, gain, fades, stretching, nested audio, mixer controls, voice references and generated audio. Compare monitored sound to exported samples. |
| Playback | Measure input to visible response and exact settled frame, cold and warm on matching hardware. Log stalls, held frames, audio drift and peak memory during busy edits. Compare identical project sections with the existing app. |
| Delivery | Verify queue selection, ranges, codec/container combinations, hardware and software paths, audio-only jobs, image sequences, resolution, timing, transparency, bit depth and failure recovery. Inspect actual decoded outputs. |
| Portability | Test portable and installed modes on a second compatible Windows environment. Move projects, settings, libraries and optional runtime packs to a different drive. Verify offline edits, generated assets, missing components, updates and uninstall without loss of user files. |

## Tested in the C++ editor

- Opened duplicate May, June, July and August episodes. Verified original hashes, sequence and track counts, layout restoration and switching into and out of Script Sync. Exercised long Windows paths, rejected overwrites and recovered an autosave in a disposable folder.
- Tested local speech recognition on a generated recording with an explicit speaker and a missing line. Exercised placeholder insertion and replacement, locked tracks, undo, redo, collision handling and repeated bin imports. The replacement dialog checks changed recordings and trims against the current sequence. New timing reads retain a dialogue fingerprint through collection. New synced performances store a dialogue fingerprint in audio record field 13. The revised-show test inserts a new line by the same speaker before a placeholder, replaces the correct take after reloading, rejects an incorrect target without creating undo history and checks a duplicate match. Older files retain number and speaker matching. Full sync still uses line numbers.
- Rendered and decoded three seconds of 1080p video and audio per project, a minute of August through both delivery paths and the entire 959.2-second August sequence through both direct export and the relocated queue with identical MP4 hashes. Ran the local SCAIL workflow through ToonOut on synthetic frames and verified transparent video and audio. See [motion notes](MOTION.md).
- Tested collection with duplicate filenames and missing sources, then moved the collected project under a different root. Tested three fresh-copy options against a sample installation and launched a separate editor-only copy. Collected the August episode in a relocated installation and verified all 234 file hashes.
- Saved, reopened and exported a two-character edit with a close-up, expression, upper graphic, title undo/redo, two raw recordings and a replacement voice. Checked the decoded sound against each recording and the title against an earlier export. Tested selected generated media in two ranges, missing-file handling, assembly, undo and reopen. These short workflow checks use programmed selections and local generated samples.
- Reassembled the 48-shot Gacha template and inspected its save/reopen state. Measured the real playback scheduler for ten seconds per episode. The display and physical audio output are outside that harness.
- Dock tests cover split placement, tab activation, side columns, cancelled and rapid drops and unreachable title bars at five scale settings. Physical monitor unplugging, focus, long playback sessions and visual review of the entire show still need separate evidence.

## Workspace requirements

- Keep the left icon rail. Give Characters and Shot Composer separate entry points. Use a consistent, restrained icon and type style in Projects. Keep character file management, custom assets, conversion and settings in Characters.
- Keep a single Script Sync workspace with the active script and matching waveforms visible together. Keep a persistent sidebar with script sessions, media import, one shared recordings list and transcription controls. Open filters, voice and settings below the script list. Preserve selection, scroll position and trims when opening and closing tools. Show temporary voice actions on unvoiced lines.
- Preserve the Premiere-style editing layout, including source and program monitors, timeline, Project Bin, Properties and Effect Controls. The selected clip's Properties contains the show, character and shot selectors. Shot presets stay out of the Project Bin.
- Put full original recordings in a regular **Raw Audio** folder inside the Project Bin. Test repeated sync, re-export and older projects with a **VO** bin. Keep existing references and user-organized bins intact and avoid duplicate imports.

## Sync decisions for the rebuild

- Keep Voice Generator available in Timeline and directly on script lines. Distinguish a temporary generated read from an approved match. Verify line identity through script edits, save and reopen, audition, optional placement with measured timing, later voice replacement, undo and conflicts. Temporary reads should stay out of Raw Audio and never count as confirmed performances.

- Keep the full source recording in the bin, once per source. Script lines reference trimmed ranges. Select and confirm takes in Sync. Do not add take pickers to timeline clips.
- A partial pass only affects selected confirmed lines and explicitly requested placeholders. A missing recording, an unconfirmed replacement or a revised document must never implicitly delete a finished edit. Retain the old full assembly and re-export workflows.
- Preview duration differences before applying. Match by stable line and placement identity, preserve custom shots, expressions, transforms, keyframes and effects. Move subsequent linked audio, visuals and related graphics together. If a lock, crossing edit, split, ambiguous mapping or fixed music cue prevents a safe update, show the conflict and offer append instead. Apply a batch as one undo step.
- Support placing new clips at the end of the current sequence in script order without moving the existing edit. Keep manually placed variants distinct from linked targets. Allow skipped lines and replaceable optional placeholders.
- Retain the current project show association and show-specific character defaults with global fallback. Existing generation settings live in script sessions. For new episodes reuse a show profile for recording type, shot defaults, templates, graphics, processing and delivery settings. Existing episode overrides, matching data, source recordings and completed renders stay with their own episode.
- For video-based shows, trim source video in Sync and send chosen ranges to the generation queue. Review generated versions before placing the chosen output. Preserve the full original and allow retakes out of order.

## First real sequence test

Use a disposable episode copy with multiple speaking characters, a cutaway, text, overlapping audio and at least one generated shot. Select a line, adjust its framing, trim the cut, undo, switch workspaces, reopen a new copy and export the excerpt. Compare frame positions, image references and audio sample boundaries against the original editor. Separately test a tier-list segment and a music edit before accepting show-wide compatibility.
