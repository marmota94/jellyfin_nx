// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace diagnostics {

void start(const char* directory) noexcept;

// Use fixed event names and numeric codes only. Server and account data stay out of the log.
void log(const char* component, const char* event) noexcept;
void log(const char* component, const char* event, long code) noexcept;

} // namespace diagnostics
