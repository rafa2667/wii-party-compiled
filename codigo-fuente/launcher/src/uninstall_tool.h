#pragma once

#include <filesystem>

// Leaves the uninstaller beside the launcher (or in the install folder if that one cannot be written) and notes where things are for it.
void place_uninstaller(const std::filesystem::path& root);
