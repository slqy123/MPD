// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#pragma once

#include <string_view>

template<typename T> class AllocatedArray;

/** If supplied, set *invalid_utf8 when replacing malformed UTF-8.
 * Cleaning ASCII control characters leaves the flag unchanged. */
AllocatedArray<char>
FixStringUTF8(std::string_view p, bool *invalid_utf8 = nullptr) noexcept;
