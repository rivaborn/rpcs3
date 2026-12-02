#pragma once

// Reverse-engineering API (rivaborn fork, branch re-api; see RE_API.md at the repository root).
//
// A localhost TCP server with a line protocol: one command per line, one JSON object per reply, on its own thread.
// Enabled by the environment variable RPCS3_RE_API_PORT; when it is unset nothing is started and every hook costs
// one relaxed atomic load (HLE/syscall recorder) or one byte load from the PPU thread (LLVM block entry hook).
//
// Commands: help, status, modules, threads, backtrace <tid>, read <addr> <len>, find <start> <end> <hex> [max],
// pause, resume, hle start|stop|reset|count|dump <path>, coverage start|stop|reset|count|dump <path>,
// screenshot <path.png|path.bmp>, pad <button> down|up|tap [ms], probe add <addr> [max]|del <addr>|list|clear|dump <path>.
//
// Other switches: RPCS3_RE_HLE=1 and RPCS3_RE_COVERAGE=1 record from boot; RPCS3_HEARTBEAT=<seconds> logs the
// emulator state every N seconds (channel "RE" in RPCS3.log).

#include "util/types.hpp"

#include <atomic>
#include <vector>

class ppu_thread;
struct ButtonExternal;

namespace re_api
{
	// HLE function / LV2 syscall recorder on (checked by BIND_FUNC and ppu_execute_syscall)
	extern std::atomic<bool> g_hle_on;

	// Default for ppu_thread::re_hook of new PPU threads (LLVM block entry hook: coverage and probes)
	extern std::atomic<u8> g_block_hook;

	// Starts the server (and the heartbeat) once per process if RPCS3_RE_API_PORT (RPCS3_HEARTBEAT) is set.
	void start_if_requested();

	// From BIND_FUNC (an HLE function or a syscall body is entered; ppu.cia is the HLE stub or the sc address).
	void on_hle_func(ppu_thread& ppu);

	// From ppu_execute_syscall.
	void on_syscall(ppu_thread& ppu, u64 code);

	// From the LLVM block prologue when ppu.re_hook != 0, and from the interpreter probe handler.
	// r0..r2 are passed because the LLVM code keeps them in registers at a block entry.
	void on_block(ppu_thread& ppu, u32 addr, u64 r0, u64 r1, u64 r2);

	// From the renderer's present path, where a user screenshot is taken. True if the RE API consumed the frame.
	bool screenshot_frame(const std::vector<u8>& data, u32 width, u32 height, bool is_bgra);

	// Flips counted by the renderer (status, heartbeat).
	extern std::atomic<u64> g_flips;

	inline void note_flip()
	{
		g_flips.fetch_add(1, std::memory_order_relaxed);
	}

	// Some button is held by the `pad` command (checked by pad_thread before calling apply_pad).
	extern std::atomic<bool> g_pad_on;

	// From pad_thread after the external button copy of player 1: forces the buttons held by `pad`.
	void apply_pad(std::vector<ButtonExternal>& buttons);
}
