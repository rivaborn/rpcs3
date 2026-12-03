// RE API (rivaborn fork, branch re-api; RE_API.md) `drawlog`: one draw described in one line, from the register file
// at the draw's end (NV4097_SET_BEGIN_END 0, before the method acts). A copy of ps3recomp's
// third_party/rpcs3_rsx_shim/drawlog_line.h (M12, PS3-26 / PS3-27): ps3recomp and the reference write the same line
// for the same state, and coding_workflow's pipelines/ps3/tools/drawlog_diff.py compares them.
//   fp <addr> <len> <hash>   the fragment program: its address (offset | location), ucode length, FNV-1a of the ucode
//                            (the constants are inside the ucode on the RSX, so a different constant changes the hash)
//   vp <start> <hash>        the vertex program's start slot and FNV-1a of 32 instructions from it
//   sf <fmt> <target> <a>    the surface: format, colour target, colour offset A
//   bl <en> <mrt> <sf> <df> <eq> <col> <mask> <mrtmask>
//                            blend enable, MRT enable, source / destination factors, equation, blend colour, colour
//                            mask, MRT colour mask (raw registers)
//   at <en> <func> <ref>     alpha test; dt <en> <func> <mask>: depth test
//   sc <shader control>      NV4097_SET_SHADER_CONTROL (the FP's register count, depth replace, 32-bit regs)
//   t<i> <offset> <format> <control1> <rect> <hash>
//                            every enabled texture unit: offset, format (location, dimension, colour format,
//                            mipmaps), control1 (remap), image rect (w << 16 | h), FNV-1a of its first 4 KiB in local
//                            memory (x for a texture in main memory)
#pragma once

#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/gcm_enums.h"
#include "Emu/RSX/rsx_methods.h"
#include "Emu/RSX/Program/ProgramStateCache.h"
#include "Emu/Memory/vm.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace drawlog
{
	inline u32 fnv(const void* p, usz n, u32 h = 0x811c9dc5u)
	{
		const u8* b = static_cast<const u8*>(p);
		for (usz i = 0; i < n; i++)
		{
			h = (h ^ b[i]) * 0x01000193u;
		}
		return h;
	}

	// (the local memory's size: 256 MiB at 0xC0000000, as RPCS3's rsx::get_address for CELL_GCM_LOCATION_LOCAL)
	inline const u8* local_ptr(u32 offset, u32 n)
	{
		if (offset >= 0x10000000u || n > 0x10000000u - offset)
		{
			return nullptr;
		}
		return static_cast<const u8*>(vm::base(0xC0000000u + offset));
	}

	// the line's fields after the caller's own (frame, draw, primitive, vertices); returns the text with a newline
	inline std::string line(const rsx::rsx_state& st)
	{
		const auto& r = st.registers;
		char buf[512];
		std::string out;

		// the fragment program (the same lookup as RSXGraphEngine's: offset and location from SET_SHADER_PROGRAM)
		const u32 sp = r[NV4097_SET_SHADER_PROGRAM];
		const u32 fp_off = sp & ~3u, fp_loc = (sp & 3u) - 1;
		u32 fp_len = 0, fp_hash = 0;
		if (fp_loc == CELL_GCM_LOCATION_LOCAL)
		{
			if (const u8* p = local_ptr(fp_off, 16))
			{
				const auto md = program_hash_util::fragment_program_utils::analyse_fragment_program(p);
				if (local_ptr(fp_off, md.program_start_offset + md.program_ucode_length))
				{
					fp_len = md.program_ucode_length;
					fp_hash = fnv(p + md.program_start_offset, fp_len);
				}
			}
		}
		const u32 vps = r[NV4097_SET_TRANSFORM_PROGRAM_START] & 0x1ff;
		const u32 vp_words = std::min<u32>(32, 512 - vps) * 4;
		std::snprintf(buf, sizeof buf, " fp %08x %u %08x vp %u %08x sf %08x %x %08x", sp, fp_len, fp_hash, vps,
			fnv(&st.transform_program[vps * 4], vp_words * 4), r[NV4097_SET_SURFACE_FORMAT], r[NV4097_SET_SURFACE_COLOR_TARGET],
			r[NV4097_SET_SURFACE_COLOR_AOFFSET]);
		out += buf;
		std::snprintf(buf, sizeof buf, " bl %x %x %08x %08x %08x %08x %08x %08x at %x %x %x dt %x %x %x sc %08x",
			r[NV4097_SET_BLEND_ENABLE], r[NV4097_SET_BLEND_ENABLE_MRT], r[NV4097_SET_BLEND_FUNC_SFACTOR],
			r[NV4097_SET_BLEND_FUNC_DFACTOR], r[NV4097_SET_BLEND_EQUATION], r[NV4097_SET_BLEND_COLOR], r[NV4097_SET_COLOR_MASK],
			r[NV4097_SET_COLOR_MASK_MRT], r[NV4097_SET_ALPHA_TEST_ENABLE], r[NV4097_SET_ALPHA_FUNC], r[NV4097_SET_ALPHA_REF],
			r[NV4097_SET_DEPTH_TEST_ENABLE], r[NV4097_SET_DEPTH_FUNC], r[NV4097_SET_DEPTH_MASK], r[NV4097_SET_SHADER_CONTROL]);
		out += buf;

		for (u32 i = 0; i < 16; i++)
		{
			const u32 base = NV4097_SET_TEXTURE_OFFSET + i * 8;
			const u32 ctl0 = r[base + 3];
			if (!(ctl0 & 0x80000000u))
			{
				continue;
			}
			const u32 off = r[base], fmt = r[base + 1];
			const u32 loc = (fmt & 3u) - 1;
			const u8* p = loc == CELL_GCM_LOCATION_LOCAL ? local_ptr(off, 4096) : nullptr;
			if (p)
			{
				std::snprintf(buf, sizeof buf, " t%u %08x %08x %08x %08x %08x", i, off, fmt, r[base + 4], r[base + 6], fnv(p, 4096));
			}
			else
			{
				std::snprintf(buf, sizeof buf, " t%u %08x %08x %08x %08x x", i, off, fmt, r[base + 4], r[base + 6]);
			}
			out += buf;
		}
		out += "\n";
		return out;
	}
}
