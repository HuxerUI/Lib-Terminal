#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace huxerui::terminal::detail {

inline std::wstring QuoteWindowsArgument(std::wstring_view argument) {
  if (!argument.empty() && argument.find_first_of(L" \t\n\v\r\"") == std::wstring_view::npos) {
    return std::wstring(argument);
  }
  std::wstring result(1, L'"');
  std::size_t slashes = 0;
  for (wchar_t character : argument) {
    if (character == L'\\') {
      ++slashes;
      continue;
    }
    result.append(character == L'"' ? slashes * 2 + 1 : slashes, L'\\');
    result += character;
    slashes = 0;
  }
  result.append(slashes * 2, L'\\');
  result.push_back(L'"');
  return result;
}

inline std::wstring BuildWindowsCommandLine(
    std::wstring_view executable, std::span<const std::wstring> arguments) {
  std::wstring command = QuoteWindowsArgument(executable);
  for (const auto& argument : arguments) {
    command.push_back(L' ');
    command += QuoteWindowsArgument(argument);
  }
  return command;
}

} // namespace huxerui::terminal::detail
