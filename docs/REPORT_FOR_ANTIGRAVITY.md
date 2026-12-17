# CrossFire Reborn: report for the Antigravity side (original author)

Period: 2026-12-13 .. 2026-12-17. The original project (`Antigravity\CrossFireReborn`) was NOT modified; all work is in a working copy (`CrossFireReborn_Claude`, local git, 23 commits, nothing pushed).
Numbers marked "docs" are taken from the working copy's documents (`docs/ANALYSIS_AND_PORT.md`, `docs/MGPU_LAYER_DESIGN.md`) written while measuring; numbers from the last days were measured directly. Nothing here is from memory unless said.

## 1. Verdict in five lines

1. When the application controls the split itself (own renderer, DX12 explicit multi-adapter on the CrossFire-linked adapter), two R9 270X do give +50..+90% and the video memory of both cards really adds up (synthetic scenes, section 4).
2. A transparent layer that makes an unmodified real game use both cards gave NO gain on any real game tried (Cyberpunk 2077 analysis, Brick Rigs, Sons Of The Forest) and often a loss.
3. The driver's own CrossFire (AFR) does not help the modern game tried (Sons: 26-29 FPS single card, 9-15 FPS with the "compatible" AFR profile, flicker). AMD's explicit CrossFire API (AGS) is reported as unsupported by this card pair and driver.
4. The limits are structural: second card on PCIe x4 through the chipset, one-way memory access between linked nodes, passes of real engines that depend on data written by the other card in the same frame, and a working set that is mostly buffers and render targets.
5. What is worth keeping is not the multi-GPU claim but telemetry, honest per-card memory accounting, real FSR 1.0, texture trimming under VRAM pressure, and the measurement tools.

## 2. What the original did, and what was found (first step of the fork)

From `docs/ANALYSIS_AND_PORT.md` section 4 and the README of the fork:
- Vulkan layer "shadow AFR": no FPS gain (the frame of GPU 1 does not reach the swap chain); the "VRAM extension" budget was inflated while real allocations stayed on GPU 0; FSR was RCAS only with a CPU wait. -> all three switched off by default in the fork (`CFR_EXPERIMENTAL_MULTI_GPU=1` brings them back), the scheduler publishes only Single GPU unless a real mode passes a trial.
- Dual Render in the test renderer copies through system memory synchronously (19-24 ms per frame on the dev PC with an iGPU).
- Added in the fork: a new overlay UI on the same view-model and IPC, real FSR 1.0 EASU+RCAS (numerically tested on a real GPU), memory priorities (VK_EXT_memory_priority), mip trimming of big textures under VRAM pressure, an AFR pipeline with a watchdog (pixel-exact with Single GPU on the test scene), mode selection by measured FPS, a "two-card measurement" report.

## 3. Hardware and method

Target pair: 2x AMD R9 270X (GCN 1.0, 2 GB each, CrossFire bridge; second card on PCIe x4 through the chipset), ASUS PRIME Z270-P, i5-7500 (4C/4T), 15.9 GB RAM, Windows 10, driver 27.20.20913 (Radeon Software 22.6.1). The dev PC of the first days was GTX 1060 + HD 630 (numbers from there are not representative of the pair).
Measured on the pair: node 1 -> node 0 copy by push 3.12 GB/s; the second card reads system memory at ~3.2 GB/s, the first at ~12.7 GB/s; a 1280x720 colour+depth round trip through system memory ~8 ms.
Valid method: switch the second card on/off live at one spot of one game session; comparisons across places or sessions gave false small gains once.

## 4. What worked (application-controlled, DX12 linked nodes, CrossFire ON) - docs

- Linked adapter: with CrossFire on, the driver exposes the pair as ONE DXGI adapter with two nodes (`GetNodeCount()=2`, `CrossNodeSharingTier=2`).
- AFR across nodes on a compute scene (1080p, ~25 ms/frame single): 40.0 -> 74.9 FPS (+87%), image identical (0 differing pixels). Only "push" works (node 1 copies its frame into a node-0 buffer); "pull" by the node-0 queue is slow.
- Remote memory probe: node 1 reads/writes node 0's memory (reads at 2.1 GB/s); node 0 cannot read node 1's memory (wrong data).
- Split by object ownership (each node stores and draws its own objects; node 1 pushes colour+depth, 16.6 MB, node 0 merges by depth): 2400 MB of textures at 1200 MB per card, +93%, picture matches the reference.
- Sponza scene (Forward+, 512 lights, shadows, 1080p): one card 55.0 FPS; two cards static split 86.1 (+57%); dynamic balancing by measured per-material GPU time 94.5 (+72%), flying camera 90.7 vs 52.9 (+71%).
- Memory pooling on a real scene (synthetic 4096 textures, 2128 MB set): one card 2280 MB used at a 1723 MB budget (~557 MB spilled), 51.6 FPS; two cards 1351 + 1136 MB, both in budget, 78.4 FPS (+52%).
- Layer prototype (stage 3) on an unmodified test program (`CrossFireDx12SceneM3`): screen-region split (node 0 top, node 1 bottom), 1080p +66%, dynamic boundary +66..+77%; shadows and culling duplicated; no memory gain (full copy on both nodes).
Conditions: opaque geometry, own scene, per-frame independence or known resource ownership, no history buffers, no bindless, no passes reading neighbours of the split line.

## 5. What did not work on real games

### Cyberpunk 2077 (DX12, hook + trace, 1080p with internal 720p) - docs
- Per frame: 4623 draws, 165 ExecuteIndirect, 77 compute dispatches, 134 aliasing barriers, 57 639 placed resources, bindless array of 13 706 textures, 29 Signal / 18 Wait on the direct queue. Main thread of the game 74-86% of one core.
- Time shares on one R9 270X (20 FPS, 47-52 ms per frame): 66-69% in 1280x720 passes, 12% shadow maps, 15-16% a 128x128 set, 3-7% small. Ceiling of screen-region split by the formula ~+49..+53% before transfer, duplicated shadows, seams, history transfer.
- VRAM 1.8 GB against a 1.67 GB budget, ~2 GB spilled: the game is memory-bound; the region split keeps a full copy on both nodes and does not help that.
- Memory pooling in a generic layer is not possible: access between nodes is one-way, spilling to node 1 is slower than spilling to RAM (3.12 vs 12.7 GB/s), and texture sets per draw are not visible (indices come from GPU-side buffers).

### Brick Rigs (UE4.27, D3D11) and Sons Of The Forest (Unity, D3D11), 2026-12-16
A D3D11 layer (twin device on the other card, mirrored objects, split textures, dynamic-buffer mirroring, per-pass depth merge, tracking of GPU-written inputs) was built and run on both games.
- Brick Rigs, map on ultra: card B at ~16% of draws -> the merge costs ~30 ms per frame, FPS fell 48 -> 8-14; with B off live 48; live toggling off/on/off/on 48.2 / 49.1 / 50.4 / 46.3.
- Sons, forest, same spot, live toggling B off/on/off/on: 27.0 / 26.2 / 26.3 / 26.1 FPS. Card A 3D engine 95%, card B 4%. 86% of the draws that could go to B read data card A writes in the same frame; blockers are few (a 512x512x5 array 10 MB, two 1x1 R32_FLOAT exposure textures, a 15 KB buffer).
- Sons video memory: card A 1951/2048 MB with 379 MB spilled; data seen ~3 GB = buffers 1669 MB, render targets/depth/UAV 831 MB, textures ~650 MB. Texture pooling alone cannot fix it.
- Per-pass GPU time on Sons (9719 frames, card A): shadow atlas ~4% (0.9-1.0 ms), geometry ~20% (4-5 ms), full-screen/compute ~56% (12.7 ms); sum 22.6 ms vs 31.7 ms wall. Offloading shadows to card B would free <=1 ms against a ~3 ms copy.
- Driver CrossFire on Sons: no profile 26-29 FPS, second card idle; profile "AMD CrossFire Mode = compatible" 9-15 FPS (both cards busy 39%/53%), flickering picture and cursor; the other modes (tried by the user) same or worse. In-game AA was already off.
- AGS explicit CrossFire API probe (`CrossFireAgsProbe`, AGS 6.3.1): AGS sees both cards (GCN 1), `crossfireAPI supported = 0`, active GPUs for the app = 1 in every mode; second card 0% busy; disable/driver/explicit all 14.1 FPS at 1080p. A ping-pong history counter came out exact (120/120) but at single-card speed.

### Other projects found on the web (READMEs only, not run; commit dates not seen)
Lucid Hydra (per-game list, mixed cards gave next to nothing); DX12 explicit multi-adapter (needs game cooperation, ~2 ms transfer cost reported by Oxide); `ogiwrghs/dxvk-mgpu` (screen split by height with mirrored commands: Fire Strike 4K +46%, BeamNG 4K ~+2%, BeamNG 1080p -27% on two GTX 1080 Ti x16+x8); `QuayeWorks/DualGPU-AFR` (no numbers, "resource synchronization is the primary challenge in real engines"). No general working tool for arbitrary games was found.

## 6. Why (structural)

1. A transparent layer cannot know a draw's resource set (bindless, GPU-written indices) or which data a pass reads from the other card in the same frame; a safe layer keeps everything on both cards -> no memory gain, and every shared result must travel over x4.
2. Real passes are mostly screen-space/compute work that reads the G-buffer of the same frame (tens of MB at 1080p); moving it between cards costs more than it saves.
3. Memory: the working set (3 GB in Sons) is mostly buffers and render targets; spilling to RAM over x16 is faster than reading from the other card over x4; AFR needs a full copy on each card.
4. The two successful setups are exactly the ones where the application decides the split and its resource ownership.

## 7. Suggestions for the original project

1. Drop the claim that a transparent layer speeds games up on two cards; keep multi-GPU as a research/diagnostic mode with the measured numbers above.
2. Keep and polish what does not depend on the second card: telemetry, per-card VRAM accounting, FSR 1.0 EASU/RCAS, mip trimming under pressure (the one real, still unmeasured lever: ~340-380 MB spill on Sons), memory priorities, the overlay.
3. If two-card rendering stays a goal, make it an application-side technique: a sample/SDK renderer on the DX12 linked adapter (push model, ownership split, dynamic balance by per-material GPU time), not a layer for existing games.
4. Always test with live on/off toggling at one spot; make any "observation" mode pass resource creation straight through.
5. Tools worth reusing: `CrossFireFpsLog` (winmm proxy FPS counter that works with one visible adapter), per-pass GPU timing (`CFR_DX11_TIMING`), blocker list and memory breakdown (`dx11_dump_now.txt`), `CrossFireDx12Hook` trace, `CrossFireAgsProbe`.

## 8. Not tried

- Screen-height split with only colour transferred (dxvk-mgpu style) in D3D11; measuring the cross-frame dependencies of Sons to size a self-made AFR; mip trimming on a single card in Sons with a measured FPS effect; War Thunder / Watch_Dogs 2 with the driver CrossFire (the user says War Thunder has not supported CrossFire for a long time; Watch_Dogs 2 unchecked); newer cards with XDMA and a faster second slot (the R9 270X bridge pair and x4 slot are the likely limits).

## 9. Where things are

Working copy `CrossFireReborn_Claude`: layer `core/dx11layer/MgpuDx11.cpp`, FPS proxy `core/dx11layer/FpsLog.cpp`, DX12 hook `core/dx12hook`, test scenes `core/tests/scene`, AGS probe `core/tests/ags_probe.cpp` (AMD AGS 6.3.1 files in `third_party/ags`, MIT licence). Write-ups: `docs/ANALYSIS_AND_PORT.md`, `docs/MGPU_LAYER_DESIGN.md` (sections 1-18.3), traces in `docs/traces`. Latest commit `876f671`.
