// SPDX-License-Identifier: Apache-2.0

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#undef ERROR
#include <iphlpapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <powrprof.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <map>
#include <memory>
#include <utility>

#include <fmt/xchar.h>

#include "../btop_config.hpp"
#include "../btop_shared.hpp"
#include "../btop_tools.hpp"
#include "btop_windows.hpp"

using namespace Tools;
namespace rng = std::ranges;

namespace {
	class Handle {
		HANDLE handle;
	public:
		explicit Handle(HANDLE value) : handle(value) {}
		~Handle() { if (*this) CloseHandle(handle); }
		Handle(const Handle&) = delete;
		Handle& operator=(const Handle&) = delete;
		explicit operator bool() const { return handle != nullptr and handle != INVALID_HANDLE_VALUE; }
		HANDLE get() const { return handle; }
	};

	class PerformanceQuery {
		PDH_HQUERY query{};
	public:
		PerformanceQuery() { PdhOpenQueryW(nullptr, 0, &query); }
		~PerformanceQuery() { if (query) PdhCloseQuery(query); }
		PerformanceQuery(const PerformanceQuery&) = delete;
		PerformanceQuery& operator=(const PerformanceQuery&) = delete;

		PDH_HCOUNTER add(const std::wstring& path) const {
			PDH_HCOUNTER counter{};
			if (query) PdhAddEnglishCounterW(query, path.c_str(), 0, &counter);
			return counter;
		}

		void sample() const { if (query) PdhCollectQueryData(query); }
	};

	std::optional<double> counter_value(PDH_HCOUNTER counter) {
		PDH_FMT_COUNTERVALUE value{};
		if (counter and PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE, nullptr, &value) == ERROR_SUCCESS
			and (value.CStatus == PDH_CSTATUS_VALID_DATA or value.CStatus == PDH_CSTATUS_NEW_DATA) and std::isfinite(value.doubleValue))
			return value.doubleValue;
		return std::nullopt;
	}

	uint64_t ticks(const FILETIME& time) {
		return (uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
	}

	constexpr uint64_t ticks_per_second = 10'000'000;

	long long percentage(double value) {
		return std::llround(std::clamp(value, 0.0, 100.0));
	}

	long long share(uint64_t value, uint64_t total) {
		return total == 0 ? 0 : percentage(100.0 * value / total);
	}

	void remember(deque<long long>& values, long long value, int limit) {
		values.push_back(value);
		while (std::cmp_greater(values.size(), std::max(1, limit))) values.pop_front();
	}
}

namespace Shared {
	long coreCount, page_size, clk_tck;

	void init() {
		SYSTEM_INFO info{};
		GetNativeSystemInfo(&info);
		coreCount = std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
		page_size = info.dwPageSize;
		clk_tck = ticks_per_second;

		wchar_t name[256]{};
		DWORD size = sizeof(name);
		if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
			L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, name, &size) == ERROR_SUCCESS)
			Cpu::cpuName = Cpu::trim_name(Win::to_utf8(name));
		if (Cpu::cpuName.empty()) Cpu::cpuName = "CPU";

		Cpu::collect();
#ifdef GPU_SUPPORT
		Gpu::init();
#endif
		Mem::collect();
	}
}

double Tools::system_uptime() {
	return GetTickCount64() / 1000.0;
}

namespace Cpu {
	bool got_sensors{}, cpu_temp_only{}, has_battery{}, supports_watts{};
	string cpuName, cpuHz;
	vector<string> available_fields{"Auto", "total", "user", "system", "idle"};
	vector<string> available_sensors{"Auto"};
	std::unordered_map<int, int> core_mapping;
	tuple<int, float, long, string> current_bat;

	auto get_core_mapping() -> std::unordered_map<int, int> { return {}; }

	auto get_battery() -> tuple<int, float, long, string> {
		SYSTEM_POWER_STATUS power{};
		has_battery = GetSystemPowerStatus(&power) and power.BatteryLifePercent <= 100 and not (power.BatteryFlag & 128);
		if (not has_battery) return {0, -1, 0, "unknown"};
		const auto status = (power.BatteryFlag & 8) ? "charging"
			: power.ACLineStatus == 0 ? "discharging"
			: power.BatteryLifePercent == 100 ? "full" : "unknown";
		const long seconds = power.BatteryLifeTime == DWORD(-1) ? 0 : static_cast<long>(power.BatteryLifeTime);
		return {power.BatteryLifePercent, -1, seconds, status};
	}

	string get_cpuHz() {
		struct ProcessorPowerInformation {
			ULONG number, max_mhz, current_mhz, mhz_limit, max_idle_state, current_idle_state;
		};
		vector<ProcessorPowerInformation> processors(Shared::coreCount);
		if (CallNtPowerInformation(ProcessorInformation, nullptr, 0, processors.data(),
			static_cast<ULONG>(processors.size() * sizeof(ProcessorPowerInformation))) != 0) return {};
		ULONG mhz = 0;
		for (const auto& processor : processors) mhz = std::max(mhz, processor.current_mhz);
		return mhz == 0 ? string{} : fmt::format("{:.2f}GHz", mhz / 1000.0);
	}

	auto collect(bool no_update) -> cpu_info& {
		static cpu_info cpu{};
		if (no_update and not cpu.core_percent.empty()) return cpu;

		static PerformanceQuery query;
		static const auto total = query.add(L"\\Processor Information(_Total)\\% Processor Time");
		static const auto user = query.add(L"\\Processor Information(_Total)\\% User Time");
		static const auto system = query.add(L"\\Processor Information(_Total)\\% Privileged Time");
		static const auto cores = [] {
			vector<PDH_HCOUNTER> counters;
			for (WORD group = 0; group < GetActiveProcessorGroupCount(); ++group) {
				for (DWORD number = 0; number < GetActiveProcessorCount(group); ++number)
					counters.push_back(query.add(fmt::format(L"\\Processor Information({},{})\\% Processor Time", group, number)));
			}
			return counters;
		}();

		static uint64_t last_total{}, last_idle{}, last_user{};
		double fallback_total = 0, fallback_user = 0;
		FILETIME idle{}, kernel{}, user_time{};
		if (GetSystemTimes(&idle, &kernel, &user_time)) {
			const auto now_total = ticks(kernel) + ticks(user_time);
			if (last_total != 0 and now_total > last_total) {
				fallback_total = 100.0 * ((now_total - last_total) - (ticks(idle) - last_idle)) / (now_total - last_total);
				fallback_user = 100.0 * (ticks(user_time) - last_user) / (now_total - last_total);
			}
			last_idle = ticks(idle);
			last_total = now_total;
			last_user = ticks(user_time);
		}

		query.sample();
		const auto total_value = percentage(counter_value(total).value_or(fallback_total));
		const auto user_value = percentage(counter_value(user).value_or(fallback_user));
		remember(cpu.cpu_percent.at("total"), total_value, Term::width * 2);
		remember(cpu.cpu_percent.at("user"), user_value, Term::width * 2);
		remember(cpu.cpu_percent.at("system"), percentage(counter_value(system).value_or(total_value - user_value)), Term::width * 2);
		remember(cpu.cpu_percent.at("idle"), 100 - total_value, Term::width * 2);
		cpu.core_percent.resize(Shared::coreCount);
		for (size_t i = 0; i < cpu.core_percent.size(); ++i) {
			const auto value = i < cores.size() ? counter_value(cores[i]) : std::nullopt;
			remember(cpu.core_percent[i], percentage(value.value_or(0)), 40);
		}
		if (Config::getB("show_cpu_freq")) cpuHz = get_cpuHz();
		if (Config::getB("show_battery")) current_bat = get_battery();
		return cpu;
	}
}

namespace Mem {
	bool has_swap{};
	int disk_ios{};
	static uint64_t total_memory{};

	uint64_t get_totalMem() {
		return std::max<uint64_t>(1, total_memory);
	}

	namespace {
		struct PageFile {
			uint64_t total_pages{}, used_pages{};
		};

		BOOL CALLBACK page_file_usage(void* data, ENUM_PAGE_FILE_INFORMATION* info, LPCWSTR) {
			auto& pagefile = *static_cast<PageFile*>(data);
			pagefile.total_pages += info->TotalSize;
			pagefile.used_pages += info->TotalInUse;
			return TRUE;
		}

		struct DiskCounters {
			PDH_HCOUNTER read{}, write{}, idle{};
		};

		void collect_disks(mem_info& mem) {
			static PerformanceQuery query;
			static std::map<string, DiskCounters> counters;
			const auto physical_only = Config::getB("only_physical");
			auto filter = ssplit(Config::getS("disks_filter"));
			const bool exclude = not filter.empty() and filter.front().starts_with("exclude=");
			if (exclude) filter.front().erase(0, 8);
			rng::for_each(filter, [](string& name) {
				name = str_to_upper(name);
				while (name.ends_with('\\') or name.ends_with('/')) name.pop_back();
			});

			auto old_order = std::exchange(mem.disks_order, {});
			const auto drives = GetLogicalDrives();
			for (int i = 0; i < 26; ++i) {
				if (not (drives & (1u << i))) continue;
				const wchar_t root[]{static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
				const auto type = GetDriveTypeW(root);
				if (type != DRIVE_FIXED and (physical_only or (type != DRIVE_REMOVABLE and type != DRIVE_RAMDISK and type != DRIVE_REMOTE)))
					continue;
				const auto drive = Win::to_utf8(std::wstring_view(root, 2));
				if (not filter.empty() and v_contains(filter, drive) == exclude) continue;

				ULARGE_INTEGER capacity{}, free{};
				if (not GetDiskFreeSpaceExW(root, nullptr, &capacity, &free) or capacity.QuadPart == 0) continue;

				mem.disks_order.push_back(drive);
				auto& disk = mem.disks[drive];
				disk.name = drive;
				disk.dev = root;
				disk.total = capacity.QuadPart;
				disk.free = std::min(capacity.QuadPart, free.QuadPart);
				disk.used = disk.total - disk.free;
				disk.used_percent = share(disk.used, disk.total);
				disk.free_percent = 100 - disk.used_percent;
				if (type == DRIVE_FIXED and not counters.contains(drive)) {
					const auto instance = std::wstring(root, 2);
					const auto path = L"\\LogicalDisk(" + instance + L")\\";
					counters.emplace(drive, DiskCounters{query.add(path + L"Disk Read Bytes/sec"),
						query.add(path + L"Disk Write Bytes/sec"), query.add(path + L"% Idle Time")});
				}
			}

			query.sample();
			disk_ios = 0;
			for (const auto& name : mem.disks_order) {
				const auto it = counters.find(name);
				if (it == counters.end() or not it->second.idle) continue;
				auto& disk = mem.disks.at(name);
				const auto& io = it->second;
				remember(disk.io_read, std::llround(std::max(0.0, counter_value(io.read).value_or(0))), Term::width * 2);
				remember(disk.io_write, std::llround(std::max(0.0, counter_value(io.write).value_or(0))), Term::width * 2);
				remember(disk.io_activity, percentage(100.0 - counter_value(io.idle).value_or(100)), Term::width * 2);
				++disk_ios;
			}

			if (Config::getB("swap_disk") and has_swap) {
				auto& disk = mem.disks["swap"];
				disk.name = "swap";
				disk.total = mem.stats.at("swap_total");
				disk.used = mem.stats.at("swap_used");
				disk.free = mem.stats.at("swap_free");
				disk.used_percent = share(disk.used, disk.total);
				disk.free_percent = 100 - disk.used_percent;
				mem.disks_order.insert(mem.disks_order.begin() + (not mem.disks_order.empty()), "swap");
			}
			std::erase_if(mem.disks, [&](const auto& disk) { return not v_contains(mem.disks_order, disk.first); });
			apply_disks_order(mem);
			if (mem.disks_order != old_order) redraw = true;
		}
	}

	auto collect(bool no_update) -> mem_info& {
		static mem_info mem;
		if (no_update and total_memory != 0) return mem;

		MEMORYSTATUSEX status{};
		status.dwLength = sizeof(status);
		if (GlobalMemoryStatusEx(&status)) {
			total_memory = status.ullTotalPhys;
			mem.stats["available"] = std::min(total_memory, status.ullAvailPhys);
			mem.stats["used"] = total_memory - mem.stats["available"];
		}

		static PerformanceQuery query;
		static const auto free_pages = query.add(L"\\Memory\\Free & Zero Page List Bytes");
		static const auto modified_pages = query.add(L"\\Memory\\Modified Page List Bytes");
		query.sample();
		if (const auto free = counter_value(free_pages); free.has_value()) {
			const auto free_bytes = static_cast<uint64_t>(std::max(0.0, *free));
			mem.stats["free"] = std::min(mem.stats["available"], free_bytes);
			const auto standby_bytes = mem.stats["available"] - mem.stats["free"];
			const auto modified_bytes = static_cast<uint64_t>(std::max(0.0, counter_value(modified_pages).value_or(0)));
			mem.stats["cached"] = std::min(total_memory, standby_bytes + modified_bytes);
		}
		else {
			PERFORMANCE_INFORMATION info{};
			if (GetPerformanceInfo(&info, sizeof(info)))
				mem.stats["cached"] = static_cast<uint64_t>(info.SystemCache) * info.PageSize;
		}

		PageFile pagefile;
		EnumPageFilesW(page_file_usage, &pagefile);
		mem.stats["swap_total"] = pagefile.total_pages * Shared::page_size;
		mem.stats["swap_used"] = std::min(pagefile.total_pages, pagefile.used_pages) * Shared::page_size;
		mem.stats["swap_free"] = mem.stats["swap_total"] - mem.stats["swap_used"];
		const bool had_swap = std::exchange(has_swap, mem.stats["swap_total"] > 0);
		if (had_swap != has_swap) redraw = true;

		for (const auto& name : mem_names)
			remember(mem.percent.at(name), share(mem.stats.at(name), total_memory), Term::width * 2);
		for (const auto& name : swap_names)
			remember(mem.percent.at(name), share(mem.stats.at(name), mem.stats.at("swap_total")), Term::width * 2);

		if (Config::getB("show_disks")) collect_disks(mem);
		return mem;
	}
}

namespace Net {
	string selected_iface;
	vector<string> interfaces;
	bool rescale = true;
	std::unordered_map<string, uint64_t> graph_max{{"download", 10'240}, {"upload", 10'240}};
	std::unordered_map<string, net_info> current_net;

	namespace {
		std::string ip_address(const SOCKADDR* address) {
			char text[INET6_ADDRSTRLEN]{};
			if (address->sa_family == AF_INET) {
				const auto* ipv4 = reinterpret_cast<const SOCKADDR_IN*>(address);
				InetNtopA(AF_INET, &ipv4->sin_addr, text, sizeof(text));
			}
			else if (address->sa_family == AF_INET6) {
				const auto* ipv6 = reinterpret_cast<const SOCKADDR_IN6*>(address);
				InetNtopA(AF_INET6, &ipv6->sin6_addr, text, sizeof(text));
			}
			return text;
		}

		void update_stat(net_info& net, const string& direction, uint64_t bytes, double elapsed) {
			auto& stat = net.stat.at(direction);
			auto& history = net.bandwidth.at(direction);
			stat.speed = history.empty() or elapsed <= 0 or bytes < stat.last
				? 0 : static_cast<uint64_t>((bytes - stat.last) / elapsed);
			stat.last = bytes;
			stat.total = bytes >= stat.offset ? bytes - stat.offset : bytes;
			if (bytes < stat.offset) stat.offset = 0;
			stat.top = std::max(stat.top, stat.speed);
			remember(history, stat.speed, Term::width * 2);
		}

		void update_scale(const net_info& net) {
			if (not Config::getB("net_auto")) return;
			const auto download = net.stat.at("download").speed;
			const auto upload = net.stat.at("upload").speed;
			for (const auto* direction : {"download", "upload"}) {
				const auto speed = Config::getB("net_sync") ? std::max(download, upload)
					: net.stat.at(direction).speed;
				auto& scale = graph_max.at(direction);
				if (rescale or speed > scale or speed < scale / 4)
					scale = std::max<uint64_t>(10'240, speed + speed / 2);
			}
			rescale = false;
		}
	}

	auto collect(bool no_update) -> net_info& {
		static net_info empty;
		if (no_update and current_net.contains(selected_iface)) {
			auto& selected = current_net.at(selected_iface);
			update_scale(selected);
			return selected;
		}

		ULONG size = 15 * 1024;
		std::vector<std::byte> buffer(size);
		auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
		constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
		auto result = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, adapters, &size);
		if (result == ERROR_BUFFER_OVERFLOW) {
			buffer.resize(size);
			adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
			result = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, adapters, &size);
		}
		if (result != NO_ERROR and result != ERROR_NO_DATA)
			return current_net.contains(selected_iface) ? current_net.at(selected_iface) : empty;

		static uint64_t last_sample{};
		const auto now = GetTickCount64();
		const auto elapsed = (now - last_sample) / 1000.0;
		last_sample = now;

		SOCKADDR_IN destination{};
		destination.sin_family = AF_INET;
		destination.sin_addr.s_addr = 0x01010101;
		DWORD route_index{};
		GetBestInterfaceEx(reinterpret_cast<SOCKADDR*>(&destination), &route_index);

		interfaces.clear();
		string route_iface, busiest_connected;
		uint64_t busiest_bytes{};
		for (auto* adapter = result == NO_ERROR ? adapters : nullptr; adapter; adapter = adapter->Next) {
			if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK or not adapter->FriendlyName) continue;
			MIB_IF_ROW2 row{};
			row.InterfaceLuid = adapter->Luid;
			if (GetIfEntry2(&row) != NO_ERROR) continue;

			const auto name = replace_ascii_control(Win::to_utf8(adapter->FriendlyName));
			if (name.empty()) continue;
			interfaces.push_back(name);
			auto& net = current_net[name];
			const auto old_address = net.ipv4.empty() ? net.ipv6 : net.ipv4;
			net.connected = row.OperStatus == IfOperStatusUp;
			net.ipv4.clear();
			net.ipv6.clear();
			for (auto* addr = adapter->FirstUnicastAddress; addr; addr = addr->Next) {
				const auto* address = addr->Address.lpSockaddr;
				if (not address) continue;
				if (address->sa_family == AF_INET and net.ipv4.empty()) net.ipv4 = ip_address(address);
				if (address->sa_family == AF_INET6 and net.ipv6.empty()) net.ipv6 = ip_address(address);
			}
			if (name == selected_iface and old_address != (net.ipv4.empty() ? net.ipv6 : net.ipv4)) redraw = true;
			update_stat(net, "download", row.InOctets, elapsed);
			update_stat(net, "upload", row.OutOctets, elapsed);

			const auto bytes = row.InOctets + row.OutOctets;
			if (net.connected and adapter->IfIndex == route_index) route_iface = name;
			if (net.connected and (busiest_connected.empty() or bytes > busiest_bytes)) {
				busiest_connected = name;
				busiest_bytes = bytes;
			}
		}

		rng::sort(interfaces);
		std::erase_if(current_net, [](const auto& entry) { return not v_contains(interfaces, entry.first); });
		if (not current_net.contains(selected_iface)) {
			const auto& preferred = Config::getS("net_iface");
			if (current_net.contains(preferred)) selected_iface = preferred;
			else if (not route_iface.empty()) selected_iface = route_iface;
			else if (not busiest_connected.empty()) selected_iface = busiest_connected;
			else selected_iface = interfaces.empty() ? string{} : interfaces.front();
			redraw = rescale = true;
		}
		if (selected_iface.empty()) return empty;
		auto& selected = current_net.at(selected_iface);
		update_scale(selected);
		return selected;
	}
}

namespace Proc {
	int collapse = -1, expand = -1, toggle_children = -1, collapse_all = -1, filter_found{};
	atomic<int> numpids{};
	detail_container detailed;

	namespace {
		vector<proc_info> processes;
		constexpr std::array priority_classes{IDLE_PRIORITY_CLASS, BELOW_NORMAL_PRIORITY_CLASS,
			NORMAL_PRIORITY_CLASS, ABOVE_NORMAL_PRIORITY_CLASS, HIGH_PRIORITY_CLASS};
		constexpr std::array<std::string_view, 5> priority_names{"Idle", "Below", "Normal", "Above", "High"};

		string process_owner(HANDLE process) {
			HANDLE raw_token{};
			if (not OpenProcessToken(process, TOKEN_QUERY, &raw_token)) return {};
			const Handle token(raw_token);
			DWORD size{};
			GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
			if (size == 0) return {};
			vector<std::byte> data(size);
			if (not GetTokenInformation(token.get(), TokenUser, data.data(), size, &size)) return {};
			const auto sid = reinterpret_cast<const TOKEN_USER*>(data.data())->User.Sid;
			const auto key = string(static_cast<const char*>(sid), GetLengthSid(sid));
			static std::unordered_map<string, string> users;
			if (const auto it = users.find(key); it != users.end()) return it->second;

			wchar_t name[257]{}, domain[257]{};
			DWORD name_size = std::size(name), domain_size = std::size(domain);
			SID_NAME_USE type{};
			if (LookupAccountSidW(nullptr, sid, name, &name_size, domain, &domain_size, &type))
				return users.emplace(key, replace_ascii_control(Win::to_utf8(name))).first->second;
			return {};
		}

		std::optional<vector<proc_info>> sample_processes(const vector<proc_info>& previous, bool per_core) {
			static uint64_t last_sample{};
			const Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
			if (not snapshot) return std::nullopt;
			PROCESSENTRY32W entry{};
			entry.dwSize = sizeof(entry);
			if (not Process32FirstW(snapshot.get(), &entry)) return std::nullopt;

			FILETIME now{};
			GetSystemTimePreciseAsFileTime(&now);
			const auto stamp = ticks(now);
			const auto elapsed = last_sample != 0 and stamp > last_sample ? stamp - last_sample : 0;
			const auto cpu_scale = per_core ? 1.0 : static_cast<double>(Shared::coreCount);

			std::unordered_map<size_t, const proc_info*> by_pid;
			by_pid.reserve(previous.size());
			for (const auto& item : previous) by_pid.emplace(item.pid, &item);

			vector<proc_info> result;
			result.reserve(previous.size());
			do {
				if (Runner::stopping) return std::nullopt;
				if (entry.th32ProcessID == 0) continue;
				proc_info proc;
				proc.pid = entry.th32ProcessID;
				proc.ppid = entry.th32ParentProcessID;
				proc.threads = entry.cntThreads;
				proc.name = replace_ascii_control(Win::to_utf8(entry.szExeFile));
				proc.cmd = proc.name;
				proc.short_cmd = proc.name;
				proc.user = "?";
				proc.p_nice = -1;
				proc.state = 'R';

				const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
				if (process) {
					FILETIME creation{}, exit{}, kernel{}, user{};
					if (GetProcessTimes(process.get(), &creation, &exit, &kernel, &user)) {
						proc.cpu_s = ticks(creation);
						proc.cpu_t = ticks(kernel) + ticks(user);
						if (proc.cpu_s > 0 and stamp > proc.cpu_s)
							proc.cpu_c = 100.0 * proc.cpu_t / (stamp - proc.cpu_s) / cpu_scale;
					}
					PROCESS_MEMORY_COUNTERS memory{};
					if (GetProcessMemoryInfo(process.get(), &memory, sizeof(memory))) proc.mem = memory.WorkingSetSize;

					const auto old = by_pid.find(proc.pid);
					if (old != by_pid.end() and proc.cpu_s != 0 and old->second->cpu_s == proc.cpu_s) {
						const auto& prior = *old->second;
						if (elapsed != 0 and proc.cpu_t >= prior.cpu_t)
							proc.cpu_p = std::min(100.0 * Shared::coreCount / cpu_scale, 100.0 * (proc.cpu_t - prior.cpu_t) / elapsed / cpu_scale);
						proc.cmd = prior.cmd;
						proc.user = prior.user;
						proc.collapsed = prior.collapsed;
					}
					else {
						wchar_t executable[1024]{};
						DWORD size = std::size(executable);
						if (QueryFullProcessImageNameW(process.get(), 0, executable, &size))
							proc.cmd = replace_ascii_control(Win::to_utf8(std::wstring_view(executable, size)));
						if (auto owner = process_owner(process.get()); not owner.empty()) proc.user = std::move(owner);
					}
					const auto priority = rng::find(priority_classes, GetPriorityClass(process.get()));
					if (priority != priority_classes.end()) proc.p_nice = priority - priority_classes.begin();
				}
				else if (const auto old = by_pid.find(proc.pid); old != by_pid.end() and old->second->name == proc.name) {
					proc.collapsed = old->second->collapsed;
				}
				result.push_back(std::move(proc));
			} while (Process32NextW(snapshot.get(), &entry));

			// A parent PID may have been recycled since its child started.
			by_pid.clear();
			for (const auto& proc : result) by_pid.emplace(proc.pid, &proc);
			for (auto& proc : result) {
				const auto parent = by_pid.find(proc.ppid);
				if (parent == by_pid.end() or proc.ppid == proc.pid
					or (proc.cpu_s != 0 and parent->second->cpu_s > proc.cpu_s))
					proc.ppid = 0;
			}
			// Inaccessible processes can lack start times. Break any remaining parent cycles.
			for (auto& proc : result) {
				auto parent = proc.ppid;
				for (size_t depth = 0; parent != 0 and depth < result.size(); ++depth) {
					if (parent == proc.pid) {
						proc.ppid = 0;
						break;
					}
					parent = by_pid.at(parent)->ppid;
				}
			}
			last_sample = stamp;
			return result;
		}

		void collect_details(const vector<proc_info>& sampled, bool new_sample) {
			if (not Config::getB("show_detailed")) return;
			const auto pid = static_cast<size_t>(Config::getI("detailed_pid"));
			const auto entry = rng::find(sampled, pid, &proc_info::pid);
			const bool alive = entry != sampled.end();
			const bool new_target = detailed.last_pid != pid;
			if (new_target) {
				detailed = {};
				detailed.last_pid = pid;
			}
			if (not alive or (not new_target and detailed.entry.cpu_s != 0 and detailed.entry.cpu_s != entry->cpu_s)) {
				if (detailed.status != "Dead") redraw = true;
				detailed.status = "Dead";
				if (detailed.mem_bytes.empty()) detailed.mem_bytes.push_back(0);
				if (detailed.cpu_percent.empty()) detailed.cpu_percent.push_back(0);
				return;
			}
			if (not new_sample and not new_target) return;
			detailed.entry = *entry;
			detailed.status = "Running";
			if (not Config::getB("proc_per_core")) detailed.entry.cpu_p *= Shared::coreCount;
			remember(detailed.cpu_percent, percentage(detailed.entry.cpu_p), width);
			remember(detailed.mem_bytes, entry->mem, width);
			detailed.memory = floating_humanizer(entry->mem);
			if (detailed.first_mem < 1 or static_cast<uint64_t>(detailed.first_mem) < entry->mem / 2
				or static_cast<uint64_t>(detailed.first_mem) > entry->mem * 4) {
				const auto scale = std::clamp<uint64_t>(entry->mem * 2, 1, Mem::get_totalMem());
				if (detailed.first_mem != static_cast<long long>(scale)) redraw = true;
				detailed.first_mem = scale;
			}
			if (const auto parent = rng::find(sampled, entry->ppid, &proc_info::pid); parent != sampled.end())
				detailed.parent = parent->name;

			FILETIME now{};
			GetSystemTimePreciseAsFileTime(&now);
			if (entry->cpu_s != 0 and ticks(now) >= entry->cpu_s)
				detailed.elapsed = sec_to_dhms((ticks(now) - entry->cpu_s) / ticks_per_second, false, true);

			const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid)));
			IO_COUNTERS io{};
			if (process and GetProcessIoCounters(process.get(), &io)) {
				detailed.io_read = floating_humanizer(io.ReadTransferCount);
				detailed.io_write = floating_humanizer(io.WriteTransferCount);
			}
		}

		void update_tree(const string& sorting, bool reverse, const string& filter, bool tree_changed) {
			rng::stable_sort(processes, rng::less{}, &proc_info::ppid);
			_auto_collapse_oversized(processes, tree_changed);
			const bool locate_selection = toggle_children != -1 or collapse != -1 or expand != -1 or collapse_all != -1;
			if (toggle_children != -1)
				for (auto& child : rng::equal_range(processes, static_cast<uint64_t>(toggle_children), rng::less{}, &proc_info::ppid))
					child.collapsed = not child.collapsed;
			if (const auto target = collapse != -1 ? collapse : expand; target != -1) {
				const auto found = rng::find(processes, static_cast<size_t>(target), &proc_info::pid);
				if (found != processes.end()) found->collapsed = collapse == expand ? not found->collapsed : collapse != -1;
			}
			if (collapse_all != -1) toggle_tree_collapse(processes);
			toggle_children = collapse = expand = collapse_all = -1;

			vector<tree_proc> roots;
			for (auto& proc : rng::equal_range(processes, uint64_t{0}, rng::less{}, &proc_info::ppid))
				_tree_gen(proc, processes, roots, 0, false, filter, false, true, not filter.empty());

			int index = 0;
			tree_sort(roots, sorting, reverse, false, index, processes.size());
			for (auto it = roots.begin(); it != roots.end(); ++it)
				_collect_prefixes(*it, std::next(it) == roots.end());
			rng::stable_sort(processes, rng::less{}, &proc_info::tree_index);

			if (locate_selection and Config::ints.at("proc_selected") > 0) {
				const auto selected = rng::find(processes, static_cast<size_t>(selected_pid), &proc_info::pid);
				if (selected == processes.end() or selected->tree_index >= processes.size()) return;
				const int position = selected->tree_index;
				auto& start = Config::ints.at("proc_start");
				if (start > position or start <= position - select_max) start = std::max(0, position - 1);
				Config::ints.at("proc_selected") = position - start + 1;
			}
		}

		bool same_process(const Handle& process, uint64_t created) {
			FILETIME creation{}, exit{}, kernel{}, user{};
			return created != 0 and GetProcessTimes(process.get(), &creation, &exit, &kernel, &user) and ticks(creation) == created;
		}
	}

	action_target get_action_target(int pid) {
		const auto found = rng::find(processes, static_cast<size_t>(pid), &proc_info::pid);
		if (found == processes.end()) return {.pid = pid, .priority = -1, .name = {}};
		return {pid, found->cpu_s, static_cast<int>(found->p_nice), found->name};
	}

	std::string_view priority_name(int priority) {
		return priority >= 0 and std::cmp_less(priority, priority_names.size()) ? priority_names.at(priority) : "?";
	}

	namespace {
		template <class Action>
		int with_process(const action_target& target, DWORD access, Action action) {
			if (target.pid <= 0 or target.created == 0) return ESRCH;
			const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | access, FALSE, static_cast<DWORD>(target.pid)));
			if (not process) return GetLastError() == ERROR_ACCESS_DENIED ? EPERM : ESRCH;
			if (not same_process(process, target.created)) return ESRCH;
			return action(process.get()) ? 0 : EPERM;
		}
	}

	int set_priority(const action_target& target, int priority) {
		if (priority < 0 or std::cmp_greater_equal(priority, priority_classes.size())) return EINVAL;
		return with_process(target, PROCESS_SET_INFORMATION, [priority](HANDLE process) {
			return SetPriorityClass(process, priority_classes.at(priority));
		});
	}

	int terminate(const action_target& target) {
		return with_process(target, PROCESS_TERMINATE, [](HANDLE process) { return TerminateProcess(process, 1); });
	}

	auto collect(bool no_update) -> vector<proc_info>& {
		static vector<proc_info> sampled;
		static bool was_tree{};
		const auto tree = Config::getB("proc_tree");
		const auto reverse = Config::getB("proc_reversed");
		const auto paused = Config::getB("pause_proc_list");
		const auto& filter = Config::getS("proc_filter");
		const auto& sorting = Config::getS("proc_sorting");

		bool new_sample = false;
		if (not no_update or sampled.empty()) {
			if (auto latest = sample_processes(sampled, Config::getB("proc_per_core"))) {
				sampled = std::move(*latest);
				new_sample = true;
			}
		}
		collect_details(sampled, new_sample);

		if ((new_sample and not paused) or processes.empty()) {
			for (auto& proc : sampled) {
				const auto previous = rng::find(processes, proc.pid, &proc_info::pid);
				if (previous != processes.end() and previous->cpu_s == proc.cpu_s and previous->name == proc.name)
					proc.collapsed = previous->collapsed;
			}
			processes = sampled;
		}

		filter_found = 0;
		for (auto& proc : processes) {
			proc.filtered = not tree and not filter.empty() and not matches_filter(proc, filter);
			filter_found += proc.filtered;
		}
		proc_sorter(processes, sorting, reverse, tree);
		if (tree) update_tree(sorting, reverse, filter, not was_tree);
		was_tree = tree;
		numpids = static_cast<int>(processes.size()) - filter_found;
		return processes;
	}
}
