/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

// Minimal no-op spdlog stub used solely when compiling samples/dokan_memfs
// into dokan_driver_test without checking out the spdlog git submodule.

#pragma once

namespace spdlog {
namespace level {
enum level_enum { err };
}  // namespace level

inline void set_level(level::level_enum) noexcept {}

template <typename... Args>
inline void info(const Args &...) noexcept {}

template <typename... Args>
inline void warn(const Args &...) noexcept {}

template <typename... Args>
inline void error(const Args &...) noexcept {}

}  // namespace spdlog
