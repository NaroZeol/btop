// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace Win {
	std::string to_utf8(std::wstring_view value);
	std::filesystem::path get_executable_dir();
	std::filesystem::path get_local_appdata();
	bool poll_input(std::string& input, uint64_t timeout);
	void interrupt_input();
}
