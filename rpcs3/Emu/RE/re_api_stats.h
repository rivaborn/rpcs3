#pragma once

// RE API (rivaborn fork, branch re-api; RE_API.md): the hooks added after the first build, in their own header so that
// adding them did not rebuild every includer of re_api.h (PPUThread.h).
//
// Commands they serve: pad <ls=x/y|rs=x/y> down|up|tap [ms] (stick axes), rsx [reset] (frame times and the texture
// cache's write-back statistics); the heartbeat's "heartbeat rsx:" line.

#include "util/types.hpp"

struct AnalogStickExternal;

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
}
