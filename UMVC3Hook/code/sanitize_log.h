#pragma once
#include <cstddef>
#include <cstdio>

// Read an existing log and write it out whole, with names, IDs, folders and
// addresses replaced.
// The caller owns both streams; never pass the source as the destination.
bool SanitizeLog_Text(std::FILE* source, std::FILE* destination);
// Viewer thread: replace the absolute source path with the export path on success.
bool SanitizeLog_Export(char* path, size_t capacity);
