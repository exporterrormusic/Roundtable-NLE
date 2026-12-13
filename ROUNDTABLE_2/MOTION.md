# Motion transfer for Gacha is Suffering

## Recommendation

Keep the current SCAIL 2 default. Compare Wan-Animate-2 Distillation first for a local workflow. Compare Vidu S3 Editing for hosted character replacement only if sending footage to a service is acceptable. No footage was sent to a provider. Neither alternative has a measured speed advantage on this workstation.

## What the editor needs

A performance comes from the trimmed recording. Its timing, gaze, eyebrows, mouth, hands and body motion matter. The wide and close references supply appearance. The show can supply an expression, per-shot framing, a seed, a chosen take and extra frames to trim off the end. A usable result needs the following.

- Preserve the selected dialogue and timing across cuts, including lines shorter than three seconds. Allow retries without disturbing previously accepted versions.
- Isolate the animated figure from the green stage. Preserve hair edges and interiors. Deliver 1280 × 704 transparent ProRes 4444 and separately usable audio to the editor. Validate the alpha over dark and light backgrounds.
- Use the existing shot review and assembly path, wide and close background framing, trim handles and manual adjustments. Changing engines should leave existing renders usable.
- Measure total time from a prepared source clip to an editable, accepted shot. Include model loading, transfer, segmentation, encoding and retries.

This follows the actual local [workflow converter](../src/ui/panels/comfy/ComfyWorkflow.cpp), [queue](../src/ui/panels/comfy/ComfyRunner.cpp), [assembly](../src/ui/panels/comfy/ComfyPanelAssemble.cpp) and [shot settings](../src/core/ai/ShotPipeline.h). The private workflow uses a quantized LightX2V-merged SCAIL 2 checkpoint, 16 fps in the test, eight generation steps and a three-pass batch. The [SCAIL 2 reference](https://github.com/zai-org/SCAIL-2) explains the driving-video and character-reference design.

## Candidates

| Option | Fit | Limits to test |
| --- | --- | --- |
| [Wan-Animate-2](https://github.com/Wan-Video/Wan-Animate-2/blob/main/README.md) | Direct video input. The released distilled model runs ten steps with guidance disabled. A [ComfyUI template](https://github.com/Comfy-Org/workflow_templates/blob/main/templates/video_wan_animate2_distilled.json) already exists. | The sample workflow produces 81 frames at 24 fps per window. Check longer dialogue, stitching, seed repeatability and green-screen extraction. The research description of Lite is separate from the released distilled weights. |
| [Vidu Stream](https://www.vidu.com/vidu-stream) | [Editing](https://www.vidu.com/vidu-stream/docs) accepts uploaded video plus subject and background references. The [asynchronous file API](https://platform.vidu.com/vidu-stream/doc/vidu-s2-editing/async/introduction) describes subject replacement that retains source motion and duration. | “Offline” in the guide means a queued hosted job. The guide lists several resolutions. The linked endpoint documents 540p at 24 fps and MP4. Verify the exact account and model version before planning for HD. No documented transparent ProRes guarantee in those pages. Preserve original audio and budget for extraction. |
| [Vidu Motion Control](https://platform.vidu.com/docs/api-reference/solutions/effects/motion-control) | A driving clip and target image map directly to the editor’s inputs. | Its documented 3–30 second input range requires a strategy for very short reactions. Hosted. |
| [MiniMax H3](https://github.com/MiniMax-AI/awesome-minimax-h3-integration/blob/main/docs/run-h3-locally.md) | The editor already has a separate tracked-swap workflow. Use it as a comparison where keeping source composition matters. | Its own model set and runtime are required. Test GPU and system memory alongside the editor. |
| [LTX-2.3 motion tracks](https://huggingface.co/Lightricks/LTX-2.3-22b-IC-LoRA-Motion-Track-Control) | A local experiment for broader movement control. | Motion tracks alone do not establish dialogue-level mouth, eye and identity fidelity. Lower priority. |

## Comparison procedure

### Local result on December 13, 2026

An isolated cold launch of the personal SCAIL installation processed an original calibration figure and a 17-frame video with a generated tone. The first attempt exposed an unbundled BiRefNet dependency during cleanup. After adding the local model and its loader, the same test passed with a new offline cache. The successful run used an RTX 4090 while other development work was running.

| Phase | Wall time |
| --- | ---: |
| Reference, tracking, text and audio preparation | 134 s |
| Generation | 98 s |
| Cleanup, file transfer and remaining checks | about 22 s |
| Total including the fixture and verification, after server startup | 253.8 s |

The editor produced 17 frames of 1280 × 704 ProRes with a varying alpha channel and PCM audio. FFmpeg decoded both streams. The text encoder ran on the CPU. A warm batch is needed to separate one-time model startup from per-shot costs. The result says nothing about real character fidelity. Its most useful implication is to benchmark preparation alongside the diffusion model.

### Comparing alternatives

Use identical source intervals and the same approved references. Include a short reaction, a wide gesture crossing the face, a tight speaking close-up, a held pose and a long line with a turn. Test a cold launch and a warm batch. Report preparation, sampling and finishing separately. Compare elapsed seconds per accepted second, VRAM, retries and any online cost. Preserve the original take until its replacement passes frame count, audio alignment and a visual review. Existing short synthetic tests exercise the pipeline only.
