// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#ifndef STATEINDEX_PERSIST_FILE_HPP
#define STATEINDEX_PERSIST_FILE_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace stateindex {

[[nodiscard]] std::vector<std::uint8_t> read_whole_file(const std::string& path);

// Writes and flushes a temporary file of its own and puts it in the place of
// `path` in one step. On failure `path` is as it was and nothing is left over.
void write_file_atomically(const std::string& path, const std::vector<std::uint8_t>& data);

}  // namespace stateindex

#endif  // STATEINDEX_PERSIST_FILE_HPP
