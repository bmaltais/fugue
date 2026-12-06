// image.segment's one piece of state the server sets: where a bundle is unpacked.
#pragma once

#include <filesystem>

namespace fugue_ops {

// Where bundles (a SAM 2.1 .zip) are unpacked: set from --cache; else the user's cache folder.
std::filesystem::path &samUnpackRoot();

} // namespace fugue_ops
