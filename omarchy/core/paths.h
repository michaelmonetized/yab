// CEF-free POSIX path and directory helpers shared by Qi core and qi-tests.
#pragma once

#include <cstddef>
#include <string>

namespace qi {

std::string HomeDir();
std::string XdgDir(const char* var, const char* fallback);
std::string DataDir();   // ~/.local/share/qi
std::string StateDir();  // ~/.local/state/qi
std::string ExeDir();    // Directory containing the qi binary + ui/

bool Exists(const std::string& path);
bool IsDirectory(const std::string& path);
bool MakeDirs(const std::string& path);

// Reads a regular non-symlink file inside a non-symlink immediate parent directory.
// Returns true with *existed=false when the file or parent directory does not exist.
// Fails closed (returns false) on symlinked parent/target, non-regular file (FIFO/socket/dir),
// file exceeding max_bytes, or I/O error.
bool ReadRegularFileNoFollow(const std::string& path,
                             std::string* out,
                             bool* existed = nullptr,
                             size_t max_bytes = 16 * 1024 * 1024);

// Atomically writes a private (0600) regular file via a same-directory
// O_CREAT|O_EXCL|O_NOFOLLOW temp file + fsync + renameat, refusing symlinked targets
// and symlinked immediate parent directories (ancestor symlinks above parent are permitted).
bool WriteFileAtomicPrivate(const std::string& path, const std::string& body);

bool DirCreationBlocked(const std::string& path);
void BlockDirCreation(const std::string& path);
void ResetBlockedDirsForTest();

}  // namespace qi
