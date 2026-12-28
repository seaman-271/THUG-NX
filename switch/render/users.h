// SPDX-License-Identifier: GPL-2.0-or-later
// Each user of the console has saves of their own.
#pragma once

#include <string>

namespace fepor_nx {
// Find out who plays, asking when the console has several users and does not say. Returns the folder of
// their saves. The first one to play keeps saves/ itself, with the saves that were there before.
std::string choose_user(const std::string& saves);
const std::string& user_name();  // ASCII, or empty
}  // namespace fepor_nx
