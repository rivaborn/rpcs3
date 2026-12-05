#include "stdafx.h"
#include "re_api.h"
#include "re_api_stats.h"
#include "drawlog_line.h"

#include "util/logs.hpp"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/IdManager.h"
#include "Emu/Memory/vm.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/PPUFunction.h"
#include "Emu/Cell/PPUModule.h"
#include "Emu/Cell/PPUAnalyser.h"
#include "Emu/Cell/lv2/sys_prx.h"
#include "Emu/Cell/lv2/sys_overlay.h"
#include "Emu/Io/pad_types.h"

#include "png.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#include <WinSock2.h>
#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

LOG_CHANNEL(re_log, "RE");

extern atomic_t<bool> g_user_asked_for_screenshot;
extern bool ppu_re_probe_set(u32 addr, bool add); // PPUThread.cpp (interpreter decoders)
extern std::string ppu_get_syscall_name(u64 code); // lv2.cpp

namespace re_api
{
	std::atomic<bool> g_hle_on{false};
	std::atomic<u8> g_block_hook{0};
	std::atomic<u64> g_flips{0};
	std::atomic<bool> g_pad_on{false};
	std::string watch_cmd(const std::string& a, const std::string& b);  // (below)
}

namespace
{
	using namespace re_api;

	std::atomic<bool> s_cov_on{false};
	std::atomic<u32> s_probe_count{0};
	std::chrono::steady_clock::time_point s_t0 = std::chrono::steady_clock::now();

	// ---- helpers

	std::string esc(std::string_view s)
	{
		std::string out;
		out.reserve(s.size() + 2);
		for (const char c : s)
		{
			switch (c)
			{
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if (static_cast<unsigned char>(c) < 0x20)
					out += std::format("\\u{:04x}", static_cast<unsigned char>(c));
				else
					out += c;
			}
		}
		return out;
	}

	std::string err(std::string_view message)
	{
		return std::format("{{\"ok\":false,\"error\":\"{}\"}}", esc(message));
	}

	// RPCS3 builds without C++ exceptions (_HAS_EXCEPTIONS=0, no /EH): std::stoull on bad input would end the
	// process, so numbers are parsed with strtoull and bad ones flagged in t_bad_number (checked in handle()).
	thread_local bool t_bad_number = false;

	u64 num(const std::string& s)
	{
		char* end = nullptr;
		const u64 v = std::strtoull(s.c_str(), &end, 0);
		if (s.empty() || !end || *end)
			t_bad_number = true;
		return v;
	}

	bool is_llvm()
	{
		return g_cfg.core.ppu_decoder == ppu_decoder_type::llvm;
	}

	// Checked guest read (big-endian u64), usable from any thread.
	bool read_be64(u32 addr, u64& out)
	{
		be_t<u64> v;
		if (addr % 8 || !vm::try_access(addr, &v, 8, false))
			return false;
		out = v;
		return true;
	}

	// PPC64 ELF ABI as used by the PS3: back chain at 0(r1) (8 bytes), the LR save slot at 16(back chain).
	// Walked by hand, never with the emulator's own callstack dump (Eden/Lichii lesson TL-115).
	void walk_stack(u64 r1, std::vector<u32>& out, usz max)
	{
		u64 sp = r1;
		for (usz i = 0; i < 64 && out.size() < max; i++)
		{
			u64 next = 0, ret = 0;
			if (sp == 0 || sp >= 0x1'0000'0000 || !read_be64(static_cast<u32>(sp), next))
				break;
			if (next <= sp || next >= 0x1'0000'0000)
				break; // the chain must go up the stack
			if (!read_be64(static_cast<u32>(next + 16), ret) || ret == 0)
				break;
			if (out.empty() || out.back() != static_cast<u32>(ret))
				out.push_back(static_cast<u32>(ret)); // (a function that has not called anything yet repeats the LR)
			sp = next;
		}
	}

	// ---- modules (EBOOT, PRX, overlays): name and segments

	struct mod_info
	{
		std::string name;
		std::string path;
		std::string kind;
		std::vector<std::pair<u32, u32>> segs; // addr, size
	};

	template <typename M>
	mod_info make_mod(const M& m, std::string kind)
	{
		mod_info r;
		r.path = m.path;
		r.name = m.name.empty() ? m.path.substr(m.path.find_last_of('/') + 1) : m.name;
		r.kind = std::move(kind);
		for (const auto& s : m.segs)
		{
			if (s.size)
				r.segs.emplace_back(s.addr, s.size);
		}
		return r;
	}

	std::vector<mod_info> list_modules()
	{
		std::vector<mod_info> out;
		if (Emu.IsStopped())
			return out;
		if (const auto _main = g_fxo->try_get<main_ppu_module<lv2_obj>>(); _main && !_main->segs.empty())
			out.push_back(make_mod(*_main, "main"));
		idm::select<lv2_obj, lv2_prx>([&](u32, lv2_prx& prx) { out.push_back(make_mod(prx, "prx")); });
		idm::select<lv2_obj, lv2_overlay>([&](u32, lv2_overlay& ovl) { out.push_back(make_mod(ovl, "overlay")); });
		return out;
	}

	// Every module seen loaded (refreshed once a second while the server runs, and by each listing), so that
	// addresses recorded while a PRX was loaded still resolve after it is unloaded (libsail: movies).
	std::mutex s_seen_mutex;
	std::vector<mod_info> s_seen;

	std::vector<mod_info> seen_modules()
	{
		auto now = list_modules();
		std::lock_guard lock(s_seen_mutex);
		for (const auto& m : now)
		{
			if (m.segs.empty())
				continue;
			const auto same = [&](const mod_info& o) { return o.name == m.name && !o.segs.empty() && o.segs[0] == m.segs[0]; };
			if (std::find_if(s_seen.begin(), s_seen.end(), same) == s_seen.end())
				s_seen.push_back(m);
		}
		// current modules first: an address reused by a later module resolves to the one loaded now
		for (const auto& m : s_seen)
		{
			const auto same = [&](const mod_info& o) { return o.name == m.name && !o.segs.empty() && o.segs[0] == m.segs[0]; };
			if (std::find_if(now.begin(), now.end(), same) == now.end())
				now.push_back(m);
		}
		return now;
	}

	// "module":"...","offset":"0x..." for an address (empty module when none contains it)
	std::string where(const std::vector<mod_info>& mods, u32 addr, std::string_view prefix = {})
	{
		for (const auto& m : mods)
		{
			for (const auto& [a, s] : m.segs)
			{
				if (addr >= a && addr - a < s)
					return std::format("\"{0}module\":\"{1}\",\"{0}offset\":\"{2:#x}\"", prefix, esc(m.name), addr - m.segs[0].first);
			}
		}
		// RPCS3's HLE function area (8 bytes per function; +4 of index 1 is ppu_return, the LR of thread entries
		// and callbacks started by the emulator): offset = byte offset in the area
		if (g_fxo->is_init<ppu_function_manager>() && g_fxo->get<ppu_function_manager>().is_func(addr))
			return std::format("\"{0}module\":\"(rpcs3 hle)\",\"{0}offset\":\"{1:#x}\"", prefix, addr - g_fxo->get<ppu_function_manager>().addr);
		return std::format("\"{0}module\":\"\",\"{0}offset\":null", prefix);
	}

	// ---- HLE function / syscall recorder

	struct hle_entry
	{
		u64 count = 0;
		u32 pc = 0;
		const char* name = nullptr; // ppu.current_function (BIND_FUNC's #func) at the first call
		std::string thread;
		std::vector<u32> backtrace;
	};

	// key: (kind 0 = HLE function by function-manager index, 1 = syscall by number; id; caller LR)
	std::mutex s_hle_mutex;
	std::map<std::tuple<u32, u32, u32>, hle_entry> s_hle;

	void record_call(ppu_thread& ppu, u32 kind, u32 id)
	{
		const u32 lr = static_cast<u32>(ppu.lr);
		std::lock_guard lock(s_hle_mutex);
		auto [it, inserted] = s_hle.try_emplace(std::make_tuple(kind, id, lr));
		it->second.count++;
		if (inserted)
		{
			it->second.pc = ppu.cia;
			it->second.name = ppu.current_function;
			it->second.thread = ppu.get_name();
			it->second.backtrace.push_back(lr);
			walk_stack(ppu.gpr[1], it->second.backtrace, 8);
		}
	}

	struct hle_name
	{
		std::string module, name;
		u32 nid = 0;
	};

	// function-manager index -> (module, function, NID), built from the static module registry
	std::unordered_map<u32, hle_name> hle_names()
	{
		std::unordered_map<u32, hle_name> out;
		for (const auto& [mname, mod] : ppu_module_manager::get())
		{
			for (const auto& [nid, f] : mod->functions)
				out.try_emplace(f.index, hle_name{mname, f.name ? f.name : "", nid});
		}
		return out;
	}

	std::string hle_cmd(const std::string& sub, const std::string& path)
	{
		if (sub == "start")
			g_hle_on = true;
		else if (sub == "stop")
			g_hle_on = false;
		else if (sub == "reset")
		{
			std::lock_guard lock(s_hle_mutex);
			s_hle.clear();
		}
		else if (sub == "dump")
		{
			const auto names = hle_names();
			const auto mods = seen_modules();
			std::lock_guard lock(s_hle_mutex);
			std::ofstream f(path);
			if (!f)
				return err("cannot open " + path);
			f << "[\n";
			bool first = true;
			std::unordered_set<u64> funcs, syscalls;
			for (const auto& [key, e] : s_hle)
			{
				const auto& [kind, id, lr] = key;
				std::string module, name, idfield;
				if (kind == 0)
				{
					funcs.insert(id);
					if (const auto n = names.find(id); n != names.end())
					{
						module = n->second.module;
						name = n->second.name;
						idfield = std::format("\"nid\":\"{:#010x}\",\"command\":{}", n->second.nid, n->second.nid);
					}
					else
					{
						module = "(hidden)"; // REG_HIDDEN_FUNC: module_start hooks, codec core callbacks
						name = e.name ? e.name : std::format("hle_index_{}", id); // hidden functions (module_start, ...)
						idfield = std::format("\"nid\":null,\"command\":{}", id);
					}
				}
				else
				{
					syscalls.insert(id);
					module = "lv2";
					name = ppu_get_syscall_name(id);
					idfield = std::format("\"syscall\":{},\"command\":{}", id, id);
				}
				std::string bt;
				for (const u32 a : e.backtrace)
					bt += std::format("{}{{\"address\":\"{:#x}\",{}}}", bt.empty() ? "" : ",", a, where(mods, a));
				f << std::format("{}{{\"kind\":\"{}\",\"service\":\"{}\",\"module\":\"{}\",\"function\":\"{}\",{},\"lr\":\"{:#x}\",{},\"pc\":\"{:#x}\","
					"\"count\":{},\"thread\":\"{}\",\"backtrace\":[{}]}}\n",
					first ? " " : ",", kind ? "syscall" : "hle", esc(module), esc(module), esc(name), idfield, lr,
					where(mods, lr, "lr_"),
					e.pc, e.count, esc(e.thread), bt);
				first = false;
			}
			f << "]\n";
			return std::format("{{\"ok\":true,\"written\":{},\"functions\":{},\"syscalls\":{},\"path\":\"{}\"}}", s_hle.size(), funcs.size(), syscalls.size(), esc(path));
		}
		else if (sub != "count")
			return err("hle start|stop|reset|count|dump <path>");

		std::lock_guard lock(s_hle_mutex);
		std::unordered_set<u32> funcs, syscalls;
		for (const auto& [key, e] : s_hle)
			(std::get<0>(key) ? syscalls : funcs).insert(std::get<1>(key));
		return std::format("{{\"ok\":true,\"enabled\":{},\"call_sites\":{},\"functions\":{},\"syscalls\":{}}}", g_hle_on.load(), s_hle.size(), funcs.size(), syscalls.size());
	}

	// ---- block hook (coverage and probes)

	void update_block_hook()
	{
		const u8 on = (s_cov_on.load() || s_probe_count.load()) ? 1 : 0;
		g_block_hook = on;
		idm::select<named_thread<ppu_thread>>([&](u32, ppu_thread& ppu) { atomic_storage<u8>::release(ppu.re_hook, on); });
	}

	// Coverage: one bit per 4 bytes below 0x40000000 (32 MB, zero pages committed on first touch), a set above.
	constexpr u32 c_cov_limit = 0x4000'0000;
	std::atomic<u64>* s_cov_bits = nullptr;
	std::mutex s_cov_mutex;
	std::vector<u32> s_cov_list; // first-seen order
	std::unordered_set<u32> s_cov_high;

	void cov_alloc()
	{
		std::lock_guard lock(s_cov_mutex);
		if (!s_cov_bits)
			s_cov_bits = static_cast<std::atomic<u64>*>(std::calloc(c_cov_limit / 4 / 64, sizeof(u64)));
	}

	void cov_record(u32 addr)
	{
		if (addr < c_cov_limit && s_cov_bits)
		{
			std::atomic<u64>& w = s_cov_bits[addr / 4 / 64];
			const u64 bit = u64{1} << (addr / 4 % 64);
			if (w.load(std::memory_order_relaxed) & bit)
				return;
			if (w.fetch_or(bit) & bit)
				return;
			std::lock_guard lock(s_cov_mutex);
			s_cov_list.push_back(addr);
			return;
		}
		std::lock_guard lock(s_cov_mutex);
		if (s_cov_high.insert(addr).second)
			s_cov_list.push_back(addr);
	}

	std::string coverage_cmd(const std::string& sub, const std::string& path)
	{
		if (sub == "start")
		{
			if (!is_llvm())
				return err("coverage needs PPU Decoder: LLVM (block entries are hooked in the LLVM prologue)");
			cov_alloc();
			s_cov_on = true;
			update_block_hook();
		}
		else if (sub == "stop")
		{
			s_cov_on = false;
			update_block_hook();
		}
		else if (sub == "reset")
		{
			std::lock_guard lock(s_cov_mutex);
			if (s_cov_bits)
				std::memset(static_cast<void*>(s_cov_bits), 0, c_cov_limit / 4 / 8);
			s_cov_list.clear();
			s_cov_high.clear();
		}
		else if (sub == "dump")
		{
			std::vector<u32> addrs;
			{
				std::lock_guard lock(s_cov_mutex);
				addrs = s_cov_list;
			}
			std::sort(addrs.begin(), addrs.end());
			std::ofstream f(path, std::ios::binary);
			if (!f)
				return err("cannot open " + path);
			f.write(reinterpret_cast<const char*>(addrs.data()), static_cast<std::streamsize>(addrs.size() * sizeof(u32)));
			return std::format("{{\"ok\":true,\"written\":{},\"format\":\"u32le sorted block entry addresses\",\"path\":\"{}\"}}", addrs.size(), esc(path));
		}
		else if (sub != "count")
			return err("coverage start|stop|reset|count|dump <path>");

		std::lock_guard lock(s_cov_mutex);
		return std::format("{{\"ok\":true,\"enabled\":{},\"blocks\":{},\"instructions\":{}}}", s_cov_on.load(), s_cov_list.size(), s_cov_list.size());
	}

	struct probe
	{
		u64 hits = 0;
		u64 max_hits = 0; // 0: unlimited
	};

	struct probe_record
	{
		u32 addr, tid;
		std::array<u64, 32> r;
		u64 lr, ctr;
		u32 cr;
	};

	std::mutex s_probe_mutex;
	std::map<u32, probe> s_probes;
	std::vector<probe_record> s_probe_log;
	constexpr usz c_probe_log_max = 1'000'000;

	void probe_hit(ppu_thread& ppu, u32 addr, u64 r0, u64 r1, u64 r2)
	{
		std::lock_guard lock(s_probe_mutex);
		const auto it = s_probes.find(addr);
		if (it == s_probes.end())
			return;
		if (s_probe_log.size() < c_probe_log_max)
		{
			probe_record rec{addr, ppu.id, {}, ppu.lr, ppu.ctr, ppu.cr.pack()};
			std::copy(std::begin(ppu.gpr), std::end(ppu.gpr), rec.r.begin());
			rec.r[0] = r0, rec.r[1] = r1, rec.r[2] = r2;
			s_probe_log.push_back(rec);
		}
		if (++it->second.hits >= it->second.max_hits && it->second.max_hits)
		{
			if (!is_llvm())
				ppu_re_probe_set(addr, false);
			s_probes.erase(it);
			s_probe_count = static_cast<u32>(s_probes.size());
		}
	}

	std::string probe_cmd(const std::string& sub, const std::string& arg)
	{
		std::unique_lock lock(s_probe_mutex);
		if (sub == "add")
		{
			std::istringstream in(arg);
			std::string a, m;
			in >> a >> m;
			const u32 addr = static_cast<u32>(num(a));
			const u64 max_hits = m.empty() ? 0 : num(m);
			if (t_bad_number)
				return err("probe add <addr> [max hits]");
			if (addr % 4 || !vm::check_addr(addr, vm::page_executable))
				return err("invalid address (not executable or unaligned)");
			if (!s_probes.contains(addr))
			{
				if (!is_llvm() && !ppu_re_probe_set(addr, true))
					return err("cannot set an interpreter probe there");
				s_probes[addr] = probe{0, max_hits};
			}
			s_probe_count = static_cast<u32>(s_probes.size());
			lock.unlock();
			update_block_hook();
			return std::format("{{\"ok\":true,\"probes\":{},\"mode\":\"{}\"}}", s_probe_count.load(), is_llvm() ? "llvm: hits only at block entries" : "interpreter");
		}
		if (sub == "del" || sub == "clear")
		{
			const bool all = sub == "clear";
			const u32 addr = all ? 0 : static_cast<u32>(num(arg));
			if (t_bad_number)
				return err("probe del <addr>");
			for (auto it = s_probes.begin(); it != s_probes.end();)
			{
				if (all || it->first == addr)
				{
					if (!is_llvm())
						ppu_re_probe_set(it->first, false);
					it = s_probes.erase(it);
				}
				else
					++it;
			}
			if (all)
				s_probe_log.clear();
			s_probe_count = static_cast<u32>(s_probes.size());
			lock.unlock();
			update_block_hook();
			return std::format("{{\"ok\":true,\"probes\":{}}}", s_probe_count.load());
		}
		if (sub == "list")
		{
			std::string out = "{\"ok\":true,\"probes\":[";
			bool first = true;
			for (const auto& [addr, p] : s_probes)
			{
				out += std::format("{}{{\"address\":\"{:#x}\",\"hits\":{}}}", first ? "" : ",", addr, p.hits);
				first = false;
			}
			return out + std::format("],\"records\":{}}}", s_probe_log.size());
		}
		if (sub == "dump")
		{
			std::ofstream f(arg);
			if (!f)
				return err("cannot write " + arg);
			for (const auto& rec : s_probe_log)
			{
				f << std::format("{{\"address\":\"{:#x}\",\"thread\":\"{:#x}\",\"r\":[", rec.addr, rec.tid);
				for (usz i = 0; i < rec.r.size(); i++)
					f << std::format("{}\"{:#x}\"", i ? "," : "", rec.r[i]);
				f << std::format("],\"lr\":\"{:#x}\",\"ctr\":\"{:#x}\",\"cr\":\"{:#010x}\"}}\n", rec.lr, rec.ctr, rec.cr);
			}
			return std::format("{{\"ok\":true,\"records\":{}}}", s_probe_log.size());
		}
		return err("probe add <addr> [max hits] | del <addr> | list | clear | dump <path>");
	}

	// ---- status, modules, threads, memory

	std::string state_name()
	{
		switch (Emu.GetStatus())
		{
		case system_state::running: return "running";
		case system_state::paused: return "paused";
		case system_state::ready: return "ready";
		case system_state::starting: return "starting";
		case system_state::stopped: return "stopped";
		default: return "other";
		}
	}

	std::string status()
	{
		u32 probes = s_probe_count.load();
		usz cov = 0;
		{
			std::lock_guard lock(s_cov_mutex);
			cov = s_cov_list.size();
		}
		return std::format("{{\"ok\":true,\"state\":\"{}\",\"powered_on\":{},\"title_id\":\"{}\",\"program_id\":\"{}\",\"title\":\"{}\","
			"\"ppu_decoder\":\"{}\",\"flips\":{},\"seconds\":{:.1f},\"hle\":{},\"coverage\":{},\"coverage_blocks\":{},\"probes\":{},\"pad\":{}}}",
			state_name(), !Emu.IsStopped(), esc(Emu.GetTitleID()), esc(Emu.GetTitleID()), esc(Emu.GetTitle()),
			is_llvm() ? "llvm" : "interpreter", g_flips.load(), std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count(),
			g_hle_on.load(), s_cov_on.load(), cov, probes, g_pad_on.load());
	}

	std::string modules()
	{
		std::string out = "{\"ok\":true,\"modules\":[";
		bool first = true;
		for (const auto& m : list_modules())
		{
			u32 base = umax, end = 0;
			std::string segs;
			for (const auto& [a, s] : m.segs)
			{
				base = std::min(base, a);
				end = std::max(end, a + s);
				segs += std::format("{}{{\"addr\":\"{:#x}\",\"size\":\"{:#x}\",\"end\":\"{:#x}\"}}", segs.empty() ? "" : ",", a, s, a + s);
			}
			out += std::format("{}{{\"name\":\"{}\",\"kind\":\"{}\",\"hle\":{},\"path\":\"{}\",\"base\":\"{:#x}\",\"end\":\"{:#x}\",\"segments\":[{}]}}",
				first ? "" : ",", esc(m.name), m.kind, m.segs.empty(), esc(m.path), m.segs.empty() ? 0 : base, end, segs);
			first = false;
		}
		return out + "]}";
	}

	std::string threads()
	{
		if (Emu.IsStopped())
			return err("no game running");
		std::string out = "{\"ok\":true,\"threads\":[";
		bool first = true;
		idm::select<named_thread<ppu_thread>>([&](u32 id, ppu_thread& ppu)
		{
			out += std::format("{}{{\"type\":\"ppu\",\"id\":\"{:#x}\",\"name\":\"{}\",\"state\":\"{}\",\"cia\":\"{:#x}\",\"pc\":\"{:#x}\",\"lr\":\"{:#x}\","
				"\"r1\":\"{:#x}\",\"sp\":\"{:#x}\",\"priority\":{},\"function\":\"{}\"}}",
				first ? "" : ",", id, esc(ppu.get_name()), esc(fmt::format("%s", ppu.state.load())), ppu.cia, ppu.cia, ppu.lr,
				ppu.gpr[1], ppu.gpr[1], static_cast<s64>(ppu.prio.load().prio), esc(ppu.current_function ? ppu.current_function : ""));
			first = false;
		});
		idm::select<named_thread<spu_thread>>([&](u32 id, spu_thread& spu)
		{
			out += std::format("{}{{\"type\":\"spu\",\"id\":\"{:#x}\",\"name\":\"{}\",\"state\":\"{}\",\"pc\":\"{:#x}\",\"cia\":\"{:#x}\",\"lr\":null,\"r1\":null,\"priority\":null}}",
				first ? "" : ",", id, esc(spu.get_name()), esc(fmt::format("%s", spu.state.load())), spu.pc, spu.pc);
			first = false;
		});
		return out + "]}";
	}

	std::string backtrace(u32 tid)
	{
		std::optional<std::tuple<u32, u64, u64>> regs; // cia, lr, r1
		idm::select<named_thread<ppu_thread>>([&](u32 id, ppu_thread& ppu)
		{
			if (id == tid)
				regs.emplace(ppu.cia, ppu.lr, ppu.gpr[1]);
		});
		if (!regs)
			return err("no such PPU thread");
		const auto [cia, lr, r1] = *regs;
		std::vector<u32> frames{cia, static_cast<u32>(lr)};
		walk_stack(r1, frames, 64);
		const auto mods = seen_modules();
		std::string out = "{\"ok\":true,\"frames\":[";
		for (usz i = 0; i < frames.size(); i++)
		{
			out += std::format("{}{{\"address\":\"{:#x}\",{},\"name\":\"{}\"}}", i ? "," : "", frames[i], where(mods, frames[i]),
				i == 0 ? "pc" : i == 1 ? "lr register" : "saved lr");
		}
		return out + "],\"note\":\"frame 1 is the LR register (stale once the function saved it); frames 2+ follow the r1 back chain\"}";
	}

	std::string read_mem(u64 addr, u64 len)
	{
		if (Emu.IsStopped())
			return err("no game running");
		if (len == 0 || len > 0x100000)
			return err("length must be 1..0x100000");
		if (addr + len > 0x1'0000'0000)
			return err("invalid address range");
		std::vector<u8> buf(len);
		for (u64 done = 0; done < len;)
		{
			const u64 a = addr + done;
			const u32 chunk = static_cast<u32>(std::min<u64>(len - done, 0x1000 - (a % 0x1000)));
			if (!vm::try_access(static_cast<u32>(a), buf.data() + done, chunk, false))
				return err(std::format("unreadable at {:#x}", a));
			done += chunk;
		}
		std::string h;
		h.reserve(len * 2);
		for (const u8 b : buf)
			h += std::format("{:02x}", b);
		return std::format("{{\"ok\":true,\"address\":\"{:#x}\",\"hex\":\"{}\"}}", addr, h);
	}

	std::string find(const std::string& arg)
	{
		if (Emu.IsStopped())
			return err("no game running");
		std::istringstream in(arg);
		std::string s, e, hx, m;
		in >> s >> e >> hx >> m;
		const u64 start = num(s), end = std::min<u64>(num(e), 0x1'0000'0000);
		const usz max = m.empty() ? 256 : num(m);
		if (t_bad_number)
			return err("find <start> <end> <hex bytes> [max]");
		if (hx.empty() || hx.size() % 2 || end <= start || hx.size() / 2 > 0x1000)
			return err("find <start> <end> <hex bytes> [max]");
		std::vector<u8> pat(hx.size() / 2);
		for (usz i = 0; i < pat.size(); i++)
			pat[i] = static_cast<u8>(std::strtoul(hx.substr(i * 2, 2).c_str(), nullptr, 16));
		constexpr u64 page = 0x10000;
		std::vector<u8> buf(page + pat.size());
		std::string out = "{\"ok\":true,\"matches\":[";
		usz found = 0;
		u64 scanned = 0;
		for (u64 p = start & ~(page - 1); p < end && found < max; p += page)
		{
			if (!vm::check_addr(static_cast<u32>(p), vm::page_readable, static_cast<u32>(page)))
				continue;
			u64 len = page;
			bool ok = true;
			for (u64 off = 0; off < page; off += 0x1000)
				ok = ok && vm::try_access(static_cast<u32>(p + off), buf.data() + off, 0x1000, false);
			if (!ok)
				continue;
			if (p + page < 0x1'0000'0000 && vm::check_addr(static_cast<u32>(p + page), vm::page_readable, 0x1000) &&
				vm::try_access(static_cast<u32>(p + page), buf.data() + page, static_cast<u32>(pat.size()), false))
				len += pat.size();
			scanned += page;
			for (u64 i = 0; i + pat.size() <= len && i < page && found < max; i++)
			{
				const u64 a = p + i;
				if (a < start || a >= end)
					continue;
				if (std::equal(pat.begin(), pat.end(), buf.begin() + i))
				{
					out += std::format("{}\"{:#x}\"", found ? "," : "", a);
					found++;
				}
			}
		}
		return out + std::format("],\"scanned\":\"{:#x}\"}}", scanned);
	}

	bool wait_state(bool paused)
	{
		for (int i = 0; i < 100; i++)
		{
			if (Emu.IsPaused() == paused)
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		return false;
	}

	// ---- screenshot

	std::mutex s_shot_mutex;
	std::condition_variable s_shot_cv;
	bool s_shot_wanted = false;
	bool s_shot_ready = false;
	std::vector<u8> s_shot_data;
	u32 s_shot_w = 0, s_shot_h = 0;
	bool s_shot_bgra = false;

	bool write_bmp(const std::string& path, const std::vector<u8>& rgba, u32 w, u32 h)
	{
		std::ofstream f(path, std::ios::binary);
		if (!f)
			return false;
		const u32 row = w * 4, size = row * h;
		u8 header[54] = {'B', 'M'};
		const auto put32 = [&](int at, u32 v) { for (int i = 0; i < 4; i++) header[at + i] = static_cast<u8>(v >> (8 * i)); };
		put32(2, 54 + size);
		put32(10, 54);
		put32(14, 40);
		put32(18, w);
		put32(22, h);
		header[26] = 1;
		header[28] = 32;
		put32(34, size);
		f.write(reinterpret_cast<const char*>(header), sizeof(header));
		std::vector<u8> line(row);
		for (u32 y = 0; y < h; y++)
		{
			const u8* src = rgba.data() + static_cast<usz>(h - 1 - y) * row;
			for (u32 x = 0; x < w; x++)
			{
				line[x * 4 + 0] = src[x * 4 + 2];
				line[x * 4 + 1] = src[x * 4 + 1];
				line[x * 4 + 2] = src[x * 4 + 0];
				line[x * 4 + 3] = 255;
			}
			f.write(reinterpret_cast<const char*>(line.data()), row);
		}
		return static_cast<bool>(f);
	}

	bool write_png(const std::string& path, const std::vector<u8>& rgba, u32 w, u32 h)
	{
		png_image img{};
		img.version = PNG_IMAGE_VERSION;
		img.width = w;
		img.height = h;
		img.format = PNG_FORMAT_RGBA;
		png_alloc_size_t size = 0;
		if (!png_image_write_to_memory(&img, nullptr, &size, 0, rgba.data(), 0, nullptr) || !size)
			return false;
		std::vector<u8> out(size);
		if (!png_image_write_to_memory(&img, out.data(), &size, 0, rgba.data(), 0, nullptr))
			return false;
		std::ofstream f(path, std::ios::binary);
		f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(size));
		return static_cast<bool>(f);
	}

	std::string screenshot(const std::string& path)
	{
		if (Emu.IsStopped())
			return err("no game running");
		if (path.empty())
			return err("screenshot <path.png|path.bmp>");
		std::unique_lock lock(s_shot_mutex);
		s_shot_wanted = true;
		s_shot_ready = false;
		g_user_asked_for_screenshot = true;
		if (!s_shot_cv.wait_for(lock, std::chrono::seconds(10), [] { return s_shot_ready; }))
		{
			s_shot_wanted = false;
			return err("screenshot timed out (is a frame being presented? paused?)");
		}
		std::vector<u8> rgba = std::move(s_shot_data);
		const u32 w = s_shot_w, h = s_shot_h;
		const bool bgra = s_shot_bgra;
		lock.unlock();
		for (usz i = 0; i + 3 < rgba.size(); i += 4)
		{
			if (bgra)
				std::swap(rgba[i], rgba[i + 2]);
			rgba[i + 3] = 255;
		}
		const bool bmp = path.size() >= 4 && (path.ends_with(".bmp") || path.ends_with(".BMP"));
		if (!(bmp ? write_bmp(path, rgba, w, h) : write_png(path, rgba, w, h)))
			return err("cannot write " + path);
		return std::format("{{\"ok\":true,\"path\":\"{}\",\"width\":{},\"height\":{}}}", esc(path), w, h);
	}

	// ---- pad

	std::atomic<u32> s_pad_d1{0}, s_pad_d2{0};

	std::optional<std::pair<u32, u32>> pad_button(std::string name)
	{
		std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		static const std::map<std::string, std::pair<u32, u32>> table{
			{"select", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_SELECT}},
			{"l3", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_L3}},
			{"r3", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_R3}},
			{"start", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_START}},
			{"up", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_UP}},
			{"right", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_RIGHT}},
			{"down", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_DOWN}},
			{"left", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_LEFT}},
			{"ps", {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_PS}},
			{"l2", {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_L2}},
			{"r2", {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_R2}},
			{"l1", {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_L1}},
			{"r1", {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_R1}},
			{"triangle", {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_TRIANGLE}},
			{"circle", {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_CIRCLE}},
			{"cross", {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_CROSS}},
			{"square", {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_SQUARE}},
		};
		if (const auto it = table.find(name); it != table.end())
			return it->second;
		return std::nullopt;
	}

	void pad_set(std::pair<u32, u32> b, bool down)
	{
		auto& mask = b.first == CELL_PAD_BTN_OFFSET_DIGITAL1 ? s_pad_d1 : s_pad_d2;
		if (down)
			mask.fetch_or(b.second);
		else
			mask.fetch_and(~b.second);
		g_pad_on = (s_pad_d1.load() | s_pad_d2.load()) != 0;
	}

	// sticks: `ls=x/y` / `rs=x/y` (0..255 each, 128 the centre, as ps3recomp's control port); held while down. Packed as
	// (x << 8 | y) per stick, 0xffff = not held (the controller's own value passes through).
	std::atomic<u32> s_stick[2]{0xffff, 0xffff};

	void update_pad_on()
	{
		g_pad_on = (s_pad_d1.load() | s_pad_d2.load()) != 0 || s_stick[0].load() != 0xffff || s_stick[1].load() != 0xffff;
	}

	std::string pad_cmd(const std::string& name, const std::string& action)
	{
		std::istringstream in(action);
		std::string what;
		u32 ms = 150;
		in >> what >> ms;
		const bool tap = what == "tap" || what.empty();
		if (what != "down" && what != "up" && !tap)
			return err("pad <button|ls=x/y|rs=x/y> down|up|tap [ms]");
		u32 x = 0, y = 0;
		int stick = -1;
		if ((name.starts_with("ls=") || name.starts_with("rs=")) && std::sscanf(name.c_str() + 3, "%u/%u", &x, &y) == 2 && x < 256 && y < 256)
			stick = name[0] == 'l' ? 0 : 1;
		const auto b = stick < 0 ? pad_button(name) : std::nullopt;
		if (stick < 0 && !b)
			return err("pad <cross|circle|square|triangle|start|select|up|down|left|right|l1|r1|l2|r2|l3|r3|ps|ls=x/y|rs=x/y> down|up|tap [ms]");
		const auto set = [&](bool down)
		{
			if (stick >= 0)
				s_stick[stick] = down ? (x << 8 | y) : 0xffff;
			else
				pad_set(*b, down);
			update_pad_on();
		};
		if (tap)
		{
			set(true);
			std::this_thread::sleep_for(std::chrono::milliseconds(ms));
			set(false);
		}
		else
			set(what == "down");
		const u32 l = s_stick[0].load(), r = s_stick[1].load();
		return std::format("{{\"ok\":true,\"digital1\":\"{:#x}\",\"digital2\":\"{:#x}\",\"ls\":\"{}\",\"rs\":\"{}\"}}", s_pad_d1.load(), s_pad_d2.load(),
			l == 0xffff ? std::string("free") : std::format("{}/{}", l >> 8, l & 0xff), r == 0xffff ? std::string("free") : std::format("{}/{}", r >> 8, r & 0xff));
	}

	// ---- rsx: frame times (each texture-cache frame end, i.e. each flip) and the write-back statistics

	struct rsx_totals
	{
		u64 frames = 0, flushes = 0, misses = 0, unavoidable = 0, mispredict = 0, speculate = 0, faults = 0, fault_ns = 0;
		u64 rsx_frames = 0, draws = 0, submits = 0, setup_us = 0, vertex_us = 0, texture_us = 0, draw_us = 0, flip_us = 0, idle_us = 0;
	};
	std::mutex s_rsx_mutex;
	rsx_totals s_rsx, s_rsx_hb;  // since `rsx reset`; since the last heartbeat line
	std::vector<float> s_frame_ms;  // the last 600 frame times
	usz s_frame_pos = 0;
	u64 s_last_frame_ns = 0;
	u64 s_last_idle_us = 0;
	u64 s_tc_frames = 0;  // frames since the start (RPCS3_WB_TRACE)

	u64 now_ns()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	std::string rsx_cmd(const std::string& a)
	{
		std::lock_guard lock(s_rsx_mutex);
		std::vector<float> t = s_frame_ms;
		std::sort(t.begin(), t.end());
		double sum = 0;
		for (float v : t)
			sum += v;
		const usz n = t.size();
		const auto pct = [&](usz p) { return n ? t[std::min(n - 1, n * p / 100)] : 0.f; };
		const std::string r = std::format("{{\"ok\":true,\"frames\":{},\"last\":{},\"mean_ms\":{:.2f},\"p50_ms\":{:.2f},\"p95_ms\":{:.2f},\"p99_ms\":{:.2f},\"max_ms\":{:.2f},"
			"\"flushes\":{},\"hard_faults\":{},\"unavoidable\":{},\"mispredictions\":{},\"speculations\":{},\"faults\":{},\"fault_ms\":{:.1f},"
			"\"rsx_frames\":{},\"draws\":{},\"submits\":{},\"setup_ms\":{:.1f},\"vertex_ms\":{:.1f},\"texture_ms\":{:.1f},\"draw_ms\":{:.1f},\"flip_ms\":{:.1f},\"fifo_idle_ms\":{:.1f}}}",
			s_rsx.frames, n, n ? sum / n : 0., pct(50), pct(95), pct(99), n ? t[n - 1] : 0.f,
			s_rsx.flushes, s_rsx.misses, s_rsx.unavoidable, s_rsx.mispredict, s_rsx.speculate, s_rsx.faults, s_rsx.fault_ns / 1e6,
			s_rsx.rsx_frames, s_rsx.draws, s_rsx.submits, s_rsx.setup_us / 1e3, s_rsx.vertex_us / 1e3, s_rsx.texture_us / 1e3, s_rsx.draw_us / 1e3,
			s_rsx.flip_us / 1e3, s_rsx.idle_us / 1e3);
		if (a == "reset")
		{
			s_rsx = {};
			s_frame_ms.clear();
			s_frame_pos = 0;
		}
		return r;
	}

	// ---- drawlog <path> <frames>: the draws of that many frames from the next flip (drawlog_line.h, the same line as
	// ps3recomp's control port `drawlog`; frames counted on the flip methods, as ps3recomp's glue_trace.cpp)

	// (re_api::g_method_hook_on: defined in namespace re_api below)
	static std::mutex s_dl_mutex;
	static std::string s_dl_path;
	static u32 s_dl_frames = 0;
	static std::atomic<bool> s_dl_armed{false};
	static FILE* s_dl_file = nullptr;
	static u32 s_dl_left = 0;
	static u64 s_dl_frame = 0;
	static u32 s_dl_draw = 0, s_dl_prim = 0, s_dl_verts = 0;

	// RPCS3_DRAW_TIMELINE=<file> (ps3recomp M19): one line per frame at its flip method: the frame, the ms from the
	// previous flip method, the draws, then at the 1st draw, every 100th and the last "draw:ms:idle_ms" (ms since the
	// frame's flip method when the FIFO ended that draw, and the RSX's FIFO idle time so far in the frame), the same line
	// as ps3recomp's LARECOMP_DRAW_TIMELINE (coding_workflow pipelines/ps3/tools/draw_timeline.py). Keeps the method hook on.
	struct draw_timeline
	{
		std::FILE* f = nullptr;
		u64 t_flip = 0, idle0 = 0;
		u32 draws = 0;
		std::string pts;
		char last[48] = {};
	};
	static draw_timeline s_tl;
	static const bool s_tl_on = []()
	{
		const char* e = std::getenv("RPCS3_DRAW_TIMELINE");
		if (!e || !*e)
			return false;
		s_tl.f = std::fopen(e, "w");
		if (!s_tl.f)
			return false;
		std::fprintf(s_tl.f, "frame frame_ms draws | draw:ms_since_flip:rsx_idle_ms ...\n");
		re_api::g_method_hook_on = true;
		return true;
	}();

	static u64 tl_idle()
	{
		const auto* th = rsx::get_current_renderer();
		return th ? th->performance_counters.idle_time.load() : 0;
	}

	void dl_note_method(rsx::context* ctx, u32 reg, u32 value)
	{
		switch (reg)
		{
		case NV4097_SET_BEGIN_END:
			if (value)
			{
				s_dl_prim = value;
				s_dl_verts = 0;
			}
			else if (s_tl_on)
			{
				const u64 idle = tl_idle();
				const u32 n = ++s_tl.draws;
				char b[48];
				std::snprintf(b, sizeof(b), " %u:%.2f:%.2f", n, (now_ns() - s_tl.t_flip) / 1e6, (idle >= s_tl.idle0 ? idle - s_tl.idle0 : 0) / 1e3);
				if (n == 1 || n % 100 == 0)
				{
					s_tl.pts += b;
					s_tl.last[0] = 0;
				}
				else
				{
					std::snprintf(s_tl.last, sizeof(s_tl.last), "%s", b);
				}
			}
			if (!value && s_dl_file)
			{
				const auto& r = ctx->register_state->registers;
				std::fprintf(s_dl_file, "%llu %u prim %u verts %u pitch_a %u clip %ux%u", static_cast<unsigned long long>(s_dl_frame), s_dl_draw,
					s_dl_prim, s_dl_verts, r[NV4097_SET_SURFACE_PITCH_A], r[NV4097_SET_SURFACE_CLIP_HORIZONTAL] >> 16,
					r[NV4097_SET_SURFACE_CLIP_HORIZONTAL + 1] >> 16);
				std::fputs(drawlog::line(*ctx->register_state).c_str(), s_dl_file);
				s_dl_draw++;
			}
			break;
		case NV4097_DRAW_ARRAYS:
		case NV4097_DRAW_INDEX_ARRAY:
			s_dl_verts += (value >> 24) + 1;
			break;
		case GCM_FLIP_HEAD:
		case GCM_FLIP_HEAD + 1:
		case GCM_FLIP_COMMAND:
			if (s_tl_on)
			{
				const u64 now = now_ns();
				if (s_tl.t_flip)
				{
					std::fprintf(s_tl.f, "%llu %.2f %u |%s%s\n", static_cast<unsigned long long>(s_dl_frame), (now - s_tl.t_flip) / 1e6, s_tl.draws,
						s_tl.pts.c_str(), s_tl.last);
				}
				s_tl.t_flip = now;
				s_tl.idle0 = tl_idle();
				s_tl.draws = 0;
				s_tl.pts.clear();
				s_tl.last[0] = 0;
			}
			s_dl_frame++;
			s_dl_draw = 0;
			if (s_dl_file && --s_dl_left == 0)
			{
				std::fclose(s_dl_file);
				s_dl_file = nullptr;
				re_log.notice("drawlog closed at flip %u", s_dl_frame);
			}
			if (s_dl_armed && !s_dl_file)
			{
				std::lock_guard lock(s_dl_mutex);
				s_dl_file = std::fopen(s_dl_path.c_str(), "w");
				s_dl_left = s_dl_frames;
				s_dl_armed = false;
				re_log.notice("drawlog %s: flips %u-%u%s", s_dl_path, s_dl_frame, s_dl_frame + s_dl_frames - 1, s_dl_file ? "" : " (could not open)");
			}
			if (!s_dl_file && !s_dl_armed && !s_tl_on)
			{
				re_api::g_method_hook_on = false;
			}
			break;
		default:
			break;
		}
	}

	std::string drawlog_cmd(const std::string& path, const std::string& frames)
	{
		const u64 n = num(frames);
		if (path.empty() || !n || n > 100000)
			return err("drawlog <path> <frames>");
		{
			std::lock_guard lock(s_dl_mutex);
			s_dl_path = path;
			s_dl_frames = static_cast<u32>(n);
			s_dl_armed = true;
		}
		re_api::g_method_hook_on = true;
		return std::format("{{\"ok\":true,\"frames\":{},\"path\":\"{}\"}}", n, esc(path));
	}

	// ---- server

	std::string handle(const std::string& line)
	{
		std::istringstream in(line);
		std::string cmd, a, b;
		in >> cmd >> a;
		std::getline(in >> std::ws, b);
		t_bad_number = false;
		const std::string reply = [&]() -> std::string
		{
			if (cmd == "help")
				return "{\"ok\":true,\"commands\":\"status modules threads backtrace read find pause resume hle coverage screenshot pad probe rsx drawlog watch\"}";
			if (cmd == "status") return status();
			if (cmd == "modules") return modules();
			if (cmd == "threads") return threads();
			if (cmd == "backtrace") return backtrace(static_cast<u32>(num(a)));
			if (cmd == "read") return read_mem(num(a), num(b));
			if (cmd == "find") return find(a + " " + b);
			if (cmd == "hle") return hle_cmd(a, b);
			if (cmd == "coverage") return coverage_cmd(a, b);
			if (cmd == "probe") return probe_cmd(a, b);
			if (cmd == "screenshot") return screenshot(a + (b.empty() ? "" : " " + b));
			if (cmd == "pad") return pad_cmd(a, b);
			if (cmd == "rsx") return rsx_cmd(a);
			if (cmd == "drawlog") return drawlog_cmd(a, b);
			if (cmd == "watch") return re_api::watch_cmd(a, b);
			if (cmd == "pause")
			{
				if (!Emu.IsRunning())
					return err("not running");
				Emu.CallFromMainThread([] { Emu.Pause(false, false); });
				return std::format("{{\"ok\":{}}}", wait_state(true));
			}
			if (cmd == "resume")
			{
				if (!Emu.IsPaused())
					return err("not paused");
				Emu.CallFromMainThread([] { Emu.Resume(); });
				return std::format("{{\"ok\":{}}}", wait_state(false));
			}
			return err("unknown command; try help");
		}();
		// (a command given a bad number may have acted on 0; probe/read/find check their addresses)
		return t_bad_number ? err("bad number in: " + line) : reply;
	}

#ifdef _WIN32
	using socket_t = SOCKET;
	constexpr socket_t c_bad_socket = INVALID_SOCKET;
	void close_socket(socket_t s) { closesocket(s); }
#else
	using socket_t = int;
	constexpr socket_t c_bad_socket = -1;
	void close_socket(socket_t s) { ::close(s); }
#endif

	void serve(u16 port)
	{
#ifdef _WIN32
		WSADATA wsa{};
		WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
		const socket_t listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (listener == c_bad_socket)
		{
			re_log.error("RE API: socket() failed");
			return;
		}
		int yes = 1;
		::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(port);
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(listener, 4) != 0)
		{
			re_log.error("RE API: cannot listen on 127.0.0.1:%u", port);
			close_socket(listener);
			return;
		}
		re_log.success("RE API listening on 127.0.0.1:%u", port);
		while (true)
		{
			const socket_t client = ::accept(listener, nullptr, nullptr);
			if (client == c_bad_socket)
				continue;
			std::string pending;
			char buf[4096];
			bool open = true;
			while (open)
			{
				const int n = ::recv(client, buf, sizeof(buf), 0);
				if (n <= 0)
					break;
				pending.append(buf, n);
				for (usz nl; open && (nl = pending.find('\n')) != std::string::npos;)
				{
					std::string line = pending.substr(0, nl);
					pending.erase(0, nl + 1);
					if (!line.empty() && line.back() == '\r')
						line.pop_back();
					const std::string reply = handle(line) + "\n";
					for (usz sent = 0; sent < reply.size();)
					{
						const int s = ::send(client, reply.data() + sent, static_cast<int>(std::min<usz>(reply.size() - sent, 1 << 20)), 0);
						if (s <= 0)
						{
							open = false;
							break;
						}
						sent += s;
					}
				}
			}
			close_socket(client);
		}
	}

	void heartbeat(double seconds)
	{
		u64 last_flips = g_flips.load();
		auto last = std::chrono::steady_clock::now();
		while (true)
		{
			std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
			const auto now = std::chrono::steady_clock::now();
			const u64 flips = g_flips.load();
			const double dt = std::chrono::duration<double>(now - last).count();
			u32 ppus = 0, spus = 0;
			if (!Emu.IsStopped())
			{
				idm::select<named_thread<ppu_thread>>([&](u32, ppu_thread&) { ppus++; });
				idm::select<named_thread<spu_thread>>([&](u32, spu_thread&) { spus++; });
			}
			usz cov = 0, sites = 0;
			{
				std::lock_guard lock(s_cov_mutex);
				cov = s_cov_list.size();
			}
			{
				std::lock_guard lock(s_hle_mutex);
				sites = s_hle.size();
			}
			re_log.notice("heartbeat: t=%.1fs state=%s title=%s flips=%u fps=%.1f ppu_threads=%u spu_threads=%u hle_sites=%u coverage_blocks=%u",
				std::chrono::duration<double>(now - s_t0).count(), state_name(), Emu.GetTitleID(), flips, dt > 0 ? (flips - last_flips) / dt : 0.,
				ppus, spus, sites, cov);
			{
				rsx_totals h;
				{
					std::lock_guard lock(s_rsx_mutex);
					h = std::exchange(s_rsx_hb, {});
				}
				re_log.notice("heartbeat rsx: frames=%u flushes=%u hard_faults=%u unavoidable=%u mispredictions=%u speculations=%u faults=%u fault_ms=%.1f",
					h.frames, h.flushes, h.misses, h.unavoidable, h.mispredict, h.speculate, h.faults, h.fault_ns / 1e6);
			}
			last_flips = flips;
			last = now;
		}
	}
}

namespace re_api
{
	void start_if_requested()
	{
		static std::once_flag started;
		std::call_once(started, []
		{
			s_t0 = std::chrono::steady_clock::now();
			if (const char* hb = std::getenv("RPCS3_HEARTBEAT"); hb && *hb)
			{
				const double sec = std::atof(hb);
				if (sec > 0)
					std::thread(heartbeat, sec).detach();
			}
			const char* port = std::getenv("RPCS3_RE_API_PORT");
			if (!port || !*port)
				return;
			if (const char* v = std::getenv("RPCS3_RE_HLE"); v && *v == '1')
				g_hle_on = true;
			if (const char* v = std::getenv("RPCS3_RE_COVERAGE"); v && *v == '1')
			{
				// (the decoder is checked when the game boots; under the interpreter nothing is recorded)
				cov_alloc();
				s_cov_on = true;
				g_block_hook = 1;
			}
			std::thread(serve, static_cast<u16>(std::strtoul(port, nullptr, 10))).detach();
			std::thread([]
			{
				while (true)
				{
					std::this_thread::sleep_for(std::chrono::seconds(1));
					if (Emu.IsRunning())
						seen_modules();
				}
			}).detach();
		});
	}

	void on_hle_func(ppu_thread& ppu)
	{
		if (!g_fxo->is_init<ppu_function_manager>())
			return;
		const auto& fm = g_fxo->get<ppu_function_manager>();
		if (!fm.is_func(ppu.cia))
			return; // a syscall body (recorded by on_syscall)
		record_call(ppu, 0, (ppu.cia - fm.addr) / 8);
	}

	void on_syscall(ppu_thread& ppu, u64 code)
	{
		record_call(ppu, 1, static_cast<u32>(code));
	}

	void on_block(ppu_thread& ppu, u32 addr, u64 r0, u64 r1, u64 r2)
	{
		if (s_cov_on.load(std::memory_order_relaxed))
			cov_record(addr);
		if (s_probe_count.load(std::memory_order_relaxed))
			probe_hit(ppu, addr, r0, r1, r2);
	}

	bool screenshot_frame(const std::vector<u8>& data, u32 width, u32 height, bool is_bgra)
	{
		std::lock_guard lock(s_shot_mutex);
		if (!s_shot_wanted)
			return false;
		s_shot_data = data;
		s_shot_w = width;
		s_shot_h = height;
		s_shot_bgra = is_bgra;
		s_shot_wanted = false;
		s_shot_ready = true;
		s_shot_cv.notify_all();
		return true;
	}

	void apply_pad(std::vector<ButtonExternal>& buttons)
	{
		const u32 d1 = s_pad_d1.load(std::memory_order_relaxed), d2 = s_pad_d2.load(std::memory_order_relaxed);
		for (ButtonExternal& b : buttons)
		{
			const u32 mask = b.m_offset == CELL_PAD_BTN_OFFSET_DIGITAL1 ? d1 : b.m_offset == CELL_PAD_BTN_OFFSET_DIGITAL2 ? d2 : 0;
			if (mask & b.m_outKeyCode)
			{
				b.m_pressed = true;
				b.m_value = 255;
			}
		}
	}

	void apply_sticks(AnalogStickExternal* sticks, usz count)
	{
		const u32 l = s_stick[0].load(std::memory_order_relaxed), r = s_stick[1].load(std::memory_order_relaxed);
		for (usz i = 0; i < count; i++)
		{
			AnalogStickExternal& s = sticks[i];
			const u32 v = (s.m_offset == CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X || s.m_offset == CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y) ? l
				: (s.m_offset == CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X || s.m_offset == CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y) ? r : 0xffff;
			if (v == 0xffff)
				continue;
			const bool is_x = s.m_offset == CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X || s.m_offset == CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X;
			s.m_value = static_cast<u16>(is_x ? v >> 8 : v & 0xff);
		}
	}

	void note_tc_frame(u32 flushes, u32 misses, u32 unavoidable, u32 mispredict, u32 speculate)
	{
		const u64 now = now_ns();
		std::lock_guard lock(s_rsx_mutex);
		for (rsx_totals* t : {&s_rsx, &s_rsx_hb})
		{
			t->frames++;
			t->flushes += flushes;
			t->misses += misses;
			t->unavoidable += unavoidable;
			t->mispredict += mispredict;
			t->speculate += speculate;
		}
		if (s_last_frame_ns)
		{
			const float ms = static_cast<float>((now - s_last_frame_ns) / 1e6);
			if (s_frame_ms.size() < 600)
				s_frame_ms.push_back(ms);
			else
				s_frame_ms[s_frame_pos++ % 600] = ms;
		}
		s_last_frame_ns = now;
		s_tc_frames++;
	}

	void note_rsx_frame(u32 draws, u32 submits, s64 setup_us, s64 vertex_us, s64 texture_us, s64 draw_us, s64 flip_us, u64 idle_us_total)
	{
		std::lock_guard lock(s_rsx_mutex);
		const u64 idle = idle_us_total >= s_last_idle_us ? idle_us_total - s_last_idle_us : idle_us_total;
		s_last_idle_us = idle_us_total;
		for (rsx_totals* t : {&s_rsx, &s_rsx_hb})
		{
			t->rsx_frames++;
			t->draws += draws;
			t->submits += submits;
			t->setup_us += setup_us;
			t->vertex_us += vertex_us;
			t->texture_us += texture_us;
			t->draw_us += draw_us;
			t->flip_us += flip_us;
			t->idle_us += idle;
		}
	}

	// watch (ps3recomp M12, PS3-26: its LARECOMP_WATCH's guest-fault half, the same report)
	static std::atomic<u32> s_watch_lo{1}, s_watch_hi{0};

	bool watch_hit(u32 addr)
	{
		return addr >= s_watch_lo.load(std::memory_order_relaxed) && addr <= s_watch_hi.load(std::memory_order_relaxed);
	}

	void watch_snapshot(std::vector<u8>& out)
	{
		const u32 lo = s_watch_lo, hi = s_watch_hi;
		out.assign(vm::g_sudo_addr + lo, vm::g_sudo_addr + hi + 1);
	}

	void watch_report(u32 addr, bool write, bool handled, const std::vector<u8>& before, u64 ns)
	{
		const u32 lo = s_watch_lo, hi = s_watch_hi;
		std::string changed;
		u32 blocks = 0;
		for (u32 a = lo; a <= hi && before.size() == hi - lo + 1; a = (a | 0xfffu) + 1)
		{
			const u32 end = std::min(hi, a | 0xfffu);
			if (std::memcmp(before.data() + (a - lo), vm::g_sudo_addr + a, end - a + 1))
			{
				blocks++;
				if (changed.size() < 900)
					changed += std::format(" {:08x}", a);
			}
		}
		re_log.notice("watch: guest %s fault at 0x%08x: %s by the RSX, %.3f ms; the handler changed %u blocks of 4 KiB in the window:%s",
			write ? "write" : "read", addr, handled ? "handled" : "not handled", ns / 1e6, blocks, changed);
	}

	std::string watch_cmd(const std::string& a, const std::string& b)
	{
		const u64 lo = num(a), hi = num(b);
		if (!lo || hi < lo || hi - lo >= 0x400000)
			return err("watch <lo> <hi> (at most 4 MiB)");
		s_watch_lo = 1, s_watch_hi = 0;
		s_watch_hi = static_cast<u32>(hi);
		s_watch_lo = static_cast<u32>(lo);
		return std::format("{{\"ok\":true,\"lo\":{},\"hi\":{}}}", lo, hi);
	}

	// drawlog (the implementation above, dl_note_method)
	std::atomic<bool> g_method_hook_on{false};

	void note_method(rsx::context* ctx, u32 reg, u32 value)
	{
		dl_note_method(ctx, reg, value);
	}

	void note_fault(u64 ns)
	{
		std::lock_guard lock(s_rsx_mutex);
		for (rsx_totals* t : {&s_rsx, &s_rsx_hb})
		{
			t->faults++;
			t->fault_ns += ns;
		}
	}
}

// RPCS3_WB_TRACE=<file> (re_api_stats.h): one line per write-back fault that flushed, ps3recomp's LARECOMP_WB_TRACE line
namespace re_api
{
	namespace
	{
		std::atomic<u64> s_submits{0};
		const u64 s_wb_t0 = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();  // (the process start)

		std::FILE* wb_trace_file()
		{
			static std::FILE* const f = []() -> std::FILE*
			{
				const char* e = std::getenv("RPCS3_WB_TRACE");
				if (!e || !*e)
				{
					return nullptr;
				}
				std::FILE* r = std::fopen(e, "w");
				if (r)
				{
					std::fprintf(r, "t_ms frame since_frame_ms tid thread addr w sections wait_ms flush_ms event_wait_ms | base:size:ctx:done:age_ms:submitted ...\n");
				}
				return r;
			}();
			return f;
		}
	}

	u64 now_ns()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	void note_submit()
	{
		s_submits.fetch_add(1, std::memory_order_relaxed);
	}

	u64 submit_seq()
	{
		return s_submits.load(std::memory_order_relaxed);
	}

	bool wb_trace_on()
	{
		return wb_trace_file() != nullptr;
	}

	void wb_trace(u32 addr, bool write, u64 t_entry, u64 seq_entry, const wb_sec* secs, u32 n, u32 n_total, u64 wait_ns, u64 flush_ns)
	{
		std::FILE* const f = wb_trace_file();
		if (!f)
		{
			return;
		}
		thread_local std::string name = []()
		{
			std::string r;
#ifdef _WIN32
			PWSTR w = nullptr;
			if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &w)) && w)
			{
				for (const wchar_t* c = w; *c && r.size() < 40; c++)
				{
					r += (*c > 32 && *c < 127) ? static_cast<char>(*c) : '_';
				}
				LocalFree(w);
			}
#endif
			return r.empty() ? std::string("-") : r;
		}();
		u64 frames = 0, fe = 0;
		{
			std::lock_guard lock(s_rsx_mutex);
			frames = s_tc_frames;
			fe = s_last_frame_ns;
		}
		char line[1024];
		int k = std::snprintf(line, sizeof(line), "%.3f %llu %.3f %lu %s %08x %d %u/%u %.3f %.3f -1 |", (t_entry > s_wb_t0 ? t_entry - s_wb_t0 : 0) / 1e6,
			static_cast<unsigned long long>(frames), fe && t_entry > fe ? (t_entry - fe) / 1e6 : 0.0,
#ifdef _WIN32
			static_cast<unsigned long>(GetCurrentThreadId()),
#else
			0ul,
#endif
			name.c_str(), addr, write ? 1 : 0, n, n_total, wait_ns / 1e6, flush_ns / 1e6);
		for (u32 i = 0; i < n && k > 0 && k < static_cast<int>(sizeof(line)) - 80; i++)
		{
			const wb_sec& c = secs[i];
			k += std::snprintf(line + k, sizeof(line) - k, " %08x:%x:%d:%d:%.3f:%c", c.base, c.len, c.ctx, c.done,
				c.copy_ns && t_entry > c.copy_ns ? (t_entry - c.copy_ns) / 1e6 : -1.0, c.copy_seq < seq_entry ? 's' : 'u');
		}
		static std::mutex m;
		std::lock_guard lock(m);
		std::fprintf(f, "%s\n", line);
		static u64 lines = 0;
		if (++lines % 64 == 0)
		{
			std::fflush(f);
		}
	}
}
