// SPDX-License-Identifier: Apache-2.0

#include <windows.h>
#undef ERROR

#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <streambuf>
#include <utility>

#include "../btop_config.hpp"
#include "../btop_shared.hpp"
#include "../btop_tools.hpp"
#include "btop_windows.hpp"

namespace {
	HANDLE console_in = INVALID_HANDLE_VALUE;
	HANDLE console_out = INVALID_HANDLE_VALUE;
	bool owns_input{}, owns_output{};
	DWORD original_input_mode{};
	DWORD original_output_mode{};
	std::streambuf* original_output{};
	DWORD mouse_buttons{};
	wchar_t high_surrogate{};
	std::string repeat_key;
	WORD repeats{};

	HANDLE input_interrupt_event() {
		static const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		return event;
	}

	BOOL WINAPI handle_console_control(DWORD event) {
		if (event != CTRL_C_EVENT and event != CTRL_BREAK_EVENT) return FALSE;
		Global::should_quit = true;
		Win::interrupt_input();
		return TRUE;
	}

	HANDLE open_console(DWORD standard, const wchar_t* device, DWORD& mode, bool& owned) {
		const HANDLE handle = GetStdHandle(standard);
		owned = false;
		if (GetConsoleMode(handle, &mode)) return handle;
		const HANDLE attached = CreateFileW(device, GENERIC_READ | GENERIC_WRITE,
			FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (attached == INVALID_HANDLE_VALUE) return attached;
		if (not GetConsoleMode(attached, &mode)) {
			CloseHandle(attached);
			return INVALID_HANDLE_VALUE;
		}
		owned = true;
		return attached;
	}

	void close_console() {
		if (owns_input) CloseHandle(console_in);
		if (owns_output) CloseHandle(console_out);
		console_in = console_out = INVALID_HANDLE_VALUE;
		owns_input = owns_output = false;
	}

	bool get_screen_info(CONSOLE_SCREEN_BUFFER_INFO& info) {
		return GetConsoleScreenBufferInfo(console_out, &info) != 0;
	}

	class ConsoleOutput final : public std::streambuf {
		std::string pending;

		std::streamsize xsputn(const char* data, std::streamsize size) override {
			pending.append(data, static_cast<size_t>(size));
			return size;
		}

		int_type overflow(int_type ch) override {
			if (not traits_type::eq_int_type(ch, traits_type::eof()))
				pending.push_back(traits_type::to_char_type(ch));
			return traits_type::not_eof(ch);
		}

		int sync() override {
			if (pending.empty()) return 0;
			const int size = MultiByteToWideChar(CP_UTF8, 0, pending.data(), static_cast<int>(pending.size()), nullptr, 0);
			if (size == 0) return -1;
			std::wstring wide(size, L'\0');
			MultiByteToWideChar(CP_UTF8, 0, pending.data(), static_cast<int>(pending.size()), wide.data(), size);
			pending.clear();
			for (size_t offset = 0; offset < wide.size();) {
				DWORD written = 0;
				auto chunk = static_cast<DWORD>(std::min<size_t>(wide.size() - offset, 16384));
				if (offset + chunk < wide.size() and IS_HIGH_SURROGATE(wide[offset + chunk - 1])) --chunk;
				if (not WriteConsoleW(console_out, wide.data() + offset, chunk, &written, nullptr) or written == 0) return -1;
				offset += written;
			}
			return 0;
		}
	};

	ConsoleOutput console_output;

	std::string key_input(const KEY_EVENT_RECORD& key) {
		if (not key.bKeyDown) return {};
		switch (key.wVirtualKeyCode) {
			case VK_UP: return "\x1b[A";
			case VK_DOWN: return "\x1b[B";
			case VK_RIGHT: return "\x1b[C";
			case VK_LEFT: return "\x1b[D";
			case VK_HOME: return "\x1b[H";
			case VK_END: return "\x1b[F";
			case VK_INSERT: return "\x1b[2~";
			case VK_DELETE: return "\x1b[3~";
			case VK_PRIOR: return "\x1b[5~";
			case VK_NEXT: return "\x1b[6~";
			case VK_TAB: return key.dwControlKeyState & SHIFT_PRESSED ? "\x1b[Z" : "\t";
			case VK_RETURN: return "\n";
			default: break;
		}
		if (key.wVirtualKeyCode >= VK_F1 and key.wVirtualKeyCode <= VK_F12) {
			constexpr std::array keys{"\x1bOP", "\x1bOQ", "\x1bOR", "\x1bOS", "\x1b[15~", "\x1b[17~",
				"\x1b[18~", "\x1b[19~", "\x1b[20~", "\x1b[21~", "\x1b[23~", "\x1b[24~"};
			return keys[key.wVirtualKeyCode - VK_F1];
		}
		const auto ch = key.uChar.UnicodeChar;
		if (IS_HIGH_SURROGATE(ch)) {
			high_surrogate = ch;
			return {};
		}
		if (IS_LOW_SURROGATE(ch) and high_surrogate != 0) {
			const wchar_t pair[]{std::exchange(high_surrogate, 0), ch};
			return Win::to_utf8(std::wstring_view(pair, 2));
		}
		if (ch == 0) return {};
		high_surrogate = 0;
		if (ch == 3) {
			handle_console_control(CTRL_C_EVENT);
			return {};
		}
		return Win::to_utf8(std::wstring_view(&ch, 1));
	}

	std::string mouse_input(const MOUSE_EVENT_RECORD& mouse) {
		const bool was_left = (mouse_buttons & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
		const bool left = (mouse.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
		mouse_buttons = mouse.dwButtonState;
		if (Config::getB("disable_mouse")) return {};

		int action;
		if (mouse.dwEventFlags == MOUSE_WHEELED)
			action = static_cast<SHORT>(HIWORD(mouse.dwButtonState)) > 0 ? 64 : 65;
		else if (mouse.dwEventFlags == MOUSE_MOVED and left)
			action = 32;
		else if ((mouse.dwEventFlags == 0 or mouse.dwEventFlags == DOUBLE_CLICK) and left != was_left)
			action = 0;
		else
			return {};

		CONSOLE_SCREEN_BUFFER_INFO info{};
		if (not get_screen_info(info)) return {};
		const int x = mouse.dwMousePosition.X - info.srWindow.Left + 1;
		const int y = mouse.dwMousePosition.Y - info.srWindow.Top + 1;
		if (x <= 0 or y <= 0 or x > Term::width or y > Term::height) return {};
		return fmt::format("\x1b[<{};{};{}{}", action, x, y, action == 0 and not left ? 'm' : 'M');
	}
}

namespace Win {
	std::string to_utf8(std::wstring_view value) {
		if (value.empty()) return {};
		const auto length = static_cast<int>(value.size());
		const int bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), length, nullptr, 0, nullptr, nullptr);
		if (bytes == 0) return {};
		std::string result(bytes, '\0');
		WideCharToMultiByte(CP_UTF8, 0, value.data(), length, result.data(), bytes, nullptr, nullptr);
		return result;
	}

	std::filesystem::path get_executable_dir() {
		std::wstring path(256, L'\0');
		while (const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()))) {
			if (size < path.size()) {
				path.resize(size);
				return std::filesystem::path(path).parent_path();
			}
			path.resize(path.size() * 2);
		}
		return {};
	}

	std::filesystem::path get_local_appdata() {
		const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
		if (size == 0) return {};
		std::wstring value(size, L'\0');
		const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), size);
		if (length == 0 or length >= size) return {};
		value.resize(length);
		return value;
	}

	bool poll_input(std::string& input, uint64_t timeout) {
		input.clear();
		if (repeats != 0) {
			--repeats;
			input = repeat_key;
			return true;
		}

		const HANDLE handles[]{input_interrupt_event(), console_in};
		const auto start = GetTickCount64();
		const bool infinite = timeout == std::numeric_limits<uint64_t>::max();
		for (;;) {
			const auto elapsed = GetTickCount64() - start;
			const auto remaining = timeout > elapsed ? timeout - elapsed : 0;
			const auto wait = infinite ? INFINITE : static_cast<DWORD>(std::min<uint64_t>(remaining, INFINITE - 1));
			if (WaitForMultipleObjects(2, handles, FALSE, wait) != WAIT_OBJECT_0 + 1) return false;

			INPUT_RECORD record{};
			DWORD received = 0;
			if (not ReadConsoleInputW(console_in, &record, 1, &received) or received == 0) return false;
			switch (record.EventType) {
				case WINDOW_BUFFER_SIZE_EVENT:
					if (Term::refresh(true)) {
						Global::resized = true;
						return false;
					}
					break;
				case KEY_EVENT:
					input = key_input(record.Event.KeyEvent);
					if (not input.empty() and record.Event.KeyEvent.wRepeatCount > 1) {
						repeat_key = input;
						repeats = record.Event.KeyEvent.wRepeatCount - 1;
					}
					break;
				case MOUSE_EVENT:
					input = mouse_input(record.Event.MouseEvent);
					break;
			}
			if (not input.empty()) return true;
			if (not infinite and timeout != 0 and GetTickCount64() - start >= timeout) return false;
		}
	}

	void interrupt_input() {
		SetEvent(input_interrupt_event());
	}
}

bool Term::refresh(bool only_check) {
	CONSOLE_SCREEN_BUFFER_INFO info{};
	if (not get_screen_info(info)) return false;
	const int cols = info.srWindow.Right - info.srWindow.Left + 1;
	const int rows = info.srWindow.Bottom - info.srWindow.Top + 1;
	if (width == cols and height == rows) return false;
	if (not only_check) {
		width = cols;
		height = rows;
	}
	return true;
}

bool Term::init() {
	if (initialized) return true;

	console_in = open_console(STD_INPUT_HANDLE, L"CONIN$", original_input_mode, owns_input);
	console_out = open_console(STD_OUTPUT_HANDLE, L"CONOUT$", original_output_mode, owns_output);
	if (console_in == INVALID_HANDLE_VALUE or console_out == INVALID_HANDLE_VALUE or input_interrupt_event() == nullptr) {
		close_console();
		return false;
	}

	const DWORD out_mode = original_output_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN;
	const DWORD in_mode = ENABLE_PROCESSED_INPUT | ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT | ENABLE_EXTENDED_FLAGS;
	if (not SetConsoleMode(console_out, out_mode)) {
		close_console();
		return false;
	}
	if (not SetConsoleMode(console_in, in_mode)) {
		SetConsoleMode(console_out, original_output_mode);
		close_console();
		return false;
	}
	if (not SetConsoleCtrlHandler(handle_console_control, TRUE)) {
		SetConsoleMode(console_in, original_input_mode);
		SetConsoleMode(console_out, original_output_mode);
		close_console();
		return false;
	}

	std::cout.flush();
	original_output = std::cout.rdbuf(&console_output);
	current_tty = "Windows console";
	initialized = true;
	refresh();
	std::cout << alt_screen << hide_cursor << (Config::getB("disable_mouse") ? mouse_off : mouse_on) << std::flush;
	Global::resized = false;
	return true;
}

void Term::restore() {
	if (not initialized) return;
	std::cout << mouse_off << clear << Fx::reset_base << normal_screen << show_cursor << std::flush;
	std::cout.rdbuf(original_output);
	SetConsoleMode(console_in, original_input_mode);
	SetConsoleMode(console_out, original_output_mode);
	SetConsoleCtrlHandler(handle_console_control, FALSE);
	close_console();
	initialized = false;
}
