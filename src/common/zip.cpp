#include "common/zip.h"

#include "common/file.h"
#include "common/stringUtils.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <system_error>
#include <vector>

namespace Common {

namespace {

constexpr uint32_t kEocdSignature      = 0x06054b50u;
constexpr uint32_t kZip64Locator       = 0x07064b50u;
constexpr uint32_t kZip64Eocd          = 0x06064b50u;
constexpr uint32_t kCentralSignature   = 0x02014b50u;
constexpr uint32_t kLocalSignature     = 0x04034b50u;
constexpr uint32_t kMaxCentralSize     = 256u * 1024u * 1024u;
constexpr uint32_t kCopyChunk          = 1u * 1024u * 1024u;

uint16_t LoadLe16(const uint8_t* p) {
	return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8u);
}

uint32_t LoadLe32(const uint8_t* p) {
	return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
	       (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
}

uint64_t LoadLe64(const uint8_t* p) {
	return static_cast<uint64_t>(LoadLe32(p)) | (static_cast<uint64_t>(LoadLe32(p + 4)) << 32u);
}

bool Fail(std::string* error, std::string message) {
	if (error != nullptr) {
		*error = std::move(message);
	}
	return false;
}

bool ReadAt(File& file, uint64_t offset, void* data, uint32_t size) {
	if (offset > file.Size() || size > file.Size() - offset || !file.Seek(offset)) {
		return false;
	}
	uint32_t got = 0;
	file.Read(data, size, &got);
	return got == size;
}

bool SafeRelativePath(std::string_view name, std::filesystem::path* result) {
	if (name.empty() || name.front() == '/' || name.front() == '\\' ||
	    name.find('\0') != std::string_view::npos) {
		return false;
	}
	if (name.size() >= 2 && name[1] == ':') {
		return false;
	}

	std::string normalized(name);
	std::replace(normalized.begin(), normalized.end(), '\\', '/');
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (normalized.find(':') != std::string::npos) {
		return false;
	}
#endif
	auto path = PathFromUtf8(normalized);
	if (path.is_absolute()) {
		return false;
	}
	for (const auto& component: path) {
		if (component == "..") {
			return false;
		}
	}
	*result = std::move(path);
	return true;
}

bool ExtractEntry(File& archive, uint64_t archive_size, uint64_t data_offset, uint64_t compressed_size,
                  uint64_t uncompressed_size, uint32_t expected_crc, uint16_t method,
                  const std::filesystem::path& destination, std::string* error) {
	if (compressed_size > archive_size || data_offset > archive_size - compressed_size) {
		return Fail(error, "zip entry data is outside the archive");
	}

	File out;
	if (!File::CreateDirectories(destination.parent_path()) || !out.Create(destination)) {
		return Fail(error, "cannot create zip entry: " + PathToString(destination));
	}

	uLong actual_crc = crc32(0L, Z_NULL, 0);
	bool  ok         = true;

	if (method == 0) {
		std::array<uint8_t, kCopyChunk> buffer {};
		uint64_t                        done = 0;
		while (done < compressed_size) {
			const auto step =
			    static_cast<uint32_t>(std::min<uint64_t>(buffer.size(), compressed_size - done));
			if (!ReadAt(archive, data_offset + done, buffer.data(), step)) {
				ok = false;
				break;
			}
			uint32_t written = 0;
			out.Write(buffer.data(), step, &written);
			if (written != step) {
				ok = false;
				break;
			}
			actual_crc = crc32(actual_crc, buffer.data(), step);
			done += step;
		}
		if (ok && done != uncompressed_size) {
			ok = false;
		}
	} else if (method == 8) {
		z_stream stream {};
		if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
			out.Close();
			return Fail(error, "cannot initialize the zip decompressor");
		}

		std::array<uint8_t, kCopyChunk> in {};
		std::array<uint8_t, kCopyChunk> buffer {};
		uint64_t                        consumed = 0;
		uint64_t                        produced = 0;
		int                             status   = Z_OK;

		while (status != Z_STREAM_END) {
			if (stream.avail_in == 0 && consumed < compressed_size) {
				const auto step =
				    static_cast<uint32_t>(std::min<uint64_t>(in.size(), compressed_size - consumed));
				if (!ReadAt(archive, data_offset + consumed, in.data(), step)) {
					ok = false;
					break;
				}
				stream.next_in  = in.data();
				stream.avail_in = step;
				consumed += step;
			}

			stream.next_out  = buffer.data();
			stream.avail_out = static_cast<uInt>(buffer.size());
			status           = inflate(&stream, Z_NO_FLUSH);
			if (status != Z_OK && status != Z_STREAM_END) {
				ok = false;
				break;
			}

			const auto have = buffer.size() - stream.avail_out;
			if (have != 0) {
				uint32_t written = 0;
				out.Write(buffer.data(), static_cast<uint32_t>(have), &written);
				if (written != have) {
					ok = false;
					break;
				}
				actual_crc = crc32(actual_crc, buffer.data(), static_cast<uInt>(have));
				produced += have;
			}

			if (status != Z_STREAM_END && stream.avail_in == 0 && consumed >= compressed_size) {
				ok = false;
				break;
			}
		}

		inflateEnd(&stream);
		if (ok && produced != uncompressed_size) {
			ok = false;
		}
	} else {
		out.Close();
		return Fail(error, "zip entry uses an unsupported compression method");
	}

	out.Close();
	if (ok && static_cast<uint32_t>(actual_crc) != expected_crc) {
		ok = false;
	}
	if (!ok) {
		std::error_code remove_error;
		std::filesystem::remove(destination, remove_error);
		return Fail(error, "cannot extract zip entry: " + PathToString(destination));
	}
	return true;
}

} // namespace

bool ExtractZip(const std::filesystem::path& archive_path,
                const std::filesystem::path& destination, std::string* error) {
	if (error != nullptr) {
		error->clear();
	}

	File archive(archive_path, File::Mode::Read);
	if (archive.IsInvalid()) {
		return Fail(error, "cannot open the zip archive");
	}
	const auto archive_size = archive.Size();
	if (archive_size < 22) {
		return Fail(error, "the zip archive is empty");
	}

	const auto tail_size = static_cast<uint32_t>(
	    std::min<uint64_t>(archive_size, static_cast<uint64_t>(22 + 0xffff)));
	std::vector<uint8_t> tail(tail_size);
	if (!ReadAt(archive, archive_size - tail_size, tail.data(), tail_size)) {
		return Fail(error, "cannot read the zip end record");
	}

	int64_t eocd = -1;
	for (int64_t i = static_cast<int64_t>(tail_size) - 22; i >= 0; --i) {
		if (LoadLe32(tail.data() + i) == kEocdSignature &&
		    i + 22 <= static_cast<int64_t>(tail_size)) {
			eocd = i;
			break;
		}
	}
	if (eocd < 0) {
		return Fail(error, "the zip end record is missing");
	}

	const auto* end          = tail.data() + eocd;
	const auto  eocd_abs     = archive_size - tail_size + static_cast<uint64_t>(eocd);
	uint32_t    disk         = LoadLe16(end + 4);
	uint32_t    cd_disk      = LoadLe16(end + 6);
	uint64_t    entries      = LoadLe16(end + 10);
	uint64_t    cd_size      = LoadLe32(end + 12);
	uint64_t    cd_offset    = LoadLe32(end + 16);
	uint64_t    entries_disk = LoadLe16(end + 8);

	if (entries == 0xffff || cd_size == 0xffffffffu || cd_offset == 0xffffffffu ||
	    disk == 0xffff || cd_disk == 0xffff || entries_disk == 0xffff) {
		if (eocd_abs < 20) {
			return Fail(error, "the zip64 end record is missing");
		}
		std::array<uint8_t, 20> locator {};
		if (!ReadAt(archive, eocd_abs - 20, locator.data(), locator.size()) ||
		    LoadLe32(locator.data()) != kZip64Locator) {
			return Fail(error, "the zip64 end record is missing");
		}
		const auto zip64_offset = LoadLe64(locator.data() + 8);
		std::array<uint8_t, 56> zip64 {};
		if (!ReadAt(archive, zip64_offset, zip64.data(), zip64.size()) ||
		    LoadLe32(zip64.data()) != kZip64Eocd) {
			return Fail(error, "the zip64 end record is invalid");
		}
		disk         = LoadLe32(zip64.data() + 16);
		cd_disk      = LoadLe32(zip64.data() + 20);
		entries      = LoadLe64(zip64.data() + 32);
		entries_disk = entries;
		cd_size      = LoadLe64(zip64.data() + 40);
		cd_offset    = LoadLe64(zip64.data() + 48);
	}

	if (disk != 0 || cd_disk != 0 || entries_disk != entries) {
		return Fail(error, "multi-volume zip archives are not supported");
	}
	if (entries == 0 || cd_size == 0) {
		return File::CreateDirectories(destination);
	}
	if (cd_size > kMaxCentralSize || entries > kMaxCentralSize / 46 ||
	    cd_offset > archive_size || cd_size > archive_size - cd_offset) {
		return Fail(error, "the zip central directory is invalid");
	}

	std::vector<uint8_t> central(static_cast<size_t>(cd_size));
	if (!ReadAt(archive, cd_offset, central.data(), static_cast<uint32_t>(central.size()))) {
		return Fail(error, "cannot read the zip central directory");
	}

	if (!File::CreateDirectories(destination)) {
		return Fail(error, "cannot create the overlay folder");
	}

	size_t position = 0;
	for (uint64_t index = 0; index < entries; ++index) {
		if (position + 46 > central.size() || LoadLe32(central.data() + position) != kCentralSignature) {
			return Fail(error, "the zip central directory is truncated");
		}
		const auto* record          = central.data() + position;
		const auto  flags           = LoadLe16(record + 8);
		const auto  method          = LoadLe16(record + 10);
		const auto  expected_crc    = LoadLe32(record + 16);
		uint64_t    compressed_size = LoadLe32(record + 20);
		uint64_t    uncompressed_size = LoadLe32(record + 24);
		const auto  name_length     = LoadLe16(record + 28);
		const auto  extra_length    = LoadLe16(record + 30);
		const auto  comment_length  = LoadLe16(record + 32);
		uint64_t    local_offset    = LoadLe32(record + 42);
		const auto  record_length =
		    static_cast<size_t>(46) + name_length + extra_length + comment_length;
		if (position + record_length > central.size()) {
			return Fail(error, "the zip central directory entry is truncated");
		}
		if ((flags & 0x41u) != 0) {
			return Fail(error, "encrypted zip entries are not supported");
		}

		const auto* extra = record + 46 + name_length;
		size_t      extra_position = 0;
		while (extra_position + 4 <= extra_length) {
			const auto tag    = LoadLe16(extra + extra_position);
			const auto length = LoadLe16(extra + extra_position + 2);
			if (extra_position + 4 + length > extra_length) {
				break;
			}
			if (tag == 0x0001) {
				const auto* values = extra + extra_position + 4;
				size_t      value_position = 0;
				if (uncompressed_size == 0xffffffffu && value_position + 8 <= length) {
					uncompressed_size = LoadLe64(values + value_position);
					value_position += 8;
				}
				if (compressed_size == 0xffffffffu && value_position + 8 <= length) {
					compressed_size = LoadLe64(values + value_position);
					value_position += 8;
				}
				if (local_offset == 0xffffffffu && value_position + 8 <= length) {
					local_offset = LoadLe64(values + value_position);
				}
			}
			extra_position += 4 + length;
		}

		const std::string_view name(reinterpret_cast<const char*>(record + 46), name_length);
		if (name.empty() || name.back() == '/' || name.back() == '\\') {
			position += record_length;
			continue;
		}

		std::filesystem::path relative;
		if (!SafeRelativePath(name, &relative)) {
			return Fail(error, "the zip entry has an unsafe path");
		}

		std::array<uint8_t, 30> local {};
		if (local_offset > archive_size || !ReadAt(archive, local_offset, local.data(), local.size()) ||
		    LoadLe32(local.data()) != kLocalSignature) {
			return Fail(error, "the zip local header is invalid");
		}
		const auto local_name_length  = LoadLe16(local.data() + 26);
		const auto local_extra_length = LoadLe16(local.data() + 28);
		const uint64_t data_offset =
		    local_offset + 30 + local_name_length + local_extra_length;
		if (!ExtractEntry(archive, archive_size, data_offset, compressed_size, uncompressed_size,
		                  expected_crc, method, destination / relative, error)) {
			return false;
		}
		position += record_length;
	}

	return true;
}

std::filesystem::path FindOverlayRoot(const std::filesystem::path& root) {
	std::error_code ec;
	const auto      has_game = [](const std::filesystem::path& path) {
		std::error_code error;
		return std::filesystem::is_regular_file(path / "eboot.bin", error) ||
		       std::filesystem::is_directory(path / "sce_sys", error);
	};

	if (has_game(root)) {
		return root;
	}

	std::vector<std::filesystem::path> current {root};
	for (int depth = 0; depth < 3; ++depth) {
		std::vector<std::filesystem::path> next;
		for (const auto& parent: current) {
			std::vector<std::filesystem::path> children;
			std::filesystem::directory_iterator it(
			    parent, std::filesystem::directory_options::skip_permission_denied, ec);
			const std::filesystem::directory_iterator end;
			for (; !ec && it != end; it.increment(ec)) {
				std::error_code child_error;
				if (it->is_directory(child_error) && !it->is_symlink(child_error) && !child_error) {
					children.push_back(it->path());
				}
			}
			std::sort(children.begin(), children.end());
			for (const auto& child: children) {
				if (has_game(child)) {
					return child;
				}
				next.push_back(child);
			}
		}
		current = std::move(next);
		if (current.empty()) {
			break;
		}
	}
	return root;
}

} // namespace Common
