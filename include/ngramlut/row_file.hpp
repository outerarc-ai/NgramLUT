#pragma once

#include "ngramlut/table.hpp"

#include <string>

namespace ngramlut {

// Maps a raw row-major file containing exactly row_count * row_bytes bytes.
// The file has no header. The caller supplies version and global row_offset.
std::shared_ptr<Table> open_row_file(const std::string& path, TableManifest manifest);

}  // namespace ngramlut
