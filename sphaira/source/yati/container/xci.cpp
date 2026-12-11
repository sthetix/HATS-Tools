#include "yati/container/xci.hpp"
#include "defines.hpp"
#include "log.hpp"

#include <cstring>
#include <utility>

namespace sphaira::yati::container {
namespace {

#define XCI_MAGIC std::byteswap(0x48454144)
#define HFS0_MAGIC 0x30534648
#define HFS0_ROOT_HEADER_OFFSET 0xF000
#define HFS0_ROOT_HEADER_OFFSET_WITH_KEY_AREA (HFS0_ROOT_HEADER_OFFSET + 0x1000)

} // namespace

auto Xci::Hfs0::GetHfs0Data() const -> std::vector<u8> {
    s64 off = 0;
    std::vector<u8> out(GetHfs0Size());

    std::memcpy(out.data() + off, &header, sizeof(header));
    off += sizeof(header);

    std::memcpy(out.data() + off, file_table.data(), file_table.size() * sizeof(Hfs0FileTableEntry));
    off += file_table.size() * sizeof(Hfs0FileTableEntry);

    for (auto& str : string_table) {
        std::memcpy(out.data() + off, str.data(), str.length());
        off += str.length() + 1;
    }

    return out;
}

Result Xci::GetRootHfs0(Hfs0& out, s64& out_offset) {
    // try and get root at normal offset.
    s64 offset = HFS0_ROOT_HEADER_OFFSET;
    auto rc = Hfs0GetPartition(m_source, offset, out);
    if (rc == Result_XciBadMagic) {
        // otherwise, try and again as maybe the key area pre-prended.
        offset = HFS0_ROOT_HEADER_OFFSET_WITH_KEY_AREA;
        rc = Hfs0GetPartition(m_source, offset, out);
    }

    if (R_SUCCEEDED(rc)) {
        out_offset = offset;
    }

    return rc;
}

Result Xci::GetRoot(Root& out) {
    Root root;
    R_TRY(GetRootHfs0(root.hfs0, root.hfs0_offset));

    for (u32 i = 0; i < root.hfs0.header.total_files; i++) {
        Partition partition{root.hfs0.string_table[i]};
        R_TRY(ReadPartitionFromHfs0(m_source, root.hfs0, i, partition));
        root.partitions.emplace_back(partition);
    }

    out = std::move(root);
    R_SUCCEED();
}

Result Xci::GetCollections(Collections& out) {
    // only read the secure partition, as the other partitions are not
    // needed for installing and can be very large (the update partition
    // alone can be hundreds of MB) on stream sources such as MTP.
    Hfs0 root;
    s64 root_offset;
    R_TRY(GetRootHfs0(root, root_offset));
    log_write("[XCI] got root partition: 0x%lX\n", root_offset);

    u32 secure_index{};
    bool found = false;
    for (u32 i = 0; i < root.string_table.size(); i++) {
        if (root.string_table[i] == "secure") {
            secure_index = i;
            found = true;
            break;
        }
    }

    R_UNLESS(found, Result_XciSecurePartitionNotFound);

    Partition partition{root.string_table[secure_index]};
    R_TRY(ReadPartitionFromHfs0(m_source, root, secure_index, partition));
    out = std::move(partition.collections);
    R_SUCCEED();
}

Result Xci::Hfs0GetPartition(source::Base* source, s64 off, Hfs0& out) {
    constexpr u32 MAX_FILES = 0x10000;
    constexpr u32 MAX_STRING_TABLE_SIZE = 0x100000;
    out = Hfs0{};
    u64 bytes_read;

    // get header
    R_TRY(source->Read(std::addressof(out.header), off, sizeof(out.header), std::addressof(bytes_read)));
    log_write("checking magic: %X vs %X\n", out.header.magic, HFS0_MAGIC);
    R_UNLESS(out.header.magic == HFS0_MAGIC, Result_XciBadMagic);
    R_UNLESS(bytes_read == sizeof(out.header), Result_XciBadMagic);
    R_UNLESS(out.header.total_files <= MAX_FILES, Result_XciBadMagic);
    R_UNLESS(out.header.string_table_size <= MAX_STRING_TABLE_SIZE, Result_XciBadMagic);
    off += bytes_read;

    // get file table
    out.file_table.resize(out.header.total_files);
    const auto file_table_size = out.file_table.size() * sizeof(Hfs0FileTableEntry);
    if (file_table_size) {
        R_TRY(source->Read(out.file_table.data(), off, file_table_size, std::addressof(bytes_read)))
        R_UNLESS(bytes_read == file_table_size, Result_XciBadMagic);
        off += bytes_read;
    }

    // get string table
    std::vector<char> string_table(out.header.string_table_size);
    if (!string_table.empty()) {
        R_TRY(source->Read(string_table.data(), off, string_table.size(), std::addressof(bytes_read)))
        R_UNLESS(bytes_read == string_table.size(), Result_XciBadMagic);
        off += bytes_read;
    }

    out.string_table.reserve(out.header.total_files);
    for (u32 i = 0; i < out.header.total_files; i++) {
        const auto name_offset = out.file_table[i].name_offset;
        R_UNLESS(name_offset < string_table.size(), Result_XciBadMagic);

        const auto* name = string_table.data() + name_offset;
        const auto name_size = string_table.size() - name_offset;
        R_UNLESS(std::memchr(name, '\0', name_size), Result_XciBadMagic);

        out.string_table.emplace_back(name);
    }

    out.data_offset = off;
    R_SUCCEED();
}

Result Xci::ReadPartitionFromHfs0(source::Base* source, const Hfs0& root, u32 index, Partition& out) {
    log_write("[XCI] fetching %s partition\n", root.string_table[index].c_str());
    out.hfs0_offset = root.data_offset + root.file_table[index].data_offset;
    out.hfs0_size = root.file_table[index].data_size;

    R_TRY(Hfs0GetPartition(source, out.hfs0_offset, out.hfs0));
    log_write("[XCI] got %s partition\n", root.string_table[index].c_str());

    for (u32 i = 0; i < out.hfs0.header.total_files; i++) {
        CollectionEntry entry;
        entry.name = out.hfs0.string_table[i];
        entry.offset = out.hfs0.data_offset + out.hfs0.file_table[i].data_offset;
        entry.size = out.hfs0.file_table[i].data_size;
        out.collections.emplace_back(entry);
    }

    log_write("[XCI] read %s partition count: %zu\n", root.string_table[index].c_str(), out.collections.size());
    R_SUCCEED();
}

} // namespace sphaira::yati::container
