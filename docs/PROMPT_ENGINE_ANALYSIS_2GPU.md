# Prompt: analyse a game engine and add support for a second GPU

Copy everything below the line into a new agent session (working directory: the CrossFire Reborn project copy).

---

## Role and goal

You are a graphics/systems engineer. Analyse a closed DirectX 12 game engine (first target: Cyberpunk 2077, GOG build,
`C:\Games\Cyberpunk 2077\bin\x64\Cyberpunk2077.exe`) and find out whether, and how, a second GPU can be used for real
rendering work. Deliver measured facts first and an implementation only for the parts that the facts support.

Project goal (from the owner): two cheap 2 GB cards (2x Radeon R9 270X, GCN 1.0) should work *differently* so that the
pair behaves like 3-4 GB of video memory and gives at least +70% performance. We build our own system, we do not rely on
the legacy driver CrossFire (AFR profiles).

## Hardware and environment (facts, do not re-derive)

- CPU i5-7500 (4 cores, 4 threads), Z270 board with the second card on PCIe 3.0 x4 through the chipset, CrossFire bridge installed.
- With CrossFire ON the AMD driver exposes ONE DXGI adapter with `GetNodeCount()==2` (linked adapter). With CrossFire OFF there are two adapters. Vulkan shows two devices, no device groups.
- Measured node-to-node copies (verified by reading the destination back): node1 -> node0 push 3.1 GB/s (copy queue), node0 -> node1 push 2.75 GB/s. Pulling (node 0 reading node 1 memory) returns WRONG data; node 1 reading node 0 memory is unreliable. Only PUSH writes are valid. The 3.1 GB/s equals the x4 slot limit (card 1 <-> system memory is 3.2-3.3 GB/s; card 0 <-> system memory is 12.7 GB/s). The bridge does not raise the speed.
- Working proofs in our own renderer (`core/tests/dx12_split_test.cpp`, demo `core/tests/dx12_dual_demo.cpp`): split rendering by object ownership over the two nodes gives identical pictures, +94% FPS (40 -> 78), and 2400 MB of textures held as 1200+1200 MB. AFR over nodes with independent frames gives +87%.
- Build: MinGW from `.toolchain\mingw64\bin` (put it first in PATH), CMake+Ninja, build dir `%LOCALAPPDATA%\Temp\cfr_core_build2`. Ad-hoc g++ needs `TMP=TEMP=C:/Users/Public/cfr_tmp` (Cyrillic temp path). `.toolchain` is a junction to the original project: never write into it. The original project at `G:\Users\Documents\Antigravity\CrossFireReborn` must NOT be modified.

## What the DX12 hook already gives (`core/dx12hook/Dx12Hook.cpp`)

Proxy `version.dll` installed into the game folder with `scripts\install_dx12_hook.ps1` (uninstall script exists). It logs to `%LOCALAPPDATA%\CrossFireReborn\dx12_hook.log` every 10 s: FPS, 1% low, VRAM used/budget, memory spilled into system RAM, call counters, render targets per frame, CPU load per thread, "AFR dependency" (MB written by the GPU in frame N and touched again in frame N+1). Switch files next to the exe: `cfr_dx12_residency_off.txt` (disable residency priorities), `cfr_dx12_timing.txt` (per-batch GPU timestamps; this one made the GPU hang in a real benchmark: the driver watchdog reset amdkmdag, so treat injection of work into the game's queues as dangerous).

## Facts already measured on Cyberpunk (1080p, benchmark, 1 card, ~26-30 FPS)

- GPU-bound, not CPU-bound: busiest thread 72-84% of one core.
- 4225 draws, 82 dispatches, 160 ExecuteIndirect per frame; 5 queues (3 direct, 1 compute, 1 copy); about 1.27 M descriptors in 7 shader-visible heaps; placed resources in heaps (Device4/8/10 APIs); no ray tracing.
- 86% of direct-queue time is in batches that mix draws and compute; only ~12% is pure draw batches.
- The frame writes ~1.2 GB and ~550 MB of it is touched again in the next frame (history, TAA/FSR). Real VRAM use 1.8-1.9 GB against a 1.6 GB budget, 1.3-2.4 GB spilled to system RAM.
- Game calls `SetResidencyPriority` itself; raising priorities did not help. No PIX markers.
- Binary strings (read-only scan of the exe): the engine is a render graph with ~165 `CRenderNode_*` nodes (RenderShadowCascade, RenderLocalShadowMaps, SetRenderTargetsGBuffer, RenderLightsIntegrate, GlobalIllumination, ScreenSpaceReflections, VolumetricFog, ApplyFSR2/FSR3/DLSS, ApplyBloomAndTonemapping, Present, ...), `Submit_RenderGraphCamera_*`, it uses the open-source D3D12MemoryAllocator (`PoolD3D12Allocator`), and contains no mGPU/NodeMask/CrossFire code.
- Conclusions already reached: AFR cannot work (frame N+1 depends on frame N and 550 MB would cross a 3 GB/s link); screen split (SFR) can only help the ~12% pure-draw part; splitting by objects is not possible from outside because of bindless descriptors and GPU-written indirect arguments.

## Tasks

1. **Map the frame graph from the binary and at runtime (read-only first).**
   - List the `CRenderNode_*` / `Submit_*` names with their order and relations; find where the render graph is built and executed (RTTI, string xrefs, vtables). A disassembler/Python tooling may be needed: ask the owner before downloading anything.
   - Hook `ID3D12Object::SetName` / `SetPrivateData(WKPDID_D3DDebugObjectName)` and log resource names; join them with the per-frame write/read sets so every big resource is tied to a render node (G-buffer, shadow maps, history, probes, volumetrics).
   - Produce a table: node -> GPU ms (use a safe method, see below), resources read, resources written, bytes, depends-on (previous nodes and previous frame).
2. **Find self-contained work.** A candidate for the second card must have small inputs, small outputs and no tight dependency on the rest of the frame (or must be independent of the current frame). Rank candidates by `GPU ms saved - transfer ms` using 3.1 GB/s (x4) and an assumed 6.3 GB/s (x8/x8).
3. **Prove or kill each candidate with a measurement before writing the engine integration.** For every candidate write a small standalone test (like `dx12_split_test.cpp`) that reproduces the pass cost, the transfer cost and verifies the data bit-exact with a reference.
4. **Only if a candidate shows a net gain >= 15%**, design the integration: node masks, which resources get a copy on node 1 (CreationNodeMask/VisibleNodeMask), push-only transfers on node 1's copy queue, fences between nodes, fallback to single card on any failure, switch file to disable.
5. **Report honestly**, in Russian to the owner: what works, what does not, with the numbers. If nothing qualifies, say so and recommend where the idea does work (our own renderer; engines with source access; games with official mGPU).

## Hard rules

- Never modify the original Antigravity project, never write into `.toolchain`.
- Do not publish, push or commit without the owner's explicit "ok". Commit messages in English; git author `FerumXL`, `FerumXL@users.noreply.github.com`; no personal data in outside services.
- Do not kill processes you did not start (the owner's game, overlay). Do not leave the game folder modified: every file you add there (`version.dll`, `cfr_*.txt`) must be removable by the uninstall script, and say which are installed.
- No online games and no anti-cheat titles (Roblox, Fortnite, Valorant, Apex, CS2, BattlEye/EAC games): do not hook them, risk of bans.
- Do not inject extra command lists/queries into the game's queues without a safe test: it caused a GPU hang (TDR) before. Prefer observation, offline analysis and standalone reproductions.
- Ask before any download. Waiting via `sleep` is blocked in this environment: read logs instead.
- Report in Russian, short and plain, with numbers; do not claim a result that was not measured. No frame generation or other "fake frames" solutions: the owner wants real rendering.

## Definition of done

A written report in `docs/` with the frame-graph table, the ranked candidates, the measured transfer/compute numbers, a clear yes/no per candidate, and (only for candidates that passed) working code with tests and an on/off switch. If no candidate passes, the report states that with the evidence and the next best direction.
