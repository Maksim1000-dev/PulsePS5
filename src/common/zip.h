#ifndef KYTY_COMMON_ZIP_H_
#define KYTY_COMMON_ZIP_H_

#include <filesystem>
#include <string>

namespace Common {

// Extracts a ZIP archive (stored or deflated entries, including ZIP64) into destination.
// Returns false and fills error on malformed, encrypted or unsupported archives.
bool ExtractZip(const std::filesystem::path& archive, const std::filesystem::path& destination,
                std::string* error = nullptr);

// Finds the directory that contains the game file tree (eboot.bin or sce_sys), looking a few
// levels below root. Returns root when no nested tree is found.
std::filesystem::path FindOverlayRoot(const std::filesystem::path& root);

} // namespace Common

#endif /* KYTY_COMMON_ZIP_H_ */
