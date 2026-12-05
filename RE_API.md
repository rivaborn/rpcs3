# RE API (rivaborn fork, branch `re-api`)

Telemetry for reverse engineering, added to RPCS3 for the PS3 static-recompiler projects. It is the PS3 counterpart
of the RE API in the Eden and Lichii forks (Switch): same protocol, same command names and reply shapes where a
command exists in both, so the same clients work. Branch `re-api` = upstream `master` (`26c0f450b`) + this.

## Switches (environment variables)

| Variable                        | Effect                                                                                                                                                                                                                                                                                                |
| ------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `RPCS3_RE_API_PORT=<n>`         | starts the server on `127.0.0.1:<n>`; unset: nothing starts, every hook costs one relaxed load                                                                                                                                                                                                        |
| `RPCS3_RE_HLE=1`                | the HLE function / syscall recorder runs from boot (with the port set)                                                                                                                                                                                                                                |
| `RPCS3_RE_COVERAGE=1`           | coverage from boot (with the port set; needs the LLVM PPU decoder)                                                                                                                                                                                                                                    |
| `RPCS3_HEARTBEAT=<sec>`         | a log line every N seconds (channel `RE` in `RPCS3.log`): state, title, flips, fps, threads, recorder sizes                                                                                                                                                                                           |
| `RPCS3_AUDIO_PORT_WAV=<prefix>` | each cellAudio port as the game wrote it (all channels, before the level and the downmix) to `<prefix>.port<n>.wav`, 48 kHz float, one block per mixed period (M18; ps3recomp `LARECOMP_AUDIO_PORT_WAV` writes the same files)                                                                        |
| `RPCS3_WB_TRACE=<file>`         | one line per write-back fault that flushed: time, RSX frame and ms since its end, thread, address, handshake and flush ms, each section's copy age, submitted or not, done by the GPU at the fault (ps3recomp M19; the same line as its `LARECOMP_WB_TRACE`, read by coding_workflow's `wb_trace.py`) |
| `RPCS3_DRAW_TIMELINE=<file>`    | one line per frame at its flip method: frame ms, draws, and at the 1st, every 100th and the last draw the ms since the flip method and the RSX's FIFO idle so far (ps3recomp M19, `LARECOMP_DRAW_TIMELINE`; `draw_timeline.py`); keeps the method hook on                                             |

## Protocol

TCP on `127.0.0.1:<RPCS3_RE_API_PORT>`. One command per line, one JSON object per reply (`"ok":true|false`,
`"error"` on failure). The server has its own thread, so commands work while the game runs. One client at a time.

| Command                                                 | Reply / effect                                                                                                                                      |
| ------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------- |
| `help`                                                  | the command list                                                                                                                                    |
| `status`                                                | `state` (running, paused, ready, starting, stopped), `title_id` (also as `program_id`), `title`, `ppu_decoder`, `flips`, recorder flags and sizes   |
| `modules`                                               | every loaded PPU module: the EBOOT (`kind` main), each PRX and overlay: `name`, `path`, `base`, `end`, `segments` (addr, size, end)                 |
| `threads`                                               | PPU threads: `id`, `name`, `state` (cpu flags), `cia`/`pc`, `lr`, `r1`/`sp`, `priority`, current HLE `function`; SPU threads: `id`, `name`, `state`, `pc` |
| `backtrace <tid>`                                       | frames with `module` + `offset`: the pc, the LR register, then the r1 back chain (LR saved at 16(back chain)), walked by hand in guest memory     |
| `read <addr> <len>`                                     | `hex`, up to 1 MB, checked reads (`vm::try_access`, 4 KB pieces): an unmapped byte gives an error                                                    |
| `find <start> <end> <hex> [max]`                        | addresses where the bytes occur (readable memory, 64 KB pages, default max 256)                                                                     |
| `pause`, `resume`                                       | `Emu.Pause` / `Emu.Resume` on the main thread; the reply waits (2 s at most) for the state                                                          |
| `hle start\|stop\|reset\|count\|dump <path>`            | the HLE function + LV2 syscall recorder (below)                                                                                                     |
| `coverage start\|stop\|reset\|count\|dump <path>`       | PPU code that ran, as LLVM block entries (below)                                                                                                    |
| `screenshot <path.png\|path.bmp>`                       | the renderer's next presented frame (the same capture as the GUI's screenshot key), at the game's resolution; waits up to 10 s                      |
| `pad <button> down\|up\|tap [ms]`                       | holds/releases a player 1 button (`cross circle square triangle start select up down left right l1 r1 l2 r2 l3 r3 ps`); `tap` default 150 ms        |
| `pad ls=<x>/<y>\|rs=<x>/<y> down\|up\|tap [ms]`         | holds a stick at x, y (0..255 each, 128 the centre; ps3recomp's control-port names); `up` gives the stick back to the controller                    |
| `rsx [reset]`                                           | since the last `rsx reset`: frames, the last 600 frame times (mean, p50, p95, p99, max), write-back and RSX frame statistics (below)                |
| `probe add <addr> [max]\|del <addr>\|list\|clear\|dump <path>` | logs r0-r31, lr, ctr, cr and the thread at each hit; the game runs on (below)                                                               |
| `drawlog <path> <frames>`                               | one line per draw for that many frames from the next flip (`RE/drawlog_line.h`: the same line as ps3recomp's control-port `drawlog`)                |
| `watch <lo> <hi>`                                       | every RSX access-violation fault in the guest window (at most 4 MiB) logged (`RE:` lines) with the 4 KiB blocks the handler changed (write-back) |

### `hle`: HLE functions and syscalls

Each call is counted by (kind, function, caller LR). The first time a key is seen it keeps the thread name, the pc and
8 frames: the LR, then the r1 back chain read from guest memory (never RPCS3's own callstack dump: on Lichii the
emulator's backtrace on the dispatch path crashed the game, coding_workflow TL-115). `dump` writes a JSON array, one
object per call site, in the shape of Eden's `ipc dump`:

```
{"kind":"hle","service":"cellSysutil","module":"cellSysutil","function":"cellSysutilCheckCallback",
 "nid":"0x189a74da","command":412775642,"lr":"0x...","lr_module":"EBOOT.BIN","lr_offset":"0x...","pc":"0x...",
 "count":1234,"thread":"PPU[0x1000000] main_thread","backtrace":[{"address":"0x...","module":"...","offset":"0x..."}]}
{"kind":"syscall","service":"lv2","module":"lv2","function":"sys_ppu_thread_create","syscall":52,"command":52,...}
```

- **HLE** means a function RPCS3 implements in C++ (a `REG_FNID` in `Emu/Cell/Modules`). Many firmware libraries are
  run **LLE** by default (the PRX from the installed firmware is loaded and recompiled: liblv2, libsre, libfiber,
  libl10n, ... see "Libraries Control" in the config and the `modules` list). Calls into an LLE library are guest
  code calling guest code: they are not recorded here; they show in `coverage`, and the syscalls those libraries
  make are recorded.
- The hook is in `BIND_FUNC` (`Emu/Cell/PPUFunction.h`), which every HLE function and every syscall body goes through;
  HLE functions are told apart by their address in the function manager's area (`ppu_function_manager::is_func`),
  syscalls are recorded in `ppu_execute_syscall` (`Emu/Cell/lv2/lv2.cpp`) with their number.

### `coverage`: code that ran

RPCS3's PPU LLVM recompiler compiles whole modules ahead of time (and caches the objects), so a compile-time hook
would list code that was compiled, not code that ran. Instead every translated unit (RPCS3 translates basic blocks
as separate LLVM functions, `__0x<addr>`) starts with:

```
if (volatile load u8 ppu_thread::re_hook) call __re_block(ppu, block address, r0, r1, r2)
```

(`PPUTranslator::Translate`). `re_hook` is 0 unless coverage or a probe is on (`coverage start` sets it in every PPU
thread; new threads copy `re_api::g_block_hook`). `__re_block` marks the block in a bitmap (one bit per 4 bytes below
0x40000000, a set above) and appends it to the list the first time. `dump` writes the block entry addresses, sorted,
as little-endian u32 (Eden writes u64 instruction addresses; here one address per block that was entered).

- The hook is compiled into every block of the fork's builds, so their PPU cache objects are named
  `v9-kusa-re1-*.obj` and are never mixed with an upstream build's cache (same folder, other names).
- **Needs `PPU Decoder: LLVM`** (the default). Under the interpreters `coverage start` replies with an error.
- Code run by RPCS3's interpreter fallback inside an LLVM run (`ppu_recompiler_fallback`, functions the analyser
  did not find) is not seen. SPU code is not covered.

### `rsx`: frame times and the write-back

The numbers ps3recomp's runtime reports at the same places (its `LARECOMP_RSX_FRAME_LOG` and heartbeat), so the two
are compared moment by moment:

- `frames`, `mean_ms` .. `max_ms`: texture-cache frame ends (one per flip) and the time between them.
- `flushes`, `hard_faults`, `unavoidable`, `mispredictions`, `speculations`: the texture cache's per-frame counters,
  summed (the ones the debug overlay prints as "Flush requests: N = hard faults, unavoidable, misprediction(s),
  speculation(s)"), read in `vk::texture_cache::on_frame_end` before they are reset.
- `faults`, `fault_ms`: CPU accesses to RSX-protected memory (`rsx::g_access_violation_handler`) and their time.
- `rsx_frames`, `draws`, `submits`, `setup_ms`, `vertex_ms`, `texture_ms`, `draw_ms`, `flip_ms`, `fifo_idle_ms`: the RSX
  thread's frame statistics (`rsx::thread::on_frame_end`); the times only with the debug overlay on (it turns RPCS3's
  profiler on), `fifo_idle_ms` the time the FIFO was found empty.

With `RPCS3_HEARTBEAT` a second line, `heartbeat rsx:`, gives the write-back counters per period.

### `probe`

- LLVM decoder: a probe hits only at a block entry (an address that `coverage` lists). It uses the same block hook,
  so every block entry pays a call while any probe exists.
- Interpreter decoders: the instruction's handler is replaced (as `ppu_breakpoint` does), so any instruction works.
- `max` removes the probe after that many hits (0: never). `dump` writes one JSON object per hit:
  `{"address","thread","r":[r0..r31],"lr","ctr","cr"}`.

## Hooks (file:line on branch `re-api`)

| Where                                                                                                                                      | What                                                                                      |
| ------------------------------------------------------------------------------------------------------------------------------------------ | ----------------------------------------------------------------------------------------- |
| `rpcs3/Emu/RE/re_api.{h,cpp}`                                                                                                              | the server, the recorders, the commands                                                   |
| `rpcs3/Emu/System.cpp:434` (`Emulator::Init`)                                                                                              | `re_api::start_if_requested()`                                                            |
| `rpcs3/Emu/Cell/PPUFunction.h:15` (`BIND_FUNC`)                                                                                            | HLE function entry: `g_hle_on` relaxed load, then `on_hle_func`                           |
| `rpcs3/Emu/Cell/lv2/lv2.cpp:1313` (`ppu_execute_syscall`)                                                                                  | syscall entry: `g_hle_on` relaxed load, then `on_syscall`                                 |
| `rpcs3/Emu/Cell/PPUTranslator.cpp:241-255` (`Translate`)                                                                                   | the LLVM block prologue: `re_hook` byte load, call `__re_block`                           |
| `rpcs3/Emu/Cell/PPUThread.cpp:3446-3490`                                                                                                   | `ppu_re_block` (target of `__re_block`), interpreter probe handler `ppu_re_probe_set`     |
| `rpcs3/Emu/Cell/PPUThread.cpp:5218`, `:5858`                                                                                               | `__re_block` in the LLVM link table; cache object names `v9-kusa-re1-*`                   |
| `rpcs3/Emu/Cell/PPUThread.h:393`                                                                                                           | `ppu_thread::re_hook`                                                                     |
| `rpcs3/Emu/RSX/VK/VKPresent.cpp:692,773`, `GL/GLPresent.cpp:401,436`                                                                       | flip counter; screenshot hand-off before the GUI's `take_screenshot`                      |
| `rpcs3/Input/pad_thread.cpp:376-380` (`apply_copilots`)                                                                                    | player 1 buttons and sticks held by `pad` (after the external copy that cellPad reads)    |
| `rpcs3/Emu/RSX/VK/VKTextureCache.cpp:1594` (`on_frame_end`)                                                                                | `note_tc_frame`: the frame's write-back counters (`rsx`)                                  |
| `rpcs3/Emu/RSX/RSXThread.cpp:553-586` (`g_access_violation_handler`)                                                                       | `note_fault`: each fault's time                                                           |
| `rpcs3/Emu/RSX/RSXThread.cpp:2296` (`thread::on_frame_end`)                                                                                | `note_rsx_frame`: draws, submits, profiler times, FIFO idle                               |
| `rpcs3/Emu/RSX/RSXFIFO.cpp` (the method loop, before `decode`)                                                                             | `note_method` while `drawlog` is armed or writing (`g_method_hook_on` relaxed load)       |
| `rpcs3/Emu/RSX/RSXThread.cpp` (`g_access_violation_handler`)                                                                               | `watch_hit` / `watch_snapshot` / `watch_report` around the handler (`watch`)              |
| `rpcs3/Emu/RE/re_api_stats.h`                                                                                                              | the declarations of these later hooks (re_api.h is in PPUThread.h: not touched)           |
| `rpcs3/Emu/Cell/Modules/cellAudio.cpp` (`cell_audio_thread::mix`)                                                                          | `re_dump_ports` (`RPCS3_AUDIO_PORT_WAV`): the started ports' blocks before mixing         |
| `rpcs3/Emu/RSX/VK/VKGSRender.cpp` (`on_access_violation`, `close_and_submit_command_buffer`), `VKTextureCache.h` / `.cpp` (`dma_transfer`) | `RPCS3_WB_TRACE`: the submit count, each section's copy time, the trace line at the fault |

Implementation notes:

- RPCS3 is built without C++ exceptions (`_HAS_EXCEPTIONS=0`, no `/EH`): `std::stoull` on a bad argument would end
  the process, so arguments are parsed with `strtoull` and a bad number gives `"bad number in: ..."`.
- `pad` needs player 1 to have a connected handler (the default Keyboard handler is). It forces buttons in the copy
  cellPad reads; it never sends OS key events.
- `modules` lists HLE'd PRX (requested by the game but "Ignored" by RPCS3's loader) with `"hle":true` and no
  segments. Addresses are resolved against every module seen loaded (refreshed once a second), so a PRX unloaded
  since (libsail after the movies) still names its addresses. `(rpcs3 hle)` is RPCS3's HLE function area: an LR of
  `(rpcs3 hle)+0xc` is `ppu_return`, i.e. the caller is a thread entry or callback started by the emulator.
- HLE functions registered with `REG_HIDDEN_FUNC` (module_start hooks, the codec core callbacks) have no NID; they are
  named from `ppu.current_function` with module `(hidden)`.

## Verified (Demon's Souls BLUS30443, firmware 2.76, 2026-12-02)

Every command answered `ok` against the running game (title screen): status, modules (25: EBOOT + 24 PRX, 16 of
them HLE), threads (30 PPU, 6 SPU), backtrace, read, find, pause/resume, hle, coverage, screenshot (1280x720 PNG),
pad (`cross` passed the auto-save notice, `start` skipped the intro movie), probe (8 hits logged at a hot block
entry, then removed at its max). From boot to the title screen: 1285 HLE/syscall call sites, 127 distinct HLE
functions, 86 distinct syscalls, 102646 PPU block entries covered (97092 in the EBOOT).

## Build

`build-re-api.ps1` (Windows PowerShell 5.1; the repository's `.gitignore` hides `/build-*`, so the script is
force-added): sets `VULKAN_SDK`, `QTDIR`, `Qt6_ROOT`, loads the MSVC environment (`VsDevCmd.bat` found with
`vswhere`), builds the LLVM submodule once with bounded jobs, then `rpcs3.sln` Release|x64 with MSBuild.

```
powershell -ExecutionPolicy Bypass -File .\build-re-api.ps1 -Jobs 3 -MpCount 4
```

The CMake build includes `RE/re_api.cpp` too (`rpcs3/Emu/CMakeLists.txt`).

## Running it (portable)

On Windows RPCS3 keeps its config, `dev_hdd0`, `dev_flash`, caches and `RPCS3.log` next to `rpcs3.exe` (`bin\`)
unless `RPCS3_CONFIG_DIR` is set or a `portable\` folder exists there; nothing goes to `%APPDATA%`.

```
bin\rpcs3.exe --headless --installfw <PS3UPDAT.PUP>
set RPCS3_RE_API_PORT=4711 & set RPCS3_RE_HLE=1 & set RPCS3_RE_COVERAGE=1 & set RPCS3_HEARTBEAT=10
bin\rpcs3.exe --no-gui <game>\PS3_GAME\USRDIR\EBOOT.BIN
python -I rpcs3_api.py --port 4711 call status
```

The client is `pipelines\ps3\tools\rpcs3_api.py` in coding_workflow (`call`, `wait`, `verify`).
