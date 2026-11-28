// SPDX-License-Identifier: Apache-2.0

#include "btop.hpp"

#include <iterator>
#include <ranges>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include "windows/btop_windows.hpp"

auto wmain(int argc, wchar_t* argv[]) -> int {
	std::vector<std::string> utf8_args;
	utf8_args.reserve(argc - 1);
	for (int i = 1; i < argc; ++i)
		utf8_args.push_back(Win::to_utf8(argv[i]));

	std::vector<std::string_view> args(utf8_args.begin(), utf8_args.end());
	return btop_main(args);
}
#else
auto main(int argc, const char* argv[]) -> int {
	return btop_main(std::views::counted(std::next(argv), argc - 1) | std::ranges::to<std::vector<std::string_view>>());
}
#endif
