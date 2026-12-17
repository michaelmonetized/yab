// CEF-free POSIX path and directory helpers shared by Qi core and qi-tests.
#pragma once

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

bool DirCreationBlocked(const std::string& path);
void BlockDirCreation(const std::string& path);
void ResetBlockedDirsForTest();

}  // namespace qi
