// SPDX-License-Identifier: Apache-2.0
// Ascend DCMI telemetry. Load the driver at runtime so builds need no Ascend SDK.
#if defined(__linux__) && defined(GPU_SUPPORT)
#include <algorithm>
#include <array>
#include <dlfcn.h>
#include <string>
#include <vector>

#include "../btop_shared.hpp"
#include "../btop_log.hpp"

namespace Gpu {
	extern std::vector<gpu_info> gpus;
	extern std::vector<std::string> gpu_names;
}

namespace Gpu::Ascend {
	namespace {
		// DCMI ABI, matching dcmi_interface_api.h and nputop/api/libdcmi.py.
		struct HbmInfo {
			unsigned long long size;
			unsigned int frequency;
			unsigned long long used;
			int temperature;
			unsigned int bandwidth;
		};

		struct ChipInfo {
			char type[32], name[32], version[32];
			unsigned int cores;
			char npu_name[32];
		};

		struct Device {
			int card, chip;
			bool degraded = false;
		};

		void* library = nullptr;
		std::vector<Device> devices;
		size_t offset = 0;
		int (*utilization)(int, int, int, unsigned int*);
		int (*memory)(int, int, HbmInfo*);
		int (*power)(int, int, int*);
		int (*temperature)(int, int, int*);

		template<typename T>
		T symbol(const char* name) {
			return reinterpret_cast<T>(dlsym(library, name));
		}

		void sample(Device& device, gpu_info& gpu) {
			const auto [card, chip, degraded] = device;
			constexpr int npu_overall = 13, ai_core = 2;
			unsigned int usage{}, core{};
			int watts_tenths{}, degrees{};
			HbmInfo hbm{};
			const bool valid_usage = utilization and utilization(card, chip, npu_overall, &usage) == 0 and usage <= 100;
			const bool valid_core = utilization and utilization(card, chip, ai_core, &core) == 0 and core <= 100;
			const bool got_hbm = memory and memory(card, chip, &hbm) == 0;
			const bool valid_bandwidth = got_hbm and hbm.bandwidth <= 100;
			const bool valid_memory = got_hbm and hbm.size > 0
				and hbm.size < (1ULL << 32) and hbm.used <= hbm.size;
			const bool valid_power = power and power(card, chip, &watts_tenths) == 0 and watts_tenths >= 0;
			const bool valid_temp = temperature and temperature(card, chip, &degrees) == 0 and degrees >= -40 and degrees <= 150;

			gpu.valid = {valid_usage, valid_memory, valid_power, valid_temp, valid_bandwidth};
			gpu.ai_core_percent = valid_core ? static_cast<int>(core) : -1;
			if (memory) gpu.mem_utilization_percent.push_back(valid_bandwidth ? hbm.bandwidth : 0);
			auto& history = gpu.gpu_percent.at("gpu-totals");
			history.push_back(valid_usage ? usage : 0);
			if (valid_memory) {
				gpu.mem_total = hbm.size << 20;
				gpu.mem_used = hbm.used << 20;
			}
			gpu.pwr_usage = valid_power ? watts_tenths * 100LL : 0;
			if (valid_temp) gpu.temp.push_back(degrees);
			gpu.gpu_percent.at("gpu-vram-totals").push_back(valid_memory ? gpu.mem_used * 100 / gpu.mem_total : 0);
			gpu.gpu_percent.at("gpu-pwr-totals").push_back(std::clamp(gpu.pwr_usage * 100 / gpu.pwr_max_usage, 0LL, 100LL));

			device.degraded = (utilization and (!valid_usage or !valid_core)) or (memory and (!valid_memory or !valid_bandwidth))
				or (power and !valid_power) or (temperature and !valid_temp);
			if (device.degraded != degraded) {
				if (device.degraded) Logger::warning("DCMI {}:{} incomplete sample, retaining available readings", card, chip);
				else Logger::info("DCMI {}:{} sampling recovered", card, chip);
			}
		}
	}

	void shutdown() {
		devices.clear();
		if (library) dlclose(library);
		library = nullptr;
	}

	void collect() {
		for (size_t i = 0; i < devices.size(); ++i)
			sample(devices[i], gpus[offset + i]);
	}

	void init() {
		if (library) return;
		for (const auto path : {"/usr/local/Ascend/driver/lib64/driver/libdcmi.so",
				"/usr/local/Ascend/driver/lib64/libdcmi.so",
				"/usr/local/Ascend/ascend-toolkit/latest/aarch64-linux/lib64/libdcmi.so",
				"/usr/local/Ascend/ascend-toolkit/latest/aarch64-linux/lib64/driver/libdcmi.so",
				"libdcmi.so"}) {
			library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
			if (library) break;
		}
		if (!library) return;

		const auto start = symbol<int (*)()>("dcmi_init");
		const auto cards = symbol<int (*)(int*, int*, int)>("dcmi_get_card_num_list");
		const auto chips = symbol<int (*)(int, int*)>("dcmi_get_device_num_in_card");
		const auto rated = symbol<int (*)(int, int, int, int, void*, unsigned int*)>("dcmi_get_device_info");
		const auto info = symbol<int (*)(int, int, ChipInfo*)>("dcmi_get_device_chip_info_v2");
		utilization = symbol<decltype(utilization)>("dcmi_get_device_utilization_rate");
		memory = symbol<decltype(memory)>("dcmi_get_device_hbm_info");
		if (!memory) memory = symbol<decltype(memory)>("dcmi_get_hbm_info");
		power = symbol<decltype(power)>("dcmi_get_device_power_info");
		temperature = symbol<decltype(temperature)>("dcmi_get_device_temperature");

		std::array<int, 64> ids{};
		int count{};
		if (!start or !cards or !chips or (!utilization and !memory and !power and !temperature)
			or start() != 0 or cards(&count, ids.data(), ids.size()) != 0 or count < 0 or count > int(ids.size())) {
			Logger::warning("DCMI initialization or device enumeration failed");
			return shutdown();
		}

		offset = gpus.size();
		for (int i = 0; i < count; ++i) {
			int n{};
			if (chips(ids[i], &n) != 0 or n < 1 or n > 64) continue;
			for (int chip = 0; chip < n; ++chip) {
				ChipInfo model{};
				std::string name = "Ascend";
				if (info and info(ids[i], chip, &model) == 0 and (model.npu_name[0] or model.name[0])) {
					const char* value = model.npu_name[0] ? model.npu_name : model.name;
					name.assign(value, std::find(value, value + sizeof(model.name), '\0'));
				}
				gpu_names.push_back(name + " " + std::to_string(ids[i]) + (n > 1 ? ":" + std::to_string(chip) : ""));
				devices.push_back({ids[i], chip});
				auto& gpu = gpus.emplace_back();
				gpu.is_ascend = true;
				gpu.supported_functions = {
					.gpu_utilization = utilization != nullptr, .mem_utilization = memory != nullptr,
					.gpu_clock = false, .mem_clock = false, .pwr_usage = power != nullptr,
					.pwr_state = false, .temp_info = temperature != nullptr,
					.mem_total = memory != nullptr, .mem_used = memory != nullptr,
					.pcie_txrx = false, .encoder_utilization = false, .decoder_utilization = false
				};
				gpu.pwr_usage = 0;
				// LP / GET_POWER_INFO. As in nputop, infer mW for the graph reference.
				struct RatedPower { unsigned int mw; unsigned char reserved[32]; } reference{};
				unsigned int size = sizeof(reference);
				if (power and rated and rated(ids[i], chip, 8, 10, &reference, &size) == 0
					and size == sizeof(reference) and reference.mw >= 1000 and reference.mw <= 2000000)
					gpu.pwr_max_usage = reference.mw;
				else if (name.find("910B2") != std::string::npos)
					gpu.pwr_max_usage = 450000;
				if (power) gpu_pwr_total_max += gpu.pwr_max_usage;
			}
		}
		if (devices.empty()) return shutdown();
		Logger::info("Using DCMI for {} Ascend device(s)", devices.size());
		collect();
	}
}
#endif
