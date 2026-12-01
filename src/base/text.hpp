#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace ode {

// Byte budget for tool output forwarded to the live terminal view. Producers cap
// themselves to this so a runaway command cannot flood the event queue with copied
// chunks; the UI applies the same budget as a backstop for tools that do not cap.
inline constexpr std::size_t live_output_limit = 30000;

// Truncates to a character boundary. Short text is returned unchanged; text that is only
// slightly over the limit loses its tail; long text keeps both ends and says how much was cut.
std::string clip(std::string text, std::size_t limit);

} // namespace ode
