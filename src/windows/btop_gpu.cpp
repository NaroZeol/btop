// SPDX-License-Identifier: Apache-2.0

#include <windows.h>
#include <shlobj.h>
#undef ERROR

#include <algorithm>
#include <cmath>

#include "../btop_shared.hpp"
#include "../btop_tools.hpp"

namespace Gpu {
	namespace {
		// NVML's C ABI. Load it only when installed by the GPU driver.
		using Device = void*;
		struct Utilization {
			unsigned gpu, memory;
		};

		struct Memory {
			unsigned long long total, free, used;
		};
		using Metric = int (*)(Device, unsigned*);
		using IndexedMetric = int (*)(Device, int, unsigned*);
		using CodecMetric = int (*)(Device, unsigned*, unsigned*);

		constexpr int nvml_clock_graphics = 0;
		constexpr int nvml_clock_memory = 2;
		constexpr int nvml_temperature_gpu = 0;
		constexpr int nvml_temperature_threshold_shutdown = 0;
		constexpr int nvml_pcie_tx_bytes = 0;
		constexpr int nvml_pcie_rx_bytes = 1;

		HMODULE nvml{};
		int (*stop_nvml)(){};
		int (*get_utilization)(Device, Utilization*){};
		int (*get_memory)(Device, Memory*){};
		Metric get_power{}, get_power_limit{};
		IndexedMetric get_clock{}, get_temperature{}, get_temperature_limit{}, get_pcie{};
		CodecMetric get_encoder{}, get_decoder{};
		vector<Device> devices;
		vector<gpu_info> gpus;

		template <typename Function>
		Function load(const char* name) {
			return reinterpret_cast<Function>(GetProcAddress(nvml, name));
		}

		HMODULE open_driver() {
			if (const auto module = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
				return module;
			wchar_t program_files[MAX_PATH]{};
			if (SHGetFolderPathW(nullptr, CSIDL_PROGRAM_FILES, nullptr, SHGFP_TYPE_CURRENT, program_files) != S_OK)
				return nullptr;
			const auto path = std::filesystem::path(program_files) / L"NVIDIA Corporation" / L"NVSMI" / L"nvml.dll";
			return LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
		}

		void append(deque<long long>& values, long long value, int limit) {
			values.push_back(value);
			while (std::cmp_greater(values.size(), std::max(1, limit))) values.pop_front();
		}

		long long share(uint64_t part, uint64_t total) {
			return total == 0 ? 0 : std::clamp(std::llround(100.0 * part / total), 0ll, 100ll);
		}

		void sample(Device device, gpu_info& gpu, bool first) {
			auto& supported = gpu.supported_functions;
			unsigned value{};
			Utilization util{};
			const bool has_utilization = get_utilization and get_utilization(device, &util) == 0;
			Memory memory{};
			const bool has_memory = get_memory and get_memory(device, &memory) == 0 and memory.total != 0;

			if (first) {
				supported.gpu_utilization = supported.mem_utilization = has_utilization;
				supported.mem_total = supported.mem_used = has_memory;
				supported.pwr_usage = get_power_limit and get_power_limit(device, &value) == 0 and value > 0;
				if (supported.pwr_usage) gpu.pwr_max_usage = value;
				supported.pwr_state = false;
				if (get_temperature_limit and get_temperature_limit(device, nvml_temperature_threshold_shutdown, &value) == 0)
					gpu.temp_max = value;
			}

			append(gpu.gpu_percent.at("gpu-totals"), util.gpu, Term::width * 2);
			append(gpu.mem_utilization_percent, util.memory, Term::width);
			if (has_memory) {
				gpu.mem_total = memory.total;
				gpu.mem_used = memory.used;
			}
			append(gpu.gpu_percent.at("gpu-vram-totals"), share(gpu.mem_used, gpu.mem_total), Term::width * 2);

			auto metric = [first](bool& enabled, bool success, auto& field, unsigned reading) {
				if (first) enabled = success;
				if (success) field = reading;
			};

			auto update_indexed = [&](IndexedMetric getter, int index, bool& enabled, auto& field) {
				unsigned reading{};
				const bool success = (first or enabled) and getter and getter(device, index, &reading) == 0;
				metric(enabled, success, field, reading);
			};

			update_indexed(get_clock, nvml_clock_graphics, supported.gpu_clock, gpu.gpu_clock_speed);
			update_indexed(get_clock, nvml_clock_memory, supported.mem_clock, gpu.mem_clock_speed);

			const bool power_ok = supported.pwr_usage and get_power and get_power(device, &value) == 0;
			metric(supported.pwr_usage, power_ok, gpu.pwr_usage, value);
			append(gpu.gpu_percent.at("gpu-pwr-totals"), share(gpu.pwr_usage, gpu.pwr_max_usage), Term::width);

			unsigned temperature{};
			if (const bool success = get_temperature and get_temperature(device, nvml_temperature_gpu, &temperature) == 0; success)
				append(gpu.temp, temperature, 18);
			else if (first)
				supported.temp_info = false;

			unsigned sent{}, received{};
			const bool pcie_ok = get_pcie and get_pcie(device, nvml_pcie_tx_bytes, &sent) == 0 and get_pcie(device, nvml_pcie_rx_bytes, &received) == 0;
			metric(supported.pcie_txrx, pcie_ok, gpu.pcie_tx, sent);
			if (pcie_ok) gpu.pcie_rx = received;

			auto update_codec = [&](CodecMetric getter, bool& enabled, long long& field) {
				unsigned reading{}, period{};
				const bool success = (first or enabled) and getter and getter(device, &reading, &period) == 0;
				metric(enabled, success, field, reading);
			};
			update_codec(get_encoder, supported.encoder_utilization, gpu.encoder_utilization);
			update_codec(get_decoder, supported.decoder_utilization, gpu.decoder_utilization);
		}
	}

	void init() {
		nvml = open_driver();
		if (not nvml) return;

		const auto start = load<int (*)()>("nvmlInit_v2");
		const auto stop = load<int (*)()>("nvmlShutdown");
		const auto count_devices = load<int (*)(unsigned*)>("nvmlDeviceGetCount_v2");
		const auto get_device = load<int (*)(unsigned, Device*)>("nvmlDeviceGetHandleByIndex_v2");
		const auto get_name = load<int (*)(Device, char*, unsigned)>("nvmlDeviceGetName");
		if (not start or not stop or not count_devices or not get_device or start() != 0) {
			shutdown();
			return;
		}
		stop_nvml = stop;

		get_utilization = load<decltype(get_utilization)>("nvmlDeviceGetUtilizationRates");
		get_memory = load<decltype(get_memory)>("nvmlDeviceGetMemoryInfo");
		get_power_limit = load<Metric>("nvmlDeviceGetPowerManagementLimit");
		get_power = load<Metric>("nvmlDeviceGetPowerUsage");
		get_clock = load<IndexedMetric>("nvmlDeviceGetClockInfo");
		get_temperature_limit = load<IndexedMetric>("nvmlDeviceGetTemperatureThreshold");
		get_temperature = load<IndexedMetric>("nvmlDeviceGetTemperature");
		get_pcie = load<IndexedMetric>("nvmlDeviceGetPcieThroughput");
		get_encoder = load<CodecMetric>("nvmlDeviceGetEncoderUtilization");
		get_decoder = load<CodecMetric>("nvmlDeviceGetDecoderUtilization");

		unsigned device_count{};
		if (count_devices(&device_count) != 0) return;
		for (unsigned i = 0; i < device_count and devices.size() < 6; ++i) {
			Device device{};
			if (get_device(i, &device) != 0) continue;
			gpu_info gpu{};
			sample(device, gpu, true);
			if (not gpu.supported_functions.gpu_utilization and not gpu.supported_functions.mem_total) continue;
			char name[96]{};
			if (get_name) get_name(device, name, sizeof(name));
			gpu_names.emplace_back(*name ? name : "NVIDIA GPU");
			devices.push_back(device);
			const auto& supported = gpu.supported_functions;
			gpu_b_height_offsets.push_back(supported.gpu_utilization + supported.pwr_usage
				+ (supported.encoder_utilization or supported.decoder_utilization)
				+ (supported.mem_total or supported.mem_used)
					* (1 + 2 * (supported.mem_total and supported.mem_used) + 2 * supported.mem_utilization));
			if (supported.pwr_usage) gpu_pwr_total_max += gpu.pwr_max_usage;
			gpus.push_back(std::move(gpu));
		}

		count = static_cast<int>(gpus.size());
		if (gpus.empty()) {
			shutdown();
			return;
		}
		for (const auto& [key, ignored] : gpus.front().gpu_percent) Cpu::available_fields.push_back(key);
		for (const auto& [key, ignored] : shared_gpu_percent) Cpu::available_fields.push_back(key);
		collect();
	}

	void shutdown() {
		if (stop_nvml) stop_nvml();
		if (nvml) FreeLibrary(nvml);
		stop_nvml = nullptr;
		nvml = nullptr;
	}

	auto collect(bool no_update) -> vector<gpu_info>& {
		if (no_update or gpus.empty()) return gpus;
		long long utilization{}, used{}, total{}, power{};
		for (size_t i = 0; i < gpus.size(); ++i) {
			auto& gpu = gpus[i];
			sample(devices[i], gpu, false);
			utilization += gpu.gpu_percent.at("gpu-totals").back();
			used += gpu.mem_used;
			total += gpu.mem_total;
			power += gpu.pwr_usage;
		}
		append(shared_gpu_percent.at("gpu-average"), utilization / gpus.size(), Term::width * 2);
		append(shared_gpu_percent.at("gpu-vram-total"), share(used, total), Term::width * 2);
		append(shared_gpu_percent.at("gpu-pwr-total"), share(power, gpu_pwr_total_max), Term::width * 2);
		return gpus;
	}
}
