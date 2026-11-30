#include "common/archiveReader.h"

#include "common/kraken.h"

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
constexpr uint64_t kMaxNapsLayout         = 128ull * 1024 * 1024;
constexpr uint64_t kMaxNapsSpans          = 8ull * 1024 * 1024;
constexpr uint32_t kNapsBlockSize         = 0x40000;
constexpr uint32_t kNapsChunkSize         = 0x20000;
constexpr size_t   kNapsCacheBlocks       = 8;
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

uint32_t LoadBe32(const uint8_t* data) {
	return (static_cast<uint32_t>(data[0]) << 24u) | (static_cast<uint32_t>(data[1]) << 16u) |
	       (static_cast<uint32_t>(data[2]) << 8u) | static_cast<uint32_t>(data[3]);
}

uint64_t Load64(const uint8_t* data) {
	return static_cast<uint64_t>(Load32(data)) |
	       (static_cast<uint64_t>(Load32(data + 4)) << 32u);
}

bool IsPfsVersion(uint64_t version) {
	return version == 1 || version == 2;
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
	bool     ppr_direct     = false;
};

constexpr InodeFormat kUnsignedFormat {
    kUnsignedInodeSize, 0x64, 0, 4, false, false, false};
constexpr InodeFormat kSigned32Format {
    kSigned32InodeSize, kSigned32Header, kSigned32Extra, kSigned32Pointer, true, false, false};
constexpr InodeFormat kSigned64Format {
    kSigned64InodeSize, kSigned64Header, kSigned64Extra, kSigned64Pointer, true, true, false};
constexpr InodeFormat kPprDirectFormat {
    kUnsignedInodeSize, 0x60, 0, 8, false, true, true};

struct PfsInode {
	uint16_t mode         = 0;
	uint32_t flags        = 0;
	uint64_t size         = 0;
	uint64_t logical_size = 0;
	uint32_t block_count  = 0;
	int64_t  first_block  = -1;
	uint64_t data_offset  = 0;
	bool     ppr_direct   = false;
	bool     has_table    = false;
	std::array<int64_t, 17> blocks {};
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

// NAPS ("nwonly") package image: pfs_image.dat is a span stream described by naps_pkg_layout.dat.
// Spans are decoded lazily; only a small LRU window of decoded 256 KiB spans is kept.
class NapsImage {
public:
	struct Span {
		uint64_t offset       = 0;
		uint64_t stored       = 0;
		uint32_t compressed   = 0;
		uint32_t uncompressed = 0;
		uint32_t first        = 0;
		uint8_t  even         = 0;
		uint8_t  odd          = 0;
	};

	bool Init(ReadFunction stored, uint64_t stored_size,
	          const std::vector<uint8_t>& layout, std::string& error) {
		m_stored      = std::move(stored);
		m_stored_size = stored_size;
		if (layout.size() < 16) {
			error = "NAPS layout is truncated";
			return false;
		}
		const auto w0 = Load64(layout.data());
		const auto w1 = Load64(layout.data() + 8);
		if ((w0 >> 55) != 0 || (w1 >> 48) != 0) {
			error = "NAPS layout has reserved header bits";
			return false;
		}
		const uint64_t file_count    = (w0 & 0xFFFFFF) + 1;
		const uint64_t shuffle_count = (w0 >> 28) & 0xF;
		const uint64_t ublock_count  = (w0 >> 32) & 0x7FFFFF;
		const uint64_t outer_count   = w1 & 0xFFFFFF;
		const uint64_t cbi_count     = ((w1 >> 24) & 0xFFFFFF) + 2;
		if (file_count == 0 || file_count > (1u << 20) || cbi_count > kMaxNapsSpans ||
		    outer_count > (1ull << 32) || ublock_count > (1u << 26)) {
			error = "NAPS layout geometry is invalid";
			return false;
		}
		const uint64_t u2c_count = (ublock_count + 8) >> 3;
		uint64_t       pos       = 16 + outer_count * 8 + shuffle_count * 8;
		const uint64_t fidx_off  = pos;
		pos += file_count * 6;
		const uint64_t u2c_off = pos;
		pos += u2c_count * 10;
		pos      = (pos + 7) & ~7ull;
		const auto cbi_off = pos;
		pos += cbi_count * 9;
		if (pos > layout.size() || fidx_off > layout.size() || u2c_off > layout.size() ||
		    cbi_off > layout.size()) {
			error = "NAPS layout tables are truncated";
			return false;
		}

		const auto fidx = [&](uint64_t i, uint8_t& type) {
			const auto* p = layout.data() + fidx_off + i * 6;
			uint64_t    v = 0;
			for (int k = 0; k < 5; ++k) {
				v |= static_cast<uint64_t>(p[k]) << (8 * k);
			}
			type = p[5];
			return v;
		};
		const auto u2c = [&](uint64_t ublock) -> uint64_t {
			if (ublock > ublock_count || (ublock >> 3) >= u2c_count) {
				return cbi_count;
			}
			const auto* g    = layout.data() + u2c_off + (ublock >> 3) * 10;
			const auto  base = static_cast<uint64_t>(g[0]) | (static_cast<uint64_t>(g[1]) << 8) |
			                  (static_cast<uint64_t>(g[2]) << 16);
			return (ublock & 7) == 0 ? base : base + g[3 + (ublock & 7) - 1];
		};
		struct Cbi {
			bool     run      = false;
			bool     terminal = false;
			uint32_t coff     = 0;
			uint32_t uoff     = 0;
			uint32_t clen     = 0;
			uint8_t  even     = 0;
			uint8_t  odd      = 0;
			uint8_t  kde      = 0;
			uint8_t  shuffle  = 0;
			uint32_t tweak    = 0;
			uint32_t coff256k = 0;
		};
		const auto cbi = [&](uint64_t i) {
			Cbi c;
			if (i >= cbi_count) {
				return c;
			}
			const auto* p  = layout.data() + cbi_off + i * 9;
			const auto  lo = Load64(p);
			const auto  hi = p[8];
			c.run          = ((lo >> 18) & 1) != 0;
			c.coff         = static_cast<uint32_t>(lo & 0x3FFFF);
			if (!c.run) {
				c.terminal = ((lo >> 19) & 1) != 0;
				c.uoff     = static_cast<uint32_t>((lo >> 20) & 0x3FFFF);
				c.clen     = static_cast<uint32_t>((lo >> 38) & 0x1FFFF);
				c.even     = static_cast<uint8_t>((lo >> 55) & 7);
				c.odd      = static_cast<uint8_t>((lo >> 58) & 7);
				c.kde      = static_cast<uint8_t>(((lo >> 61) | (static_cast<uint64_t>(hi) << 3)) & 0x3F);
				c.shuffle  = static_cast<uint8_t>((hi >> 4) & 0xF);
			} else {
				c.tweak    = static_cast<uint32_t>((lo >> 20) & 0xFFFFFFF);
				c.coff256k = static_cast<uint32_t>(((lo >> 50) |
				                                  (static_cast<uint64_t>(hi) << 14)) &
				                                 0x3FFFFF);
			}
			return c;
		};
		const auto resolve = [&](uint64_t uoffset) {
			const uint64_t ublock = uoffset >> 18;
			const auto     start  = u2c(ublock);
			const auto     end    = ublock + 1 <= ublock_count ? u2c(ublock + 1) : cbi_count;
			const auto     base   = ublock << 18;
			for (uint64_t i = start; i < end && i < cbi_count; ++i) {
				const auto e = cbi(i);
				if (!e.run && !e.terminal && uoffset == base + e.uoff) {
					return i;
				}
			}
			return cbi_count;
		};

		struct File {
			uint64_t offset = 0;
			uint64_t size   = 0;
			uint8_t  type   = 0;
		};
		std::vector<File> files;
		files.reserve(static_cast<size_t>(file_count));
		for (uint64_t i = 0; i + 1 < file_count; ++i) {
			uint8_t t0 = 0;
			uint8_t t1 = 0;
			const auto a = fidx(i, t0);
			const auto b = fidx(i + 1, t1);
			if (b < a) {
				error = "NAPS file boundary moves backwards";
				return false;
			}
			files.push_back({a, b - a, t0});
		}
		uint8_t last_type = 0;
		m_size            = fidx(file_count - 1, last_type);
		if (m_size == 0) {
			error = "NAPS image is empty";
			return false;
		}
		m_spans.reserve(static_cast<size_t>(std::min<uint64_t>(cbi_count, kMaxNapsSpans)));
		bool     have_prev  = false;
		uint64_t prev_coff  = 0;
		uint32_t prev_clen  = 0;
		for (const auto& f: files) {
			if ((f.type & 0x40) != 0) {
				if (!have_prev) {
					error = "NAPS continuation file has no preceding span";
					return false;
				}
				continue;
			}
			uint64_t position  = f.offset;
			uint64_t remaining = f.size;
			if (remaining == 0) {
				continue;
			}
			auto ci = resolve(position);
			while (remaining != 0) {
				if (ci >= cbi_count) {
					error = "NAPS file has no CblockInfo";
					return false;
				}
				const auto cur = cbi(ci);
				if (cur.run) {
					++ci;
					continue;
				}
				if (cur.terminal) {
					error = "NAPS file reaches the terminal entry early";
					return false;
				}
				const auto nx    = cbi(ci + 1);
				const auto lnidx = nx.run ? ci + 2 : ci + 1;
				const auto lnx   = cbi(lnidx);
				const auto delta = [](uint32_t next, uint32_t prev) {
					int d = static_cast<int>(next) - static_cast<int>(prev);
					if (d <= 0) {
						d += static_cast<int>(kNapsBlockSize);
					}
					return d;
				};
				const int clen = delta(nx.coff, cur.coff);
				const int ulen = delta(lnx.uoff, cur.uoff);
				if (clen <= 0 || ulen <= 0 || ulen > static_cast<int>(kNapsBlockSize) ||
				    static_cast<uint64_t>(ulen) > remaining) {
					error = "NAPS span has invalid lengths";
					return false;
				}
				uint64_t coff = 0;
				if (ci > 0 && cbi(ci - 1).run) {
					const auto run = cbi(ci - 1);
					coff           = (static_cast<uint64_t>(run.coff256k) << 18) | cur.coff;
				} else {
					if (!have_prev) {
						error = "first NAPS span has no run base";
						return false;
					}
					coff = prev_coff + prev_clen;
				}
				if (cur.kde != 0) {
					error = "NAPS span uses an unsupported KDE predictor";
					return false;
				}
				if (cur.shuffle != shuffle_count) {
					error = "NAPS span uses an unsupported byte shuffle";
					return false;
				}
				Span span;
				span.offset       = position;
				span.stored       = coff;
				span.compressed   = static_cast<uint32_t>(clen);
				span.uncompressed = static_cast<uint32_t>(ulen);
				span.first        = cur.clen + 1;
				span.even         = cur.even;
				span.odd          = cur.odd;
				m_spans.push_back(span);
				have_prev  = true;
				prev_coff  = coff;
				prev_clen  = static_cast<uint32_t>(clen);
				position += static_cast<uint64_t>(ulen);
				remaining -= static_cast<uint64_t>(ulen);
				++ci;
			}
		}
		std::sort(m_spans.begin(), m_spans.end(),
		          [](const Span& a, const Span& b) { return a.offset < b.offset; });
		if (m_spans.empty()) {
			error = "NAPS image has no spans";
			return false;
		}
		return true;
	}

	[[nodiscard]] uint64_t Size() const { return m_size; }

	bool Read(uint64_t offset, size_t size, void* data) {
		if (!IsRangeValid(offset, size, m_size)) {
			return false;
		}
		auto*  out  = static_cast<uint8_t*>(data);
		size_t done = 0;
		while (done < size) {
			const uint64_t pos = offset + done;
			auto           it  = std::upper_bound(
			    m_spans.begin(), m_spans.end(), pos,
			    [](uint64_t value, const Span& span) { return value < span.offset; });
			if (it == m_spans.begin() ||
			    pos >= (it - 1)->offset + (it - 1)->uncompressed) {
				const auto next = it == m_spans.end() ? m_size : it->offset;
				const auto n = static_cast<size_t>(
				    std::min<uint64_t>(size - done, next > pos ? next - pos : 0));
				if (n == 0) {
					return false;
				}
				std::memset(out + done, 0, n);
				done += n;
				continue;
			}
			const auto index = static_cast<size_t>((it - 1) - m_spans.begin());
			const auto& span = m_spans[index];
			const auto  in   = static_cast<size_t>(pos - span.offset);
			const auto  n = std::min<size_t>(size - done, span.uncompressed - in);
			const auto* block = GetBlock(index, span);
			if (block == nullptr) {
				return false;
			}
			std::memcpy(out + done, block + in, n);
			done += n;
		}
		return true;
	}

private:
	struct CacheBlock {
		uint64_t             index = std::numeric_limits<uint64_t>::max();
		uint64_t             age   = 0;
		std::vector<uint8_t> data;
	};

	const uint8_t* GetBlock(size_t index, const Span& span) {
		for (auto& cache: m_cache) {
			if (cache.index == index) {
				cache.age = ++m_age;
				return cache.data.data();
			}
		}
		auto* slot = &m_cache.front();
		for (auto& cache: m_cache) {
			if (cache.index == std::numeric_limits<uint64_t>::max() || cache.age < slot->age) {
				slot = &cache;
			}
		}
		slot->data.resize(span.uncompressed);
		slot->index = index;
		slot->age   = ++m_age;

		const bool complete_hole =
		    span.odd == 1 && span.compressed == 0x10 && span.uncompressed > 0x10;
		const bool even_hole = span.odd == 0 && span.compressed == 0x8 &&
		                       span.uncompressed > 0x8 && span.uncompressed <= kNapsChunkSize;
		if ((complete_hole || even_hole) && span.first == 8 && span.even == 1) {
			std::memset(slot->data.data(), 0, slot->data.size());
			return slot->data.data();
		}
		if (span.stored > m_stored_size || span.compressed > m_stored_size - span.stored) {
			return nullptr;
		}
		if (span.compressed == span.uncompressed) {
			if (!m_stored(span.stored, span.uncompressed, slot->data.data())) {
				return nullptr;
			}
			return slot->data.data();
		}
		std::vector<uint8_t> payload(span.compressed);
		if (!m_stored(span.stored, span.compressed, payload.data())) {
			return nullptr;
		}
		const int flags = ((span.even & 4) != 0 ? 0x02 : 0) |
		                  ((span.even & 2) != 0 ? 0x01 : 0) |
		                  ((span.odd & 4) != 0 ? 0x20 : 0) |
		                  ((span.odd & 2) != 0 ? 0x10 : 0);
		const int first = span.uncompressed > kNapsChunkSize ? static_cast<int>(span.first) : 0;
		const auto status = ps5::kraken_decode_block(payload.data(), payload.size(), flags, first,
		                                             slot->data.data(), slot->data.size());
		if (status != ps5::KrakenStatus::Success) {
			slot->index = std::numeric_limits<uint64_t>::max();
			return nullptr;
		}
		return slot->data.data();
	}

	ReadFunction                   m_stored;
	uint64_t                       m_stored_size = 0;
	uint64_t                       m_size        = 0;
	std::vector<Span>              m_spans;
	std::array<CacheBlock, kNapsCacheBlocks> m_cache;
	uint64_t                       m_age = 0;
};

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
		if (node.from_virtual) {
			std::memcpy(data, node.virtual_data.data() + offset, requested);
			return requested;
		}
		if (node.from_cnt) {
			return ReadHost(node.cnt_offset + offset, requested, data) ? requested : 0;
		}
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
		bool                  from_cnt     = false;
		bool                  from_virtual = false;
		uint64_t              cnt_offset   = 0;
		std::string           virtual_data;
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
		if (m_naps) {
			return m_naps->Read(offset, size, output);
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
			if (!ReadPackage()) {
				return false;
			}
			AddPackageMetadata();
			return true;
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
				if (format->ppr_direct) {
					if (0x60u + 8u > stride) {
						return false;
					}
					inode.ppr_direct  = true;
					inode.data_offset = Load64(record + 0x60);
					inode.block_count = static_cast<uint32_t>(
					    (inode.size + layout.block_size - 1) / layout.block_size);
					inode.first_block =
					    static_cast<int64_t>(inode.data_offset / layout.block_size);
				} else if (format->signed_inode) {
					const uint32_t entry_stride = format->pointer_size;
					for (uint32_t i = 0; i < 17; ++i) {
						const uint32_t off = format->header + i * entry_stride;
						if (off + (format->wide_block ? 8u : 4u) > stride) {
							break;
						}
						inode.blocks[i] =
						    format->wide_block
						        ? static_cast<int64_t>(Load64(record + off))
						        : static_cast<int64_t>(Load32(record + off));
						inode.has_table = true;
					}
					inode.first_block = inode.blocks[0];
				} else {
					if (0x64u + 4u > stride) {
						return false;
					}
					inode.first_block = static_cast<int64_t>(Load32(record + 0x64));
				}

				const auto file_type = inode.mode & 0xF000u;
				if (file_type == 0x4000u || file_type == 0x8000u) {
					const bool pointer_ok =
					    inode.ppr_direct
					        ? (inode.data_offset <= image_limit &&
					           inode.size <= image_limit - inode.data_offset)
					        : (inode.first_block >= 0 &&
					           static_cast<uint64_t>(inode.first_block) < layout.block_count);
					if (inode.size >
					        static_cast<uint64_t>(inode.block_count) * layout.block_size ||
					    (inode.size != 0 && (inode.block_count == 0 || !pointer_ok))) {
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
		if (inode.size > kMaxExfatDirectory ||
		    (!inode.ppr_direct && inode.first_block < 0) || inode.block_count == 0 ||
		    inode.size > static_cast<uint64_t>(inode.block_count) * block_size ||
		    inode.size > std::numeric_limits<size_t>::max()) {
			return false;
		}
		std::vector<uint8_t> bytes(static_cast<size_t>(inode.size));
		const auto           base = inode.ppr_direct
		                                ? inode.data_offset
		                                : static_cast<uint64_t>(inode.first_block) * block_size;
		if (!read(base, bytes.size(), bytes.data())) {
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

	bool ReadPfsFile(const PfsLayout& layout, uint32_t inode_id, const ReadFunction& read,
	                 uint64_t max_size, std::vector<uint8_t>& output, std::string& error) {
		if (inode_id >= layout.inodes.size()) {
			error = "NAPS layout inode is out of range";
			return false;
		}
		const auto& inode = layout.inodes[inode_id];
		if (inode.size == 0 || inode.size > max_size ||
		    inode.size > std::numeric_limits<size_t>::max()) {
			error = "NAPS layout file is too large";
			return false;
		}
		output.resize(static_cast<size_t>(inode.size));
		if (inode.ppr_direct) {
			if (!read(inode.data_offset, output.size(), output.data())) {
				error = "cannot read the NAPS layout file";
				return false;
			}
			return true;
		}
		if (!inode.has_table || layout.format == nullptr) {
			if (inode.first_block < 0 ||
			    !read(static_cast<uint64_t>(inode.first_block) * layout.block_size,
			          output.size(), output.data())) {
				error = "cannot read the NAPS layout file";
				return false;
			}
			return true;
		}

		const uint32_t direct_count = 12;
		const uint32_t pointer_size = layout.format->pointer_size;
		const uint32_t entry_stride = pointer_size;
		const uint32_t pointer_bytes = layout.format->wide_block ? 8u : 4u;
		const uint64_t per          = layout.block_size / entry_stride;
		if (per == 0) {
			error = "invalid PFS indirect block geometry";
			return false;
		}
		const auto pointer_at = [&](const std::vector<uint8_t>& block, uint64_t index) {
			const auto off = 32 + index * entry_stride;
			if (off + pointer_bytes > block.size()) {
				return static_cast<int64_t>(-1);
			}
			return pointer_bytes == 8
			           ? static_cast<int64_t>(Load64(block.data() + off))
			           : static_cast<int64_t>(Load32(block.data() + off));
		};
		const auto block_at = [&](uint64_t logical) -> int64_t {
			if (logical < direct_count) {
				return inode.blocks[logical];
			}
			const auto rel = logical - direct_count;
			std::vector<uint8_t> indirect(layout.block_size);
			if (rel < per) {
				const auto ib = inode.blocks[direct_count];
				if (ib <= 0 ||
				    !read(static_cast<uint64_t>(ib) * layout.block_size, indirect.size(),
				          indirect.data())) {
					return -1;
				}
				return pointer_at(indirect, rel);
			}
			const auto dbl = rel - per;
			const auto ib2 = inode.blocks[direct_count + 1];
			if (ib2 <= 0 ||
			    !read(static_cast<uint64_t>(ib2) * layout.block_size, indirect.size(),
			          indirect.data())) {
				return -1;
			}
			const auto level1 = pointer_at(indirect, dbl / per);
			if (level1 <= 0 ||
			    !read(static_cast<uint64_t>(level1) * layout.block_size, indirect.size(),
			          indirect.data())) {
				return -1;
			}
			return pointer_at(indirect, dbl % per);
		};

		const auto block_count = (inode.size + layout.block_size - 1) / layout.block_size;
		for (uint64_t block = 0; block < block_count; ++block) {
			const auto physical = block_at(block);
			if (physical <= 0) {
				error = "NAPS layout block pointer is invalid";
				return false;
			}
			const auto offset = block * layout.block_size;
			const auto bytes  = static_cast<size_t>(
			    std::min<uint64_t>(layout.block_size, inode.size - offset));
			if (!read(static_cast<uint64_t>(physical) * layout.block_size, bytes,
			          output.data() + offset)) {
				error = "cannot read the NAPS layout file";
				return false;
			}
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
		const auto version = Load64(header.data());
		if ((version != 1 && version != 2) || Load64(header.data() + 8) != kPfsMagic) {
			error = "invalid PFS superblock";
			return false;
		}
		const auto block_size   = Load32(header.data() + 0x20);
		const auto inode_count  = Load64(header.data() + 0x30);
		const auto block_count  = Load64(header.data() + 0x38);
		const auto inode_blocks = Load64(header.data() + 0x40);
		const auto mode         = Load16(header.data() + 0x1C);
		const auto inode_start  = Load64(header.data() + 0xE8);
		const bool relocated = (mode & 0x10u) != 0 && inode_start > 0 &&
		                       block_size != 0 && inode_start <= image_limit / block_size;
		if (block_size < 0x1000 || block_size > 0x100000 ||
		    (block_size & (block_size - 1)) != 0 || inode_count == 0 ||
		    inode_count > kMaxPfsInodes || inode_blocks == 0 ||
		    block_count < inode_blocks + 1 || superblock_offset > image_limit ||
		    (!relocated && block_size > image_limit - superblock_offset) ||
		    block_count > image_limit / block_size) {
			error = "invalid PFS geometry";
			return false;
		}
		const auto inode_table =
		    relocated ? inode_start * block_size : superblock_offset + block_size;

		std::vector<const InodeFormat*> candidates;
		if ((mode & 0x10u) != 0) {
			candidates = {&kPprDirectFormat};
		} else if (!allow_signed) {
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
				    inode.size > kMaxExfatDirectory || inode.first_block < 0 ||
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
			    child_inode.ppr_direct
			        ? child_inode.data_offset
			        : static_cast<uint64_t>(child_inode.first_block) * layout.block_size;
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
		if (inode.size == 0 || inode.first_block < 0 || inode.block_count == 0) {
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

	void AddPackageMetadata() {
		std::array<uint8_t, 0x100> fih {};
		if (!ReadHost(0, fih.size(), fih.data()) || Load32(fih.data()) != kFihMagic) {
			return;
		}
		const auto cnt_off = Load64(fih.data() + 0x58);
		if (cnt_off == 0 || cnt_off + 0x5A0 > m_file.Size()) {
			return;
		}
		std::array<uint8_t, 0x5A0> header {};
		if (!ReadHost(cnt_off, header.size(), header.data()) ||
		    std::memcmp(header.data(), "\x7F" "CNT", 4) != 0) {
			return;
		}
		const auto count     = LoadBe32(header.data() + 0x10);
		const auto table_off = LoadBe32(header.data() + 0x18);
		if (count == 0 || count > 100000 ||
		    cnt_off + table_off + static_cast<uint64_t>(count) * 32 > m_file.Size()) {
			return;
		}
		std::vector<uint8_t> table(static_cast<size_t>(count) * 32);
		if (!ReadHost(cnt_off + table_off, table.size(), table.data())) {
			return;
		}
		bool     have_icon  = false;
		bool     have_param = false;
		bool     have_snd0  = false;
		uint64_t icon_off   = 0;
		uint64_t icon_size  = 0;
		uint64_t param_off  = 0;
		uint64_t param_size = 0;
		uint64_t snd0_off   = 0;
		uint64_t snd0_size  = 0;
		for (uint32_t i = 0; i < count; ++i) {
			const auto* p = table.data() + static_cast<size_t>(i) * 32;
			if ((LoadBe32(p + 8) & 0x80000000u) != 0) {
				continue;
			}
			const auto id   = LoadBe32(p);
			const auto off  = LoadBe32(p + 16);
			const auto size = LoadBe32(p + 20);
			if (off == 0 || size == 0 || cnt_off + off + size > m_file.Size()) {
				continue;
			}
			if (id == 0x1200) {
				have_icon = true;
				icon_off  = cnt_off + off;
				icon_size = size;
			} else if (id == 0x2000) {
				have_param = true;
				param_off  = cnt_off + off;
				param_size = size;
			} else if (id == 0x1240) {
				have_snd0 = true;
				snd0_off  = cnt_off + off;
				snd0_size = size;
			}
		}

		uint64_t sys_id = 0;
		const auto sys_it = m_paths.find("sce_sys");
		if (sys_it == m_paths.end()) {
			Node dir;
			dir.name    = "sce_sys";
			dir.path    = "sce_sys";
			dir.is_file = false;
			sys_id     = m_nodes.size();
			m_nodes.push_back(std::move(dir));
			m_paths.emplace("sce_sys", sys_id);
			m_nodes[0].children.push_back(sys_id);
		} else {
			sys_id = sys_it->second;
		}

		const auto add_node = [&](Node node) {
			const auto id = m_nodes.size();
			m_paths.emplace(node.path, id);
			m_nodes[sys_id].children.push_back(id);
			m_nodes.push_back(std::move(node));
		};
		if (have_icon && !m_paths.contains("sce_sys/icon0.png")) {
			Node icon;
			icon.name       = "icon0.png";
			icon.path       = "sce_sys/icon0.png";
			icon.size       = icon_size;
			icon.is_file    = true;
			icon.from_cnt   = true;
			icon.cnt_offset = icon_off;
			add_node(std::move(icon));
		}
		if (have_param && !m_paths.contains("sce_sys/param.json")) {
			Node param;
			param.name       = "param.json";
			param.path       = "sce_sys/param.json";
			param.size       = param_size;
			param.is_file    = true;
			param.from_cnt   = true;
			param.cnt_offset = param_off;
			add_node(std::move(param));
		}
		if (have_snd0 && !m_paths.contains("sce_sys/snd0.at9")) {
			Node snd0;
			snd0.name       = "snd0.at9";
			snd0.path       = "sce_sys/snd0.at9";
			snd0.size       = snd0_size;
			snd0.is_file    = true;
			snd0.from_cnt   = true;
			snd0.cnt_offset = snd0_off;
			add_node(std::move(snd0));
		}

		char content_id[0x31] = {};
		std::memcpy(content_id, header.data() + 0x40, 0x30);
		std::string cid(content_id);
		std::string title_id;
		if (cid.size() >= 16 && cid[6] == '-' && cid[16] == '_') {
			title_id = cid.substr(7, 9);
		}
		auto escape = [](const std::string& value) {
			std::string out;
			for (const auto ch: value) {
				if (ch == '"' || ch == '\\') {
					out.push_back('\\');
				}
				out.push_back(ch);
			}
			return out;
		};
		std::string json = "{\"contentId\":\"" + escape(cid) + "\"";
		if (!title_id.empty()) {
			json += ",\"titleId\":\"" + escape(title_id) + "\"";
		}
		json += "}";
		if (!m_paths.contains("sce_sys/param.json")) {
			Node param;
			param.name         = "param.json";
			param.path         = "sce_sys/param.json";
			param.size         = json.size();
			param.is_file      = true;
			param.from_virtual = true;
			param.virtual_data = std::move(json);
			add_node(std::move(param));
		}
	}

	bool TryReadNaps(const PfsLayout& layout, const PfsDirent* layout_file, uint64_t pfs_base,
	                 const ReadFunction& read) {
		if (layout_file == nullptr || m_payload_size < 0x30) {
			return false;
		}
		std::array<uint8_t, 0x30> header {};
		if (!ReadHost(m_payload_offset, header.size(), header.data())) {
			return false;
		}
		if (Load32(header.data()) == 0x43534650u ||
		    (IsPfsVersion(Load64(header.data())) && Load64(header.data() + 8) == kPfsMagic) ||
		    std::memcmp(header.data() + 3, "EXFAT   ", 8) == 0) {
			return false;
		}
		std::vector<uint8_t> layout_bytes;
		std::string          error;
		if (!ReadPfsFile(layout, layout_file->inode, read, kMaxNapsLayout, layout_bytes, error)) {
			return false;
		}
		auto naps = std::make_unique<NapsImage>();
		if (!naps->Init(
		        [this](uint64_t offset, size_t size, void* data) {
			        return ReadHost(m_payload_offset + offset, size, data);
		        },
		        m_payload_size, layout_bytes, error)) {
			return false;
		}
		m_naps       = std::move(naps);
		m_image_size = m_naps->Size();
		if (!ReadInnerPfs()) {
			m_naps.reset();
			m_image_size = m_payload_size;
			return false;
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
		const PfsDirent* layout_file = nullptr;
		for (const auto& entry: layout.root_entries) {
			const auto folded_name = FoldAscii(entry.name);
			if (entry.type == 2 && folded_name == "pfs_image.dat") {
				payload = &entry;
			}
			if (entry.type == 2 && folded_name == "naps_pkg_layout.dat") {
				layout_file = &entry;
			}
		}
		if (payload != nullptr) {
			if (!SetPayloadFromInode(layout, payload->inode, pfs_base)) {
				return false;
			}
			if (TryReadNaps(layout, layout_file, pfs_base, read)) {
				return true;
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
			const PfsDirent* layout_file  = nullptr;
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
				if (folded_name == "naps_pkg_layout.dat") {
					layout_file = &entry;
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
				if (TryReadNaps(layout, layout_file, pfs_base, read)) {
					return true;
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
		if (probe >= 0x10 && IsPfsVersion(Load64(header.data())) &&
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
			if (IsPfsVersion(Load64(scan.data() + i)) &&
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
		if (IsPfsVersion(Load64(header.data())) &&
		    Load64(header.data() + 8) == kPfsMagic) {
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
		if (m_image_size == 0 || (!m_pfsc && !m_naps && m_image_size > m_payload_size)) {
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
					if (!IsPfsVersion(Load64(tail.data() + i)) ||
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
	std::unique_ptr<NapsImage> m_naps;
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
