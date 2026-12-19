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

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {

// Enumerates entries in an NT Object Manager directory (for example, `\Device`
// or `\GLOBAL??`). SymbolicLink entries whose target resolves cleanly are
// returned as `<name> -> <target>`; all other entries (and symlinks whose
// target cannot be opened or queried) are returned as `<name>`.
bool ListNtObjectDirectory(std::wstring_view directory_path,
                           std::vector<std::wstring> *entries_out,
                           std::string *error_out);

}  // namespace dokan_driver_test
