#pragma once

// RE API (rivaborn fork, branch re-api; RE_API.md): the hooks added after the first build, in their own header so that
// adding them did not rebuild every includer of re_api.h (PPUThread.h).
//
// Commands they serve: pad <ls=x/y|rs=x/y> down|up|tap [ms] (stick axes), rsx [reset] (frame times and the texture
// cache's write-back statistics); the heartbeat's "heartbeat rsx:" line; drawlog <path> <frames> (the draws of that
// many frames from the next flip, one line each: drawlog_line.h).

#include "util/types.hpp"

#include <atomic>
#include <vector>

struct AnalogStickExternal;
namespace rsx
{
	struct context;
}

namespace re_api
{
	// From pad_thread after the external copy of player 1: forces the sticks held by `pad ls=x/y|rs=x/y` (0..255).
	void apply_sticks(AnalogStickExternal* sticks, usz count);

	// From vk::texture_cache::on_frame_end: the frame's write-back counters, the ones the debug overlay prints ("Flush
	// requests: N = hard faults, unavoidable, mispredictions, speculations"); also the frame clock of `rsx`.
	void note_tc_frame(u32 flushes, u32 misses, u32 unavoidable, u32 mispredict, u32 speculate);

	// From rsx::thread::on_frame_end, before the frame's statistics are reset: draw calls, submits, the profiler's
	// times (us; 0 unless the debug overlay turns the profiler on) and the FIFO idle time so far (us, cumulative).
	void note_rsx_frame(u32 draws, u32 submits, s64 setup_us, s64 vertex_us, s64 texture_us, s64 draw_us, s64 flip_us, u64 idle_us_total);

	// From rsx::g_access_violation_handler: a CPU access to RSX-protected memory and the time it took (ns).
	void note_fault(u64 ns);

	// From rsx::FIFO::FIFO_control's method loop (RSXFIFO.cpp), each method before it acts, while `drawlog` is armed
	// or writing: the draw log's frames (flip methods) and draws (NV4097_SET_BEGIN_END 0), drawlog_line.h's line.
	// `watch <lo> <hi>` (guest addresses): from rsx::g_access_violation_handler, a fault in the window, the window's
	// bytes before the handler, then the report (the 4 KiB blocks the handler changed: a write-back flush there)
	bool watch_hit(u32 addr);
	void watch_snapshot(std::vector<u8>& out);
	void watch_report(u32 addr, bool write, bool handled, const std::vector<u8>& before, u64 ns);

	extern std::atomic<bool> g_method_hook_on;
	void note_method(rsx::context* ctx, u32 reg, u32 value);

	// RPCS3_WB_TRACE=<file> (M19 of ps3recomp, the write-back fault waits): one line per write-back fault that flushed,
	// the same line as ps3recomp's LARECOMP_WB_TRACE (coding_workflow pipelines/ps3/tools/wb_trace.py reads both): when,
	// the RSX frame and ms since its end, the thread, the address, the handshake with the RSX thread, the flush, then
	// each section to flush with whether the GPU had done its copy at the fault, the copy's age, and whether its command
	// buffer had been submitted. From VKGSRender (on_access_violation, close_and_submit_command_buffer) and
	// vk::cached_texture_section::dma_transfer.
	struct wb_sec
	{
		u32 base, len;
		int ctx, done;
		u64 copy_ns, copy_seq;
	};
	u64 now_ns();
	void note_submit();
	u64 submit_seq();
	bool wb_trace_on();
	void wb_trace(u32 addr, bool write, u64 t_entry, u64 seq_entry, const wb_sec* secs, u32 n, u32 n_total, u64 wait_ns, u64 flush_ns);
}
