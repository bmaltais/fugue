// The model file a handle with no sha256 names by its exact relative name (#814; one source for Fugue's tests and the helper).
//
// Fugue may run a job on a file the host lists but has not hashed yet, by name and size (spec 8.7, "Files by name"), and asks the host to hash
// that listed file in the background. The job must then read that very file: the usual search (each root's type folders, then a path that
// ends in the name, then the file name anywhere) could find another of the same name and size in an earlier root, and the hash would
// "verify" a file the job never read. So a name that is a listed file's relative name is taken as that file first, in the listing's order
// (the roots in order: of two roots holding one relative name the first wins, as the listing says).
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace fugue_helper {

// The first of `files` (each with `rel`, its name relative to its root, and `size`) whose `rel` is `name` and, when given, whose size is
// `size`, that `usable` accepts (inside a root, a regular file); null when none is.
template <class Files, class Usable>
const typename Files::value_type *exactListed(const Files &files, const std::string &name, std::optional<std::uintmax_t> size, Usable usable) {
    for (const auto &file : files)
        if (file.rel == name && (!size || file.size == *size) && usable(file))
            return &file;
    return nullptr;
}

} // namespace fugue_helper
