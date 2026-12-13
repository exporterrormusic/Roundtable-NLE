# Roundtable editor

[Launch Roundtable](../launch.vbs) to use your usual project folders and settings. The optional [portable copy](Portable/Roundtable%202/Roundtable2.exe) keeps its own settings and is packaged separately. For unfinished episodes, use **File → Open Working Copy** to preserve the original project file.

[Test results and remaining risks](VERIFICATION.md) · [Feature checklist](PARITY.md)

## Your Timeline layout

Use the icons on the left or **View → Pages**. Characters manages files and conversions. Shot Composer edits presets. Script Sync keeps import, recording selection, transcription and matching together. In Timeline, select a clip to change its shot under Properties. The Project Bin holds media, including the full recordings in Raw Audio.

Your original startup layout is included. The first launch imports it automatically when this installation has no saved startup preset. An existing Roundtable 2 startup preset takes precedence. To switch arrangements, use **Window → Workspaces → Original Roundtable**.

- **Original startup layout** is the old editor’s USE_AS_DEFAULT. **Last session** is its last saved arrangement. Your named Default, Export, TIER LIST and Dual Monitor presets are available alongside the dedicated Dual Monitors workspace.
- **Window → Workspaces → Use Current Layout at Startup** keeps the active arrangement. When available, **Before original import → Load** returns to this installation’s prior saved session. **Previous startup → Load** recalls the startup layout before you changed it.
- **Refresh from Original Roundtable** updates the local list from the old editor on this PC. **Load Layout File…** reads an exported Roundtable workspace .bin. Choose Use Current Layout at Startup after loading one if you want to keep it.
- The import transfers dock positions, column proportions, tabs and floating and hidden panels. It leaves your project selection, main window position, hardware settings and other preferences alone. Only the explicit refresh reads the old editor’s Windows settings. Normal launches use the local layout library.

If changing monitors leaves a floating window out of reach, use **Window → Workspaces → Bring Floating Panels On Screen**. Roundtable checks title bars after a move or display change and on returning to Timeline. It waits until you release the mouse. Closed panels stay closed. To keep a group of tabs together, drop a panel above or below the group to split the column, or in the middle to add a tab. Visible windows on a left-hand display keep their negative coordinates.

## Existing episodes

Start with **File → Open Working Copy**. Select the original .rtp file. Roundtable 2 creates a unique folder under its local projects directory, checks the source and copy with SHA-256 and opens the copy. Repeating the command creates a separate numbered copy. The normal Open and Save commands can still edit an original if you open it directly.

A working copy contains the project only. Both projects reference the same media. A relative path may need relinking, and moving the application folder will not move files on external drives. The copied character library and presets live under assets in this installation.

### Collecting the project with its media

Choose **File → Collect Project and Media…** and select a saved .rtp. Save current edits first. The review lists disk requirements, any unresolved files and the files to copy. The editor makes a fresh folder inside this installation’s projects directory. It verifies media copies with SHA-256 and reopens the project before publishing it. Duplicate filenames keep their names in separate numbered directories. Backgrounds saved by library name are included even when the preset omits the image extension. Adjustment layers need no external file. Unresolved references keep their previous paths. Review unresolved files before moving to another computer.

For a transfer, copy the entire collected folder under **projects** in the destination Roundtable 2 installation. Keep its name unchanged. Paths in that copy are relative to the editor folder. This covers file-backed audio, video, stills, timeline talk/mute alternatives, PNG puppet faces, tier-list images, bin media and markers, script recordings and rendered shot versions. Keep the same shared character assets, shot presets, fonts, effects and plug-ins available. Embedded paths in external workflows or templates may still require manual relinking. Review missing media before delivery.

## Local transcription

Script Sync and Captions look in this installation’s **models** folder. Whisper Small is the normal bundled default. Script Sync also offers the included Base and Tiny models. Large v3 Turbo may need a download. The personal tools include the previously installed CrisperWhisper model. Its existing consent prompt still applies. Check the terms before using it for a show. To work without an internet connection choose one of the Local models and load the script from a file or paste it.

### Assigning a recording to a character

Select one file under **Recordings**. In a dialogue script, **Speaker** starts at **From filename**. A name like `Crown.wav` already works. For a file like `The recording.wav`, choose the character from the list and run **Auto-Sync**. This keeps the original audio or video path. One choice applies to the entire recording. Unconfirm any take you want matched again.

Speaker choices are local preferences for that script text, script source and recording path. A script revision, a different media path or a fresh installation can require assigning the speaker again. The resulting matches are saved in the project. Shot-table scripts keep their dedicated matching workflow.

## Partial recordings and retakes

**Recording in batches** ? After the first assembly, use **Sync to Timeline ? Add new confirmed lines to end**. The count shows how many new lines are ready. Review the checked script lines and choose **Add linked**. They go after the last clip on any track in script order. Existing edits stay in place, and the new lines use the speaker tracks and available default shots. They remain eligible for **Replace selected linked takes**. Undo removes the batch in one step.

The option appears only when the active sequence has linked clips and at least one new, unique, confirmed line with a single playable range. Existing placeholders already have links. Replace those through the retake command. Use **Append selected lines** for unlinked copies, split recordings or ambiguous repeats.

### Manual copies

1. The Script Sync sidebar stays open. Load the script and import audio or video. Use the recording list for source playback, transcription progress and file actions. Choose the model below the list. Right-click a file to transcribe only that recording.
2. Confirm the lines you want. For a manual retake choose **Sync to Timeline**, select the show when prompted, then choose **Append selected lines to end of current sequence…** from the sequence list. The target is the currently active sequence.
3. Check the lines you want and review the total on the Append button. Previously linked lines start unchecked. The search box hides nonmatching rows while retaining all check marks, including hidden ones. Clear all before checking visible results to restrict the selection.
4. Append places the kept audio ranges after the last clip on any track, in script order, with available default shots. It uses unlocked Retakes tracks and creates a new track if needed. Undo reverses the timeline edit as one step. The regular Raw Audio bin keeps original recordings. Reusing a recording already represented in an older VO folder does not create a duplicate.
5. Manually placed copies have no line link. Re-sync updates the original linked performance. A full sync can replace existing shot groups. The editor asks before a full sync onto a populated unlinked sequence or removal of linked lines missing from the confirmed pass. Review the cut before choosing Apply. Manual append leaves the last normal re-sync destination alone.

### Replacing a recorded performance

For a retake, keep the edited sequence active and confirm the new recording in Script Sync. Choose **Sync to Timeline → Replace selected linked takes in current sequence…**. This option appears when the current sequence has line links. Each row shows the current timeline position, clip label, and the old and new recording names with their source ranges in seconds. Hover for paths. Filter by speaker, line, clip label or recording. **Check changed** clears previous checks and selects visible lines where the source path or trim differs. It cannot detect an overwrite at the same path with the same trim. Split takes require manual review. Check the intended lines and select **Preview**. The preview summarizes the total duration change and affected clips.

**Replace takes** swaps the audio in place, keeping clip identity, track placement, custom shots and unrelated lines. When duration changes, later linked clips move and compatible linked shots resize. Split takes, mismatched speaker tracks, time changes across locked media, fixed cues, transitions or independent graphics can make a replacement ambiguous. Use **Append instead** for manual placement. A batch is one undo step.

New linked clips remember a fingerprint of the exact dialogue, character and script section. If you insert or move lines, **Replace selected linked takes** follows a unique match and shows its previous number. The edited sequence stays in cut order. For example, when you insert an unrecorded line at position 2, you can replace the old line 2 by selecting line 3. The new line stays pending. If the wording changes or the same dialogue occurs more than once, use **Append instead** for manual placement. Older untagged clips still rely on line numbers and speaker tracks. Check rows marked **verify line number** before applying.

**Full sync** uses the current script order and line numbers. It can change unrelated clips. A warning appears if the editor detects a shifted or changed linked line. Keep a separate copy if opening the edit in an older editor. That editor can discard the additional matching information when saving.

### Timing a missing line

Save the project, then select **Temp voice…** beside an unrecorded line. Generate and audition a timing read locally using Windows speech. On saved projects, a draft is cached in this installation by project path, script, line number, character, section and text. Reopening the same project can reuse the draft. Save As, another working copy or a changed line may require a new read.

Use **Append placeholder to Timeline** to add a linked timing clip at the end with the available default shot. It does not count as a confirmed recording and stays out of Raw Audio. Placed audio uses a separate file so regenerating or removing a draft leaves the cut intact. When your actual take is confirmed, use **Replace selected linked takes**. Check the Timeline for remaining **[Temp voice]** clips before delivery. When an export range includes active timing clips, starting an export or adding a job to the queue prompts you to review the lines. Cancel to replace them or explicitly include them to share a rough cut.

Newly placed timing reads carry a fingerprint of the line number, speaker, section and dialogue in the audio filename. The warning survives changing the clip label and collecting the project. Keep the generated filename intact. If the script changes under a placeholder, **Replace selected linked takes** will offer **Append instead**. Full re-sync warns before it can overwrite these lines. After replacement the clip keeps its dialogue fingerprint for future retakes.

## Finishing and generated shots

Use the text tool in empty timeline space to create a graphic above the picture, below any pinned caption tracks. Clicking a specific track still targets that track. Adding the layer and its track is one undo step.

For a video-driven show, review generated versions before assembling. If you explicitly picked a render that is missing or unreadable, assembly stops before changing the sequence and identifies the affected line. Restore the file or select another version, then assemble again. Automatic selection can still use another available render.

## Moving to another machine

- For a **fresh copy**, run [Copy Roundtable 2](Portable/Copy%20Roundtable%202.cmd) from the Portable folder. Choose a parent folder on a writable drive. The utility creates a new Roundtable 2 subfolder and refuses to merge into an existing installation. Pick the components you want before choosing the destination. The middle option includes SCAIL, OmniVoice, Fish S2, the personal transcription files and CorridorKey. Allow 90 GB for this option. Choose the full installation to add MiniMax H3 and allow 165 GB. For editing and local Whisper alone, allow 10 GB. All three include show assets and your original layout library. Projects, user settings, logs, temporary voices and ComfyUI job folders are excluded.
- To transfer **your current working installation**, close the editor and its render services and copy the whole Roundtable 2 directory, including data and projects. External media and absolute paths may still need relinking. A short path on the destination drive will help with long runtime filenames.
- For a command-line editor-only copy, use `powershell -NoProfile -ExecutionPolicy Bypass -File .\copy-editor.ps1 -EditorOnly` in the Portable folder. This creates a fresh editor-only installation.

## Portable layout

Keep the complete folder together in a writable location. It contains the executable, Qt plugins, FFmpeg, local Whisper models, GPU shaders, core assets and presets. Settings use local INI files. The application does not register itself as the .rtp file handler. Its automatic update check is disabled in this build.

The local package targets the Windows and NVIDIA configuration of this PC. Test on a second machine before relying on portability. The local personal package includes the SCAIL ComfyUI environment, six ComfyUI models, the BiRefNet base for ToonOut and the Gacha show presets. Keep the runtimes folder with the application. OmniVoice and Fish S2 have local runtimes in .voice-runtime. CorridorKey uses the runtimes, third_party and tools folders. Keep all three with the application. The full installation also discovers runtimes/MiniMaxH3/run_h3.bat. The SCAIL and H3 launchers stay separate. Explicit launcher settings take priority. Breeze weights, converted caches and external footage remain separate. Show templates may still link to original project media. Treat this installation as private.

The default ComfyUI launcher is discovered at `runtimes/ComfyUI_windows_portable/run_nvidia_gpu.bat` when the adjacent `python_embeded/python.exe` and `ComfyUI/main.py` exist. An explicitly configured launcher takes priority. Discovery does not start a server. Workflows still require their model files and custom nodes. The packaged SCAIL launcher retains the original 6 GB memory headroom and binds to this PC. A server already running on the configured address may be used instead. The offline test rendered a short synthetic shot through all three passes and decoded its transparency and sound.

## Building and verification

Run the scripts from the repository root on the configured development machine.

- `powershell -NoProfile -ExecutionPolicy Bypass -File .\ROUNDTABLE_2\editor-build.ps1` builds and stages the editor in a separate CMake tree. Add `-Verify` to build and run the Studio release checks, including the layout utility. For a focused change, build only the relevant test target alongside the editor. The initial CUDA build can take a while. The local compiler, Qt, FFmpeg, CUDA toolkit and dependency source caches are used for development.
- `powershell -NoProfile -ExecutionPolicy Bypass -File .\ROUNDTABLE_2\package.ps1` assembles the local portable package and runs a hidden GPU startup check. Asset seeding preserves pre-existing local files.
- To import the current original layouts for a fresh build, run `.\ROUNDTABLE_2\out\bin\Release\StudioLayouts.exe --import-original` after building. Package again for a new installation. Existing libraries are preserved during updates.
- `show-assets.ps1` stages personal show files where available. `pack-scail.ps1 -Source <original portable folder>` constructs a new local SCAIL runtime. It refuses to replace an existing installation. `tests/scail-check.ps1` starts and stops an isolated local server to check the workflow. Add -Render to exercise generation and cleanup. The pack script calls pack-toon.ps1 with a pinned local model snapshot.
- The faster development path runs `stage.ps1`, `verify.ps1` and `package.ps1 -ReferenceEngine` in order. It uses the editor's existing Release libraries with the new entry point and modified modules compiled separately. It depends on matching checkout headers and binaries.
- `powershell -NoProfile -ExecutionPolicy Bypass -File .\ROUNDTABLE_2\tests\portable-check.ps1` launches the packaged editor on disposable copies of local episodes, tests workspace changes and checks file hashes. It uses a restricted PATH on the development machine. The option `-BuildTree` selects the fast reference-linked executable instead.
- After the SCAIL pack, `pack-h3.ps1 -Source <H3 folder>` copies the separate H3 installation, verifies the eight weights and stages a private interpreter. `tests/scail-check.ps1 -H3` checks node registrations and model selectors. After the voice pack, `pack-crisper.ps1` materializes the existing cached snapshot for the personal option and checks imports. It leaves the consent decision untouched.
- `pack-tools.ps1` stages the two local voice workers and the CorridorKey runtime from existing installations on this PC. Run `python ROUNDTABLE_2/tests/worker-check.py --render` after the SCAIL check to exercise them on generic input. Run one GPU job at a time.
- `tests/delivery.ps1` renders and decodes an excerpt of each episode copy. Add `-Queue` to exercise the queue instead. `tests/copy-check.ps1` tests fresh-copy exclusions and collision handling.
- `tests/reference.ps1` runs the reference editor's existing test executables with private temporary output. `tests/audio-range.ps1` exercises its four-second audio export and decode on episode copies. Pass `-Studio` to either script to test the new libraries after building the comparison targets listed in [the verification notes](VERIFICATION.md).
- `python ROUNDTABLE_2/baseline.py` checks the source feature inventory. [Parity checklist](PARITY.md) tracks the remaining verification.

Both configurations now compile the editor and engine directly from the repository's `src` directory. Make changes there once. The portable build uses the root CMake option `ROUNDTABLE_PORTABLE_EDITOR=ON` and a separate build directory. This keeps the executable, settings and data separate while sharing editing, sync, rendering and project code. The normal configuration retains existing Windows settings and project paths. The workspace is under `src/ui/workspace`. The `ROUNDTABLE_2` folder retains the optional packaging scripts and workflow tests. Use the source build above for release checks. The reference-library path is only a development aid and requires matching libraries.
