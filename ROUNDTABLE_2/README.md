# Roundtable

[Launch Roundtable](../launch.vbs) · [Editor guide](EDITOR.md) · [Progress](PROGRESS.md) · [Verification](VERIFICATION.md)

The normal Windows editor now includes the upgraded workspace, Script Sync, linked takes and Shot Composer. Use the existing launcher. Existing project locations and settings remain in use. For an episode in progress, **File → Open Working Copy** opens a copy with the original media linked.

## Current editor

Your current Timeline layout stays in place. The portable package can also import the original layout during its first launch. Find the imported layouts under **Window → Workspaces → Original Roundtable**. Use **Sync to Timeline** for selected linked retakes, new manual copies or full assemblies. **Replace selected linked takes** can follow unique dialogue after line numbers change in new edits. For an older edit, check the line number and speaker before confirming. The **Temp voice** panel can now keep a draft with a saved project and append it as a linked placeholder.

[Copy Roundtable 2](Portable/Copy%20Roundtable%202.cmd) creates a fresh local copy. Choose the editor with show assets and Whisper, add the SCAIL and voice tools, or take the full set with MiniMax H3. Use **File → Collect Project and Media…** on a saved episode to gather linked media for a transfer. It leaves episode projects, settings and timing reads behind. To move your working installation, close the editor and retain the entire application folder, including data and projects. External media and absolute paths may need relinking.


## Working in this version

Use the left icon rail or **View → Pages**. The two routes use the same page selections.

- **Projects** keeps the searchable project list, recovery tools and project actions. Use **File → Open Working Copy** to work on a duplicate.
- **Characters** handles character files, downloads and conversions. **Shot Composer** has its own icon for show presets, layers and defaults.
- **Script Sync** keeps script import, recordings, transcription and matching together. Assign a speaker when the filename does not identify them. Confirm only the lines you have completed. For later recording sessions, **Add new confirmed lines to end** adds just the fresh lines and keeps them linked for retakes. Use **Temp voice** to audition or place a timing read for a missing line.
- **Timeline** keeps the source and program monitors, Properties and the Project Bin. Select a clip to change its shot in Properties. The full recordings appear in the Raw Audio folder. Export warns when an active temporary read falls in the selected range.
- **ComfyUI** retains local generation. See [the motion workflow and comparison](MOTION.md) for the tested SCAIL path and possible alternatives.

## Source and builds

The application entry point is `src/main.cpp`. The workspace lives in `src/ui/workspace`. Both installed and portable configurations build the same `roundtable` target. Use the desktop project's existing build instructions for normal development. This folder contains packaging, compatibility entry points, workflow checks and earlier design studies. The old portable filename is retained for existing shortcuts and scripts.
