#include "core/gzimg_format.h"
#include <cstring>

namespace ghazal {
namespace {

class BinWriter {
public:
    void write_u8(uint8_t v) { buf_.push_back(v); }
    void write_u32(uint32_t v) {
        for (int i = 0; i < 4; ++i) buf_.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
    }
    void write_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) buf_.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
    }
    void write_bytes(const uint8_t* p, size_t n) {
        if (n > 0) buf_.insert(buf_.end(), p, p + n);
    }
    void write_str(const std::string& s) {
        write_u32(static_cast<uint32_t>(s.size()));
        write_bytes(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    std::vector<uint8_t> take() { return std::move(buf_); }

private:
    std::vector<uint8_t> buf_;
};

class BinReader {
public:
    BinReader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    bool read_u8(uint8_t& out) {
        if (pos_ + 1 > n_) return false;
        out = p_[pos_++];
        return true;
    }
    bool read_u32(uint32_t& out) {
        if (pos_ + 4 > n_) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) out |= static_cast<uint32_t>(p_[pos_++]) << (i * 8);
        return true;
    }
    bool read_u64(uint64_t& out) {
        if (pos_ + 8 > n_) return false;
        out = 0;
        for (int i = 0; i < 8; ++i) out |= static_cast<uint64_t>(p_[pos_++]) << (i * 8);
        return true;
    }
    bool read_bytes(uint8_t* out, size_t len) {
        if (pos_ + len > n_) return false;
        if (len > 0) std::memcpy(out, p_ + pos_, len);
        pos_ += len;
        return true;
    }
    bool read_str(std::string& out, size_t max_len = 16384) {
        uint32_t sz = 0;
        if (!read_u32(sz) || sz > max_len || pos_ + sz > n_) return false;
        out.assign(reinterpret_cast<const char*>(p_ + pos_), sz);
        pos_ += sz;
        return true;
    }

private:
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
};

constexpr uint32_t kMetaBlobMagic = 0x4D5A4731U;  // 'GZM1'

}  // namespace

int zstd_level_for(GzCompression mode) noexcept {
    switch (mode) {
        case kCompressNone: return 0;
        case kCompressZstdFast: return 1;
        case kCompressZstdBal: return 5;
        case kCompressZstdMax: return 9;
        case kCompressZstdUltraFast: return -2;
    }
    return 5;
}

std::vector<uint8_t> serialize_disk_meta(const GzDiskMeta& meta) {
    BinWriter w;
    w.write_u32(kMetaBlobMagic);
    w.write_u64(meta.source_disk_bytes);
    w.write_u32(meta.sector_size);
    w.write_u32(static_cast<uint32_t>(meta.style));
    w.write_u32(meta.mbr_signature);
    w.write_bytes(meta.gpt_disk_guid.data(), meta.gpt_disk_guid.size());
    w.write_str(meta.disk_model);
    w.write_str(meta.os_description);
    w.write_u32(static_cast<uint32_t>(meta.mbr_and_gpt_header_blob.size()));
    w.write_bytes(meta.mbr_and_gpt_header_blob.data(), meta.mbr_and_gpt_header_blob.size());
    w.write_u32(static_cast<uint32_t>(meta.partitions.size()));
    for (const auto& p : meta.partitions) {
        w.write_u32(p.index);
        w.write_u64(p.offset_bytes);
        w.write_u64(p.size_bytes);
        w.write_u64(p.used_bytes);
        w.write_u32(p.sector_size);
        w.write_u32(p.mbr_type);
        w.write_u8(p.boot_active ? 1 : 0);
        w.write_bytes(p.gpt_type_guid.data(), p.gpt_type_guid.size());
        w.write_bytes(p.gpt_part_guid.data(), p.gpt_part_guid.size());
        w.write_u64(p.gpt_attributes);
        w.write_u32(static_cast<uint32_t>(p.role));
        w.write_str(p.fs_type);
        w.write_str(p.label);
        w.write_str(p.letter);
        w.write_u8(p.used_bitmap_mode ? 1 : 0);
        w.write_u64(p.payload_uncompressed_bytes);
        w.write_bytes(p.payload_sha256.data(), p.payload_sha256.size());
    }
    return w.take();
}

bool deserialize_disk_meta(const uint8_t* data, size_t len, GzDiskMeta& out) {
    if (!data || len < 16) return false;
    BinReader r(data, len);
    uint32_t magic = 0;
    if (!r.read_u32(magic) || magic != kMetaBlobMagic) return false;

    uint32_t style_u32 = 0;
    if (!r.read_u64(out.source_disk_bytes) ||
        !r.read_u32(out.sector_size) ||
        !r.read_u32(style_u32) ||
        !r.read_u32(out.mbr_signature) ||
        !r.read_bytes(out.gpt_disk_guid.data(), out.gpt_disk_guid.size()) ||
        !r.read_str(out.disk_model) ||
        !r.read_str(out.os_description)) {
        return false;
    }
    out.style = static_cast<GzPartitionStyle>(style_u32);

    uint32_t hdr_blob_sz = 0;
    if (!r.read_u32(hdr_blob_sz) || hdr_blob_sz > 2U * 1024U * 1024U) return false;
    out.mbr_and_gpt_header_blob.resize(hdr_blob_sz);
    if (!r.read_bytes(out.mbr_and_gpt_header_blob.data(), hdr_blob_sz)) return false;

    uint32_t part_count = 0;
    if (!r.read_u32(part_count) || part_count > 128U) return false;
    out.partitions.clear();
    out.partitions.reserve(part_count);

    for (uint32_t i = 0; i < part_count; ++i) {
        GzPartitionMeta p;
        uint8_t active_b = 0, bitmap_b = 0;
        uint32_t role_u32 = 0;
        if (!r.read_u32(p.index) ||
            !r.read_u64(p.offset_bytes) ||
            !r.read_u64(p.size_bytes) ||
            !r.read_u64(p.used_bytes) ||
            !r.read_u32(p.sector_size) ||
            !r.read_u32(p.mbr_type) ||
            !r.read_u8(active_b) ||
            !r.read_bytes(p.gpt_type_guid.data(), p.gpt_type_guid.size()) ||
            !r.read_bytes(p.gpt_part_guid.data(), p.gpt_part_guid.size()) ||
            !r.read_u64(p.gpt_attributes) ||
            !r.read_u32(role_u32) ||
            !r.read_str(p.fs_type) ||
            !r.read_str(p.label) ||
            !r.read_str(p.letter) ||
            !r.read_u8(bitmap_b) ||
            !r.read_u64(p.payload_uncompressed_bytes) ||
            !r.read_bytes(p.payload_sha256.data(), p.payload_sha256.size())) {
            return false;
        }
        p.boot_active = (active_b != 0);
        p.used_bitmap_mode = (bitmap_b != 0);
        p.role = static_cast<GzPartitionRole>(role_u32);
        out.partitions.push_back(std::move(p));
    }
    return true;
}

std::vector<uint8_t> serialize_chunk_index(const std::vector<GzChunkIndexEntry>& entries) {
    std::vector<uint8_t> out(entries.size() * sizeof(GzChunkIndexEntry));
    if (!entries.empty()) {
        std::memcpy(out.data(), entries.data(), out.size());
    }
    return out;
}

bool deserialize_chunk_index(const uint8_t* data, size_t len, uint32_t count,
                             std::vector<GzChunkIndexEntry>& out) {
    if (count == 0) {
        out.clear();
        return true;
    }
    const size_t expected = static_cast<size_t>(count) * sizeof(GzChunkIndexEntry);
    if (!data || len < expected) return false;
    out.resize(count);
    std::memcpy(out.data(), data, expected);
    return true;
}

}  // namespace ghazal
