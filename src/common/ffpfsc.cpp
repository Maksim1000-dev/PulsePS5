#include "common/archiveReader.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Common {
namespace {

constexpr uint64_t kPfsMagic              = 20130315;
constexpr uint32_t kFihMagic              = 0x4849467Fu;
constexpr uint64_t kMaxPfsInodes          = 262144;
constexpr uint64_t kMaxPfscBlocks         = 8ull * 1024 * 1024;
constexpr uint64_t kMaxExfatFatBytes      = 256ull * 1024 * 1024;
constexpr uint64_t kMaxExfatDirectory     = 64ull * 1024 * 1024;
constexpr uint64_t kMaxExfatEntries       = 1ull * 1024 * 1024;
constexpr uint64_t kMaxExfatDepth         = 128;
constexpr uint32_t kPfscBlockSize         = 0x10000;
constexpr uint32_t kPfscOffsetTable       = 0x400;
constexpr uint32_t kPfscInitialData       = 0x10000;
constexpr uint32_t kExfatFatEndMinimum    = 0xFFFFFFF8;
constexpr uint8_t  kExfatFile             = 0x85;
constexpr uint8_t  kExfatStream           = 0xC0;
constexpr uint8_t  kExfatFileName         = 0xC1;
constexpr uint16_t kExfatDirectoryAttrib  = 0x10;
constexpr uint8_t  kExfatNoFatChain       = 0x02;
constexpr uint64_t kMaxPayloadScan        = 0x100000;
constexpr uint64_t kMaxPfsTailScan        = 4ull * 1024 * 1024;
constexpr uint32_t kUnsignedInodeSize     = 0xA8;
constexpr uint32_t kSigned32InodeSize     = 0x2C8;
constexpr uint32_t kSigned64InodeSize     = 0x310;
constexpr uint32_t kSigned32Header        = 0x84;
constexpr uint32_t kSigned32Extra         = 0x24;
constexpr uint32_t kSigned32Pointer       = 0x24;
constexpr uint32_t kSigned64Header        = 0x88;
constexpr uint32_t kSigned64Extra         = 0x28;
constexpr uint32_t kSigned64Pointer       = 0x28;

uint16_t Load16(const uint8_t* data) {
	return static_cast<uint16_t>(data[0] | (static_cast<uint16_t>(data[1]) << 8u));
}

uint32_t Load32(const uint8_t* data) {
	return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8u) |
	       (static_cast<uint32_t>(data[2]) << 16u) | (static_cast<uint32_t>(data[3]) << 24u);
}

uint64_t Load64(const uint8_t* data) {
	return static_cast<uint64_t>(Load32(data)) |
	       (static_cast<uint64_t>(Load32(data + 4)) << 32u);
}

bool IsRangeValid(uint64_t offset, uint64_t size, uint64_t limit) {
	return offset <= limit && size <= limit - offset;
}

std::string FoldAscii(std::string_view value) {
	std::string folded(value);
	for (auto& ch: folded) {
		if (ch >= 'A' && ch <= 'Z') {
			ch = static_cast<char>(ch + ('a' - 'A'));
		}
	}
	return folded;
}

bool Utf16ToUtf8(const std::vector<uint16_t>& input, std::string& output) {
	output.clear();
	for (size_t i = 0; i < input.size(); ++i) {
		uint32_t codepoint = input[i];
		if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
			if (i + 1 >= input.size() || input[i + 1] < 0xDC00 || input[i + 1] > 0xDFFF) {
				return false;
			}
			codepoint = 0x10000 + ((codepoint - 0xD800) << 10u) + (input[++i] - 0xDC00);
		} else if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
			return false;
		}

		if (codepoint <= 0x7F) {
			output.push_back(static_cast<char>(codepoint));
		} else if (codepoint <= 0x7FF) {
			output.push_back(static_cast<char>(0xC0 | (codepoint >> 6u)));
			output.push_back(static_cast<char>(0x80 | (codepoint & 0x3Fu)));
		} else if (codepoint <= 0xFFFF) {
			output.push_back(static_cast<char>(0xE0 | (codepoint >> 12u)));
			output.push_back(static_cast<char>(0x80 | ((codepoint >> 6u) & 0x3Fu)));
			output.push_back(static_cast<char>(0x80 | (codepoint & 0x3Fu)));
		} else {
			output.push_back(static_cast<char>(0xF0 | (codepoint >> 18u)));
			output.push_back(static_cast<char>(0x80 | ((codepoint >> 12u) & 0x3Fu)));
			output.push_back(static_cast<char>(0x80 | ((codepoint >> 6u) & 0x3Fu)));
			output.push_back(static_cast<char>(0x80 | (codepoint & 0x3Fu)));
		}
	}
	return true;
}

struct InodeFormat {
	uint32_t stride         = 0;
	uint32_t header         = 0;
	uint32_t extra          = 0;
	uint32_t pointer_size   = 0;
	bool     signed_inode   = false;
	bool     wide_block     = false;
};

constexpr InodeFormat kUnsignedFormat {
    kUnsignedInodeSize, 0x64, 0, 4, false, false};
constexpr InodeFormat kSigned32Format {
    kSigned32InodeSize, kSigned32Header, kSigned32Extra, kSigned32Pointer, true, false};
constexpr InodeFormat kSigned64Format {
    kSigned64InodeSize, kSigned64Header, kSigned64Extra, kSigned64Pointer, true, true};

struct PfsInode {
	uint16_t mode         = 0;
	uint32_t flags        = 0;
	uint64_t size         = 0;
	uint64_t logical_size = 0;
	uint32_t block_count  = 0;
	int64_t  first_block  = -1;
};

struct PfsDirent {
	uint32_t    inode = 0;
	uint32_t    type  = 0;
	std::string name;
};

struct PfsLayout {
	uint32_t                block_size      = 0;
	uint64_t                block_count     = 0;
	uint64_t                inode_count     = 0;
	uint64_t                inode_blocks    = 0;
	uint64_t                superblock      = 0;
	const InodeFormat*      format          = nullptr;
	std::vector<PfsInode>   inodes;
	uint32_t                root_inode      = 0;
	std::vector<PfsDirent>  root_entries;
};

using ReadFunction = std::function<bool(uint64_t, size_t, void*)>;

class PfsArchiveReader final: public ArchiveReader {
public:
	static std::shared_ptr<ArchiveReader> Open(const std::filesystem::path& path,
	                                           std::string* error) {
		auto reader = std::shared_ptr<PfsArchiveReader>(new PfsArchiveReader(path));
		if (!reader->Initialize()) {
			if (error != nullptr) {
				*error = reader->m_error;
			}
			return nullptr;
		}
		return reader;
	}

	std::optional<Entry> Find(std::string_view member) override {
		const auto key = NormalizeMember(member);
		const auto it  = m_paths.find(key);
		if (it == m_paths.end()) {
			return {};
		}
		const auto& node = m_nodes[it->second];
		return Entry {it->second, node.size, node.is_file};
	}

	std::vector<File::DirEntry> List(std::string_view member) override {
		const auto entry = Find(member);
		if (!entry || entry->is_file) {
			return {};
		}

		std::vector<File::DirEntry> result;
		const auto& node = m_nodes[entry->id];
		result.reserve(node.children.size());
		for (const auto child: node.children) {
			result.push_back({m_nodes[child].name, m_nodes[child].is_file});
		}
		return result;
	}

	uint64_t Read(uint64_t id, uint64_t offset, uint32_t size, void* data) override {
		if (data == nullptr || id >= m_nodes.size() || !m_nodes[id].is_file) {
			return 0;
		}
		const auto& node = m_nodes[id];
		if (offset >= node.size) {
			return 0;
		}

		const auto requested = static_cast<size_t>(std::min<uint64_t>(size, node.size - offset));
		size_t     done      = 0;
		std::lock_guard lock(m_mutex);
		if (node.from_pfs) {
			return ReadLogical(node.image_offset + offset, requested, data) ? requested : 0;
		}
		while (done < requested) {
			const uint64_t file_offset = offset + done;
			const uint64_t cluster_idx = file_offset / m_cluster_size;
			const uint64_t in_cluster  = file_offset % m_cluster_size;
			if (cluster_idx >= node.clusters.size()) {
				break;
			}

			const auto step = static_cast<size_t>(
			    std::min<uint64_t>(requested - done, m_cluster_size - in_cluster));
			const auto image_offset =
			    m_heap_offset + static_cast<uint64_t>(node.clusters[cluster_idx] - 2) *
			                        m_cluster_size +
			    in_cluster;
			if (!ReadLogical(image_offset, step, static_cast<uint8_t*>(data) + done)) {
				break;
			}
			done += step;
		}
		return done;
	}

private:
	struct Node {
		std::string           name;
		std::string           path;
		uint64_t              size         = 0;
		uint64_t              image_offset = 0;
		bool                  is_file      = false;
		bool                  from_pfs     = false;
		std::vector<uint64_t> children;
		std::vector<uint32_t> clusters;
	};

	struct PfscCacheBlock {
		uint64_t                            index = std::numeric_limits<uint64_t>::max();
		uint64_t                            age   = 0;
		std::array<uint8_t, kPfscBlockSize> data {};
	};

	explicit PfsArchiveReader(const std::filesystem::path& path)
	    : m_file(path, File::Mode::Read) {
		const auto extension = FoldAscii(path.extension().string());
		m_allow_signed       = extension == ".pkg" || extension == ".fpkg";
	}

	bool Fail(std::string message) {
		m_error = std::move(message);
		return false;
	}

	bool ReadHost(uint64_t offset, size_t size, void* data) {
		if (size > std::numeric_limits<uint32_t>::max() ||
		    !IsRangeValid(offset, size, m_file.Size()) || !m_file.Seek(offset)) {
			return false;
		}
		uint32_t bytes_read = 0;
		m_file.Read(data, static_cast<uint32_t>(size), &bytes_read);
		return bytes_read == size;
	}

	bool ReadLogical(uint64_t offset, size_t size, void* output) {
		if (!IsRangeValid(offset, size, m_image_size)) {
			return false;
		}
		if (!m_pfsc) {
			return ReadHost(m_payload_offset + offset, size, output);
		}
		auto*  out  = static_cast<uint8_t*>(output);
		size_t done = 0;
		while (done < size) {
			const auto block_index  = (offset + done) / kPfscBlockSize;
			const auto block_offset = (offset + done) % kPfscBlockSize;
			const auto step         = static_cast<size_t>(
			    std::min<uint64_t>(size - done, kPfscBlockSize - block_offset));
			const auto* block = GetPfscBlock(block_index);
			if (block == nullptr) {
				return false;
			}
			std::memcpy(out + done, block + block_offset, step);
			done += step;
		}
		return true;
	}

	const uint8_t* GetPfscBlock(uint64_t index) {
		for (auto& cache: m_cache) {
			if (cache.index == index) {
				cache.age = ++m_cache_age;
				return cache.data.data();
			}
		}
		if (index >= m_block_offsets.size() - 1) {
			return nullptr;
		}

		auto* slot = &m_cache.front();
		for (auto& cache: m_cache) {
			if (cache.index == std::numeric_limits<uint64_t>::max() || cache.age < slot->age) {
				slot = &cache;
			}
		}

		const auto start = m_block_offsets[index];
		const auto end   = m_block_offsets[index + 1];
		if (end < start || end - start == 0 || end - start > kPfscBlockSize) {
			return nullptr;
		}
		const auto stored_size = static_cast<size_t>(end - start);
		if (!ReadHost(m_payload_offset + start, stored_size, m_compressed.data())) {
			return nullptr;
		}
		if (stored_size == kPfscBlockSize) {
			std::memcpy(slot->data.data(), m_compressed.data(), kPfscBlockSize);
		} else {
			z_stream stream {};
			stream.next_in   = m_compressed.data();
			stream.avail_in  = static_cast<uInt>(stored_size);
			stream.next_out  = slot->data.data();
			stream.avail_out = kPfscBlockSize;
			if (inflateInit(&stream) != Z_OK) {
				return nullptr;
			}
			const int inflate_result = inflate(&stream, Z_FINISH);
			const bool valid = inflate_result == Z_STREAM_END &&
			                   stream.total_out == kPfscBlockSize && stream.avail_in == 0;
			inflateEnd(&stream);
			if (!valid) {
				return nullptr;
			}
		}
		slot->index = index;
		slot->age   = ++m_cache_age;
		return slot->data.data();
	}

	bool Initialize() {
		if (m_file.IsInvalid()) {
			return Fail("cannot open the archive file");
		}
		std::array<uint8_t, 4> magic {};
		if (m_file.Size() < magic.size() || !ReadHost(0, magic.size(), magic.data())) {
			return Fail("archive file is too small");
		}
		if (Load32(magic.data()) == kFihMagic) {
			return ReadPackage();
		}
		if (Load32(magic.data()) == 0x43534650u) {
			m_payload_offset = 0;
			m_payload_size   = m_file.Size();
			m_image_size     = m_payload_size;
			if (!ReadPfsc()) {
				return false;
			}
			return ReadImage();
		}
		return ReadFFPFSC();
	}

	bool ParseInodes(const ReadFunction& read, uint64_t inode_table, uint64_t image_limit,
	                 const InodeFormat* format, PfsLayout& layout) {
		const auto stride = format->stride;
		if (stride == 0 || stride > layout.block_size) {
			return false;
		}
		layout.inodes.resize(static_cast<size_t>(layout.inode_count));
		constexpr uint64_t   kBatchInodes = 256;
		std::vector<uint8_t> batch;
		for (uint64_t base = 0; base < layout.inode_count; base += kBatchInodes) {
			const auto count  = std::min<uint64_t>(kBatchInodes, layout.inode_count - base);
			const auto offset = inode_table + base * stride;
			const auto bytes  = count * stride;
			if (offset > image_limit || bytes > image_limit - offset) {
				return false;
			}
			batch.resize(static_cast<size_t>(bytes));
			if (!read(offset, batch.size(), batch.data())) {
				return false;
			}

			for (uint64_t j = 0; j < count; ++j) {
				const auto* record = batch.data() + j * stride;
				PfsInode    inode;
				inode.mode         = Load16(record);
				inode.flags        = Load32(record + 4);
				inode.size         = Load64(record + 8);
				inode.logical_size = Load64(record + 0x10);
				inode.block_count  = Load32(record + 0x60);
				if (format->signed_inode) {
					const auto pointer_offset =
					    format->header + ((inode.flags & 1u) != 0 ? format->extra : 0u);
					if (pointer_offset + (format->wide_block ? 8u : 4u) > stride) {
						return false;
					}
					inode.first_block =
					    format->wide_block
					        ? static_cast<int64_t>(Load64(record + pointer_offset))
					        : static_cast<int64_t>(Load32(record + pointer_offset));
				} else {
					if (0x64u + 4u > stride) {
						return false;
					}
					inode.first_block = static_cast<int64_t>(Load32(record + 0x64));
				}

				const auto file_type = inode.mode & 0xF000u;
				if (file_type == 0x4000u || file_type == 0x8000u) {
					if (inode.size >
					        static_cast<uint64_t>(inode.block_count) * layout.block_size ||
					    (inode.size != 0 &&
					     (inode.block_count == 0 || inode.first_block <= 0 ||
					      static_cast<uint64_t>(inode.first_block) >= layout.block_count))) {
						inode.mode         = 0;
						inode.size         = 0;
						inode.logical_size = 0;
						inode.block_count  = 0;
						inode.first_block  = -1;
					}
				}
				layout.inodes[static_cast<size_t>(base + j)] = inode;
			}
		}
		return true;
	}

	bool ReadPfsDirectory(const PfsInode& inode, uint32_t block_size, const ReadFunction& read,
	                      uint64_t inode_count, std::vector<PfsDirent>& entries) {
		entries.clear();
		if (inode.size == 0) {
			return true;
		}
		if (inode.size > kMaxExfatDirectory || inode.first_block <= 0 ||
		    inode.block_count == 0 ||
		    inode.size > static_cast<uint64_t>(inode.block_count) * block_size ||
		    inode.size > std::numeric_limits<size_t>::max()) {
			return false;
		}
		std::vector<uint8_t> bytes(static_cast<size_t>(inode.size));
		if (!read(static_cast<uint64_t>(inode.first_block) * block_size, bytes.size(),
		          bytes.data())) {
			return false;
		}

		for (size_t at = 0; at + 16 <= bytes.size();) {
			const auto inode_id   = Load32(bytes.data() + at);
			const auto type       = Load32(bytes.data() + at + 4);
			const auto name_size  = Load32(bytes.data() + at + 8);
			const auto entry_size = Load32(bytes.data() + at + 12);
			if (inode_id == 0 && type == 0 && name_size == 0 && entry_size == 0) {
				break;
			}
			if (entry_size < 16 || (entry_size & 7u) != 0 || name_size > entry_size - 16 ||
			    entry_size > bytes.size() - at || inode_id >= inode_count) {
				return false;
			}
			std::string name(reinterpret_cast<const char*>(bytes.data() + at + 16), name_size);
			if (name.find('\0') != std::string::npos) {
				return false;
			}
			entries.push_back({inode_id, type, std::move(name)});
			at += entry_size;
		}
		return true;
	}

	bool ParsePfsImage(const ReadFunction& read, uint64_t superblock_offset, uint64_t image_limit,
	                   bool allow_signed, PfsLayout& result, std::string& error) {
		std::array<uint8_t, 0x100> header {};
		if (!read(superblock_offset, header.size(), header.data())) {
			error = "cannot read the PFS superblock";
			return false;
		}
		if (Load64(header.data()) != 2 || Load64(header.data() + 8) != kPfsMagic) {
			error = "invalid PFS superblock";
			return false;
		}
		const auto block_size   = Load32(header.data() + 0x20);
		const auto inode_count  = Load64(header.data() + 0x30);
		const auto block_count  = Load64(header.data() + 0x38);
		const auto inode_blocks = Load64(header.data() + 0x40);
		const auto mode         = Load16(header.data() + 0x1C);
		if (block_size < 0x1000 || block_size > 0x100000 ||
		    (block_size & (block_size - 1)) != 0 || inode_count == 0 ||
		    inode_count > kMaxPfsInodes || inode_blocks == 0 ||
		    block_count < inode_blocks + 1 || superblock_offset > image_limit ||
		    block_size > image_limit - superblock_offset ||
		    block_count > image_limit / block_size) {
			error = "invalid PFS geometry";
			return false;
		}
		const auto inode_table = superblock_offset + block_size;

		std::vector<const InodeFormat*> candidates;
		if (!allow_signed) {
			candidates.push_back(&kUnsignedFormat);
		} else if ((mode & 0x4u) != 0) {
			candidates = {&kSigned32Format, &kSigned64Format, &kUnsignedFormat};
		} else {
			candidates = {&kUnsignedFormat, &kSigned32Format, &kSigned64Format};
		}

		PfsLayout best;
		int       best_rank = 0;
		for (const auto* format: candidates) {
			PfsLayout layout;
			layout.block_size   = block_size;
			layout.block_count  = block_count;
			layout.inode_count  = inode_count;
			layout.inode_blocks = inode_blocks;
			layout.superblock   = superblock_offset;
			layout.format       = format;
			if (!ParseInodes(read, inode_table, image_limit, format, layout)) {
				continue;
			}

			int rank = 0;
			for (size_t i = 0; i < layout.inodes.size(); ++i) {
				const auto& inode = layout.inodes[i];
				if ((inode.mode & 0xF000u) != 0x4000u || inode.size == 0 ||
				    inode.size > kMaxExfatDirectory || inode.first_block <= 0 ||
				    inode.block_count == 0) {
					continue;
				}
				std::vector<PfsDirent> entries;
				if (!ReadPfsDirectory(inode, block_size, read, layout.inodes.size(), entries)) {
					continue;
				}
				int candidate_rank = 0;
				for (const auto& entry: entries) {
					const auto name = FoldAscii(entry.name);
					if (entry.type == 2 && name == "pfs_image.dat") {
						candidate_rank = std::max(candidate_rank, 3);
					} else if (entry.type == 3 && name == "uroot") {
						candidate_rank = std::max(candidate_rank, 2);
					} else if ((entry.type == 2 && name == "eboot.bin") ||
					           (entry.type == 3 && name == "sce_sys")) {
						candidate_rank = std::max(candidate_rank, 1);
					}
				}
				if (candidate_rank > rank) {
					rank                 = candidate_rank;
					layout.root_inode    = static_cast<uint32_t>(i);
					layout.root_entries  = std::move(entries);
				}
			}
			if (rank > best_rank) {
				best_rank = rank;
				best      = std::move(layout);
				if (best_rank >= 3) {
					break;
				}
			}
		}

		if (best_rank == 0) {
			error = "the PFS image has no recognizable root directory";
			return false;
		}
		result = std::move(best);
		return true;
	}

	bool ParsePfsTree(const PfsLayout& layout, const ReadFunction& read, uint32_t root_inode,
	                  uint64_t parent_id, uint64_t depth,
	                  std::unordered_set<uint32_t>& visiting) {
		if (depth > kMaxExfatDepth || root_inode >= layout.inodes.size() ||
		    m_nodes.size() > kMaxExfatEntries || !visiting.insert(root_inode).second) {
			return false;
		}
		std::vector<PfsDirent> entries;
		if (!ReadPfsDirectory(layout.inodes[root_inode], layout.block_size, read,
		                      layout.inodes.size(), entries)) {
			return false;
		}

		for (const auto& entry: entries) {
			if (entry.name == "." || entry.name == "..") {
				continue;
			}
			const auto folded_name = FoldAscii(entry.name);
			if (folded_name == "flat_path_table" || folded_name == "naps_pkg_layout.dat") {
				continue;
			}
			if (folded_name == "uroot" && entry.type == 3) {
				if (!ParsePfsTree(layout, read, entry.inode, parent_id, depth, visiting)) {
					return false;
				}
				continue;
			}
			if (entry.name.empty() || entry.name.find_first_of("/\\") != std::string::npos ||
			    entry.inode >= layout.inodes.size() ||
			    (entry.type != 2 && entry.type != 3)) {
				return false;
			}
			const auto& child_inode = layout.inodes[entry.inode];
			const auto  file_type   = child_inode.mode & 0xF000u;
			const bool  is_directory = entry.type == 3;
			if ((is_directory && file_type != 0x4000u) ||
			    (!is_directory && file_type != 0x8000u)) {
				return false;
			}

			const auto& parent = m_nodes[parent_id];
			const auto  path   = parent.path.empty() ? entry.name : parent.path + "/" + entry.name;
			const auto  key    = FoldAscii(path);
			if (m_paths.contains(key) || m_nodes.size() >= kMaxExfatEntries) {
				return false;
			}

			Node child;
			child.name         = entry.name;
			child.path         = path;
			child.size         = is_directory ? 0 : child_inode.size;
			child.image_offset =
			    static_cast<uint64_t>(child_inode.first_block) * layout.block_size;
			child.is_file      = !is_directory;
			child.from_pfs     = true;
			const auto child_id = static_cast<uint64_t>(m_nodes.size());
			m_nodes.push_back(std::move(child));
			m_paths.emplace(key, child_id);
			m_nodes[parent_id].children.push_back(child_id);

			if (is_directory &&
			    !ParsePfsTree(layout, read, entry.inode, child_id, depth + 1, visiting)) {
				return false;
			}
		}
		visiting.erase(root_inode);
		return true;
	}

	bool SetPayloadFromInode(const PfsLayout& layout, uint32_t inode_id, uint64_t pfs_base) {
		if (inode_id >= layout.inodes.size()) {
			return Fail("invalid package payload inode");
		}
		const auto& inode = layout.inodes[inode_id];
		if (inode.size == 0 || inode.first_block <= 0 || inode.block_count == 0) {
			return Fail("package payload is empty");
		}
		m_payload_offset = pfs_base +
		                   static_cast<uint64_t>(inode.first_block) * layout.block_size;
		m_payload_size = inode.size;
		m_image_size   = inode.logical_size != 0 ? inode.logical_size : inode.size;
		if (!IsRangeValid(m_payload_offset, m_payload_size, m_file.Size())) {
			return Fail("package payload is outside the file");
		}
		return true;
	}

	bool ReadPackage() {
		std::array<uint8_t, 0x100> header {};
		if (!ReadHost(0, header.size(), header.data()) || Load32(header.data()) != kFihMagic) {
			return Fail("invalid package header");
		}
		const auto pfs_base       = Load64(header.data() + 0x10);
		const auto pfs_size       = Load64(header.data() + 0x18);
		const auto superblock_abs = Load64(header.data() + 0x20);
		const auto superblock_size = Load64(header.data() + 0x28);
		if (pfs_size < 0x10000 || !IsRangeValid(pfs_base, pfs_size, m_file.Size())) {
			return Fail("package PFS image is outside the file");
		}

		std::array<uint64_t, 2> superblocks {};
		size_t                  superblock_count = 0;
		if (superblock_abs >= pfs_base && superblock_abs - pfs_base <= pfs_size &&
		    superblock_size <= pfs_size - (superblock_abs - pfs_base)) {
			superblocks[superblock_count++] = superblock_abs - pfs_base;
		}
		if (superblock_abs <= pfs_size && superblock_size <= pfs_size - superblock_abs) {
			superblocks[superblock_count++] = superblock_abs;
		}
		if (superblock_count == 0) {
			return Fail("package PFS superblock is outside the image");
		}

		const auto read = [this, pfs_base](uint64_t offset, size_t size, void* data) {
			return ReadHost(pfs_base + offset, size, data);
		};
		PfsLayout  layout;
		std::string parse_error;
		bool       parsed = false;
		for (size_t i = 0; i < superblock_count && !parsed; ++i) {
			parsed = ParsePfsImage(read, superblocks[i], pfs_size, true, layout, parse_error);
		}
		if (!parsed) {
			return Fail(parse_error);
		}

		const PfsDirent* payload = nullptr;
		for (const auto& entry: layout.root_entries) {
			if (entry.type == 2 && FoldAscii(entry.name) == "pfs_image.dat") {
				payload = &entry;
				break;
			}
		}
		if (payload != nullptr) {
			if (!SetPayloadFromInode(layout, payload->inode, pfs_base)) {
				return false;
			}
			return ReadPayload();
		}

		const PfsDirent* user_root = nullptr;
		for (const auto& entry: layout.root_entries) {
			if (entry.type == 3 && FoldAscii(entry.name) == "uroot") {
				user_root = &entry;
				break;
			}
		}
		if (user_root != nullptr) {
			std::vector<PfsDirent> entries;
			if (!ReadPfsDirectory(layout.inodes[user_root->inode], layout.block_size, read,
			                      layout.inodes.size(), entries)) {
				return Fail("cannot read the package user root");
			}
			const PfsDirent* file         = nullptr;
			const PfsDirent* payload_file = nullptr;
			bool             single_file  = true;
			bool             game_tree    = false;
			for (const auto& entry: entries) {
				if (entry.name == "." || entry.name == "..") {
					continue;
				}
				const auto folded_name = FoldAscii(entry.name);
				if ((entry.type == 2 && folded_name == "eboot.bin") ||
				    (entry.type == 3 && folded_name == "sce_sys")) {
					game_tree = true;
				}
				if (entry.type != 2) {
					single_file = false;
					continue;
				}
				if (folded_name == "pfs_image.dat") {
					payload_file = &entry;
				}
				if (file != nullptr) {
					single_file = false;
				} else {
					file = &entry;
				}
			}
			if (!game_tree && payload_file != nullptr) {
				if (!SetPayloadFromInode(layout, payload_file->inode, pfs_base)) {
					return false;
				}
				return ReadPayload();
			}
			if (!game_tree && single_file && file != nullptr) {
				if (!SetPayloadFromInode(layout, file->inode, pfs_base)) {
					return false;
				}
				return ReadPayload();
			}
		}

		m_payload_offset = pfs_base;
		m_payload_size   = pfs_size;
		m_image_size     = pfs_size;
		m_pfsc           = false;
		m_nodes.clear();
		m_paths.clear();
		m_nodes.emplace_back();
		m_paths.emplace(std::string {}, 0);
		std::unordered_set<uint32_t> visiting;
		if (!ParsePfsTree(layout, read, layout.root_inode, 0, 0, visiting)) {
			return Fail("cannot read the package root directory");
		}
		return true;
	}

	bool ReadFFPFSC() {
		const auto read = [this](uint64_t offset, size_t size, void* data) {
			return ReadHost(offset, size, data);
		};
		PfsLayout  layout;
		std::string parse_error;
		if (!ParsePfsImage(read, 0, m_file.Size(), m_allow_signed, layout, parse_error)) {
			return Fail(parse_error);
		}

		const PfsDirent* user_root = nullptr;
		for (const auto& entry: layout.root_entries) {
			if (entry.type == 3 && FoldAscii(entry.name) == "uroot") {
				user_root = &entry;
				break;
			}
		}
		if (user_root != nullptr) {
			std::vector<PfsDirent> entries;
			if (!ReadPfsDirectory(layout.inodes[user_root->inode], layout.block_size, read,
			                      layout.inodes.size(), entries)) {
				return Fail("cannot read the FFPFSC user root");
			}
			const PfsDirent* file         = nullptr;
			const PfsDirent* payload_file = nullptr;
			bool             single_file  = true;
			bool             game_tree    = false;
			for (const auto& entry: entries) {
				if (entry.name == "." || entry.name == "..") {
					continue;
				}
				const auto folded_name = FoldAscii(entry.name);
				if ((entry.type == 2 && folded_name == "eboot.bin") ||
				    (entry.type == 3 && folded_name == "sce_sys")) {
					game_tree = true;
				}
				if (entry.type != 2) {
					single_file = false;
					continue;
				}
				if (folded_name == "pfs_image.dat") {
					payload_file = &entry;
				}
				if (file != nullptr) {
					single_file = false;
				} else {
					file = &entry;
				}
			}
			if (!game_tree && payload_file != nullptr) {
				if (!SetPayloadFromInode(layout, payload_file->inode, 0)) {
					return false;
				}
				return ReadPayload();
			}
			if (!game_tree && single_file && file != nullptr) {
				if (!SetPayloadFromInode(layout, file->inode, 0)) {
					return false;
				}
				return ReadPayload();
			}
		}

		const PfsDirent* payload = nullptr;
		for (const auto& entry: layout.root_entries) {
			if (entry.type == 2 && FoldAscii(entry.name) == "pfs_image.dat") {
				payload = &entry;
				break;
			}
		}
		if (payload != nullptr) {
			if (!SetPayloadFromInode(layout, payload->inode, 0)) {
				return false;
			}
			return ReadPayload();
		}

		m_payload_offset = 0;
		m_payload_size   = m_file.Size();
		m_image_size     = m_file.Size();
		m_pfsc           = false;
		m_nodes.clear();
		m_paths.clear();
		m_nodes.emplace_back();
		m_paths.emplace(std::string {}, 0);
		std::unordered_set<uint32_t> visiting;
		if (!ParsePfsTree(layout, read, layout.root_inode, 0, 0, visiting)) {
			return Fail("cannot read the FFPFSC root directory");
		}
		return true;
	}

	bool ReadPayload() {
		if (m_payload_size < 0x10 ||
		    !IsRangeValid(m_payload_offset, m_payload_size, m_file.Size())) {
			return Fail("package payload is outside the file");
		}
		std::array<uint8_t, 0x100> header {};
		const auto probe = std::min<uint64_t>(m_payload_size, header.size());
		if (!ReadHost(m_payload_offset, static_cast<size_t>(probe), header.data())) {
			return Fail("cannot read the package payload");
		}
		if (probe >= 4 && Load32(header.data()) == 0x43534650u) {
			if (!ReadPfsc()) {
				return false;
			}
			return ReadImage();
		}
		if (probe >= 0x10 && Load64(header.data()) == 2 &&
		    Load64(header.data() + 8) == kPfsMagic) {
			return ReadInnerPfs();
		}
		if (probe >= 11 && std::memcmp(header.data() + 3, "EXFAT   ", 8) == 0) {
			return ReadExfat();
		}

		const auto scan_size = std::min<uint64_t>(m_payload_size, kMaxPayloadScan);
		std::vector<uint8_t> scan(static_cast<size_t>(scan_size));
		if (!ReadHost(m_payload_offset, scan.size(), scan.data())) {
			return Fail("cannot scan the package payload");
		}
		for (size_t i = 0; i + 0x10 <= scan.size(); ++i) {
			if (Load32(scan.data() + i) == 0x43534650u) {
				m_payload_offset += i;
				m_payload_size -= i;
				if (!ReadPfsc()) {
					return false;
				}
				return ReadImage();
			}
			if (Load64(scan.data() + i) == 2 &&
			    Load64(scan.data() + i + 8) == kPfsMagic) {
				m_payload_offset += i;
				m_payload_size -= i;
				return ReadInnerPfs();
			}
			if (i + 11 <= scan.size() &&
			    std::memcmp(scan.data() + i + 3, "EXFAT   ", 8) == 0) {
				m_payload_offset += i;
				m_payload_size -= i;
				return ReadExfat();
			}
		}
		if (ReadInnerPfs()) {
			return true;
		}
		return Fail("the package image is encrypted or uses an unsupported layout");
	}

	bool ReadImage() {
		std::array<uint8_t, 0x10> header {};
		if (!ReadLogical(0, header.size(), header.data())) {
			return Fail("cannot read the package image");
		}
		if (Load64(header.data()) == 2 && Load64(header.data() + 8) == kPfsMagic) {
			return ReadInnerPfs();
		}
		if (std::memcmp(header.data() + 3, "EXFAT   ", 8) == 0) {
			return ReadExfat();
		}
		return ReadInnerPfs();
	}

	bool ReadPfsc() {
		std::array<uint8_t, 0x30> header {};
		if (m_payload_size < header.size() ||
		    !ReadHost(m_payload_offset, header.size(), header.data()) ||
		    Load32(header.data()) != 0x43534650u || Load32(header.data() + 4) != 0 ||
		    Load32(header.data() + 8) != 6 ||
		    Load32(header.data() + 0x0C) != kPfscBlockSize ||
		    Load64(header.data() + 0x10) != kPfscBlockSize) {
			return Fail("invalid PFSC header");
		}
		const auto table_offset = Load64(header.data() + 0x18);
		const auto data_offset  = Load64(header.data() + 0x20);
		const auto logical_size = Load64(header.data() + 0x28);
		if (table_offset < 0x30 || table_offset > data_offset ||
		    data_offset < 0x1000 || data_offset > m_payload_size ||
		    (data_offset & 0xFFFu) != 0 || logical_size == 0 ||
		    logical_size % kPfscBlockSize != 0) {
			return Fail("invalid PFSC layout");
		}
		const auto block_count = logical_size / kPfscBlockSize;
		if (block_count == 0 || block_count > kMaxPfscBlocks ||
		    block_count + 1 > std::numeric_limits<uint64_t>::max() / 8) {
			return Fail("PFSC block table is too large");
		}
		const auto table_size = (block_count + 1) * 8;
		if (!IsRangeValid(table_offset, table_size, data_offset)) {
			return Fail("PFSC block table is outside the payload");
		}

		std::vector<uint8_t> table(static_cast<size_t>(table_size));
		if (!ReadHost(m_payload_offset + table_offset, table.size(), table.data())) {
			return Fail("cannot read the PFSC block table");
		}
		m_block_offsets.resize(static_cast<size_t>(block_count) + 1);
		for (size_t i = 0; i < m_block_offsets.size(); ++i) {
			const auto block_offset = Load64(table.data() + i * 8);
			if (block_offset < data_offset || block_offset > m_payload_size ||
			    (i != 0 && block_offset <= m_block_offsets[i - 1]) ||
			    (i != 0 && block_offset - m_block_offsets[i - 1] > kPfscBlockSize)) {
				return Fail("PFSC block offsets are invalid");
			}
			m_block_offsets[i] = block_offset;
		}
		if (m_block_offsets.front() != data_offset) {
			return Fail("PFSC first block is invalid");
		}
		m_pfsc       = true;
		m_image_size = logical_size;
		return true;
	}

	bool ReadInnerPfs() {
		if (m_image_size == 0 || (!m_pfsc && m_image_size > m_payload_size)) {
			m_image_size = m_payload_size;
		}
		const auto read = [this](uint64_t offset, size_t size, void* data) {
			return ReadLogical(offset, size, data);
		};
		PfsLayout  layout;
		std::string parse_error;
		uint64_t    superblock = 0;
		if (!ParsePfsImage(read, superblock, m_image_size, true, layout, parse_error)) {
			const auto tail_size   = std::min<uint64_t>(m_image_size, kMaxPfsTailScan);
			const auto tail_offset = m_image_size - tail_size;
			std::vector<uint8_t> tail(static_cast<size_t>(tail_size));
			bool                 found = false;
			if (ReadLogical(tail_offset, tail.size(), tail.data())) {
				for (size_t i = 0; i + 0x10 <= tail.size(); ++i) {
					if (Load64(tail.data() + i) != 2 ||
					    Load64(tail.data() + i + 8) != kPfsMagic) {
						continue;
					}
					PfsLayout  candidate;
					std::string candidate_error;
					if (ParsePfsImage(read, tail_offset + i, m_image_size, true, candidate,
					                  candidate_error)) {
						layout = std::move(candidate);
						found  = true;
						break;
					}
				}
			}
			if (!found) {
				return Fail(parse_error.empty() ? "cannot read the inner PFS image" : parse_error);
			}
		}

		uint32_t root_inode = layout.root_inode;
		for (const auto& entry: layout.root_entries) {
			if (entry.type == 3 && FoldAscii(entry.name) == "uroot") {
				root_inode = entry.inode;
				break;
			}
		}
		m_nodes.clear();
		m_paths.clear();
		m_nodes.emplace_back();
		m_paths.emplace(std::string {}, 0);
		std::unordered_set<uint32_t> visiting;
		if (!ParsePfsTree(layout, read, root_inode, 0, 0, visiting)) {
			return Fail("cannot read the inner PFS directory tree");
		}
		return true;
	}

	uint32_t FatEntry(uint32_t cluster) const {
		return m_fat[cluster];
	}

	bool CollectClusters(uint32_t first, uint64_t size, bool contiguous, bool until_end,
	                     std::vector<uint32_t>& clusters) const {
		clusters.clear();
		const auto cluster_count = static_cast<uint64_t>(m_cluster_count) + 2;
		if (!until_end && size == 0) {
			return true;
		}
		if (first < 2 || first >= cluster_count) {
			return false;
		}
		const auto wanted =
		    until_end ? uint64_t {0} : (size + m_cluster_size - 1) / m_cluster_size;
		if (!until_end && wanted > m_cluster_count) {
			return false;
		}
		const auto max_directory_clusters =
		    std::max<uint64_t>(1, kMaxExfatDirectory / m_cluster_size);
		if (contiguous && !until_end) {
			if (wanted != 0 && static_cast<uint64_t>(first) + wanted > cluster_count) {
				return false;
			}
			clusters.reserve(static_cast<size_t>(wanted));
			for (uint64_t i = 0; i < wanted; ++i) {
				clusters.push_back(static_cast<uint32_t>(first + i));
			}
			return true;
		}

		std::unordered_set<uint32_t> seen;
		auto                         cluster = first;
		while (cluster < kExfatFatEndMinimum) {
			if (cluster < 2 || cluster >= cluster_count || !seen.insert(cluster).second ||
			    clusters.size() >= m_cluster_count ||
			    (until_end && clusters.size() >= max_directory_clusters)) {
				return false;
			}
			clusters.push_back(cluster);
			if (!until_end && clusters.size() == wanted) {
				return true;
			}
			cluster = FatEntry(cluster);
		}
		return until_end ? !clusters.empty() : clusters.size() == wanted;
	}

	bool ReadClusters(const std::vector<uint32_t>& clusters, uint64_t size,
	                  std::vector<uint8_t>& output) {
		if (size > kMaxExfatDirectory || size > std::numeric_limits<size_t>::max()) {
			return false;
		}
		output.resize(static_cast<size_t>(size));
		size_t done = 0;
		for (const auto cluster: clusters) {
			if (done == output.size()) {
				break;
			}
			const auto step = std::min<size_t>(output.size() - done, m_cluster_size);
			const auto offset =
			    m_heap_offset + static_cast<uint64_t>(cluster - 2) * m_cluster_size;
			if (!ReadLogical(offset, step, output.data() + done)) {
				return false;
			}
			done += step;
		}
		return done == output.size();
	}

	bool ParseDirectory(uint64_t parent_id, uint32_t first_cluster, uint64_t size,
	                    bool contiguous, bool root, uint64_t depth,
	                    std::unordered_set<uint32_t>& visited) {
		if (depth > kMaxExfatDepth || m_nodes.size() > kMaxExfatEntries ||
		    !visited.insert(first_cluster).second) {
			return false;
		}
		std::vector<uint32_t> clusters;
		if (!CollectClusters(first_cluster, size, contiguous, root, clusters)) {
			return false;
		}
		uint64_t directory_size =
		    root ? static_cast<uint64_t>(clusters.size()) * m_cluster_size : size;
		if (directory_size > kMaxExfatDirectory) {
			return false;
		}
		std::vector<uint8_t> data;
		if (!ReadClusters(clusters, directory_size, data)) {
			return false;
		}

		for (size_t offset = 0; offset + 32 <= data.size();) {
			if (data[offset] == 0) {
				break;
			}
			if (data[offset] != kExfatFile) {
				offset += 32;
				continue;
			}
			const auto secondary_count = data[offset + 1];
			const auto set_size        = (static_cast<size_t>(secondary_count) + 1) * 32;
			if (secondary_count < 2 || set_size > data.size() - offset) {
				return false;
			}
			const auto* primary = data.data() + offset;
			const auto* stream  = primary + 32;
			if (stream[0] != kExfatStream) {
				return false;
			}
			const auto name_length  = stream[3];
			const auto name_entries = (static_cast<size_t>(name_length) + 14) / 15;
			if (name_length == 0 ||
			    name_entries > static_cast<size_t>(secondary_count - 1)) {
				return false;
			}
			std::vector<uint16_t> utf16_name;
			utf16_name.reserve(name_length);
			for (size_t entry_index = 0; entry_index < name_entries; ++entry_index) {
				const auto* name_entry = primary + (entry_index + 2) * 32;
				if (name_entry[0] != kExfatFileName) {
					return false;
				}
				for (size_t char_index = 0; char_index < 15 && utf16_name.size() < name_length;
				     ++char_index) {
					utf16_name.push_back(Load16(name_entry + 2 + char_index * 2));
				}
			}
			std::string name;
			if (utf16_name.size() != name_length || !Utf16ToUtf8(utf16_name, name) ||
			    name.empty() || name == "." || name == ".." ||
			    name.find_first_of("/\\") != std::string::npos ||
			    name.find('\0') != std::string::npos) {
				return false;
			}
			const bool is_directory = (Load16(primary + 4) & kExfatDirectoryAttrib) != 0;
			const bool no_fat_chain = (stream[1] & kExfatNoFatChain) != 0;
			const auto child_cluster = Load32(stream + 0x14);
			const auto child_size    = Load64(stream + 0x18);
			if (child_size > std::numeric_limits<int64_t>::max()) {
				return false;
			}

			const auto& parent = m_nodes[parent_id];
			const auto  path   = parent.path.empty() ? name : parent.path + "/" + name;
			const auto  key    = FoldAscii(path);
			if (m_paths.contains(key) || m_nodes.size() >= kMaxExfatEntries) {
				return false;
			}

			Node child;
			child.name    = name;
			child.path    = path;
			child.size    = is_directory ? 0 : child_size;
			child.is_file = !is_directory;
			if (!CollectClusters(child_cluster, child_size, no_fat_chain, false,
			                     child.clusters)) {
				return false;
			}
			const auto child_id = static_cast<uint64_t>(m_nodes.size());
			m_nodes.push_back(std::move(child));
			m_paths.emplace(key, child_id);
			m_nodes[parent_id].children.push_back(child_id);

			if (is_directory) {
				if (child_size == 0 ||
				    !ParseDirectory(child_id, child_cluster, child_size, no_fat_chain, false,
				                    depth + 1, visited)) {
					return false;
				}
				visited.erase(child_cluster);
			}
			offset += set_size;
		}
		return true;
	}

	bool ReadExfat() {
		if (m_image_size == 0 || (!m_pfsc && m_image_size > m_payload_size)) {
			m_image_size = m_payload_size;
		}
		std::array<uint8_t, 512> boot {};
		if (m_image_size < boot.size() || !ReadLogical(0, boot.size(), boot.data()) ||
		    std::memcmp(boot.data() + 3, "EXFAT   ", 8) != 0 ||
		    Load16(boot.data() + 0x1FE) != 0xAA55) {
			return Fail("invalid exFAT image");
		}
		const auto sector_shift  = boot[0x6C];
		const auto cluster_shift = boot[0x6D];
		if (sector_shift < 9 || sector_shift > 12 || cluster_shift > 25 ||
		    static_cast<unsigned>(sector_shift) + cluster_shift > 31 || boot[0x6E] != 1) {
			return Fail("invalid exFAT geometry");
		}
		const auto sector_size    = 1u << sector_shift;
		m_cluster_size            = sector_size << cluster_shift;
		const auto volume_sectors = Load64(boot.data() + 0x48);
		const auto fat_sector     = Load32(boot.data() + 0x50);
		const auto fat_sectors    = Load32(boot.data() + 0x54);
		const auto heap_sector    = Load32(boot.data() + 0x58);
		m_cluster_count           = Load32(boot.data() + 0x5C);
		const auto root_cluster   = Load32(boot.data() + 0x60);
		if (volume_sectors == 0 || volume_sectors > m_image_size / sector_size ||
		    m_cluster_count == 0 || root_cluster < 2 ||
		    root_cluster >= static_cast<uint64_t>(m_cluster_count) + 2) {
			return Fail("invalid exFAT volume");
		}
		const auto volume_bytes = volume_sectors * sector_size;
		const auto fat_offset   = static_cast<uint64_t>(fat_sector) * sector_size;
		const auto fat_bytes    = static_cast<uint64_t>(fat_sectors) * sector_size;
		m_heap_offset           = static_cast<uint64_t>(heap_sector) * sector_size;
		const auto required_fat =
		    (static_cast<uint64_t>(m_cluster_count) + 2) * sizeof(uint32_t);
		const auto heap_bytes = static_cast<uint64_t>(m_cluster_count) * m_cluster_size;
		if (!IsRangeValid(fat_offset, fat_bytes, volume_bytes) ||
		    fat_bytes < required_fat || required_fat > kMaxExfatFatBytes ||
		    !IsRangeValid(m_heap_offset, heap_bytes, volume_bytes)) {
			return Fail("invalid exFAT allocation table");
		}

		std::vector<uint8_t> fat_data(static_cast<size_t>(required_fat));
		if (!ReadLogical(fat_offset, fat_data.size(), fat_data.data())) {
			return Fail("cannot read the exFAT allocation table");
		}
		m_fat.resize(static_cast<size_t>(m_cluster_count) + 2);
		for (size_t i = 0; i < m_fat.size(); ++i) {
			m_fat[i] = Load32(fat_data.data() + i * sizeof(uint32_t));
		}

		m_nodes.push_back(Node {});
		m_paths.emplace(std::string {}, 0);
		std::unordered_set<uint32_t> visited;
		if (!ParseDirectory(0, root_cluster, 0, false, true, 0, visited)) {
			return Fail("cannot read the exFAT root directory");
		}
		return true;
	}

	static std::string NormalizeMember(std::string_view member) {
		while (!member.empty() && (member.front() == '/' || member.front() == '\\')) {
			member.remove_prefix(1);
		}
		std::string normalized(member);
		std::replace(normalized.begin(), normalized.end(), '\\', '/');
		return FoldAscii(normalized);
	}

	File        m_file;
	bool        m_allow_signed = false;
	std::mutex  m_mutex;
	uint64_t    m_payload_offset = 0;
	uint64_t    m_payload_size   = 0;
	uint64_t    m_image_size     = 0;
	bool        m_pfsc           = false;
	std::vector<uint64_t> m_block_offsets;
	std::vector<uint8_t>  m_compressed = std::vector<uint8_t>(kPfscBlockSize);
	std::array<PfscCacheBlock, 4> m_cache {};
	uint64_t              m_cache_age    = 0;
	uint32_t              m_cluster_size = 0;
	uint32_t              m_cluster_count = 0;
	uint64_t              m_heap_offset  = 0;
	std::vector<uint32_t> m_fat;
	std::vector<Node>     m_nodes;
	std::unordered_map<std::string, uint64_t> m_paths;
	std::string           m_error;
};

} // namespace

std::shared_ptr<ArchiveReader> OpenFFPFSCArchive(const std::filesystem::path& path,
                                                 std::string* error) {
	return PfsArchiveReader::Open(path, error);
}

} // namespace Common
