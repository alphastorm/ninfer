#pragma once

#include "core/price_refusal.h"
#include "core/sha256.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <link.h>
#include <map>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <vector>

namespace ninfer::models::speculative {

struct LoadedBuild {
    std::string executable;
    std::map<std::string, std::string> libraries; // ELF SONAME -> content digest
};

namespace detail {
struct Mapping { unsigned long begin, end; dev_t device; ino_t inode; };

inline Mapping parse_mapping(const std::string& line) {
    unsigned long begin, end, inode;
    unsigned maj, min;
    if (std::sscanf(line.c_str(), "%lx-%lx %*s %*s %x:%x %lu",
                    &begin, &end, &maj, &min, &inode) != 5)
        throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                     "cannot parse executable mappings");
    return {begin, end, makedev(maj, min), inode};
}

// Older OverlayFS reports the underlying file in maps and the overlay inode in
// stat. Map the *opened descriptor* too: both live VMAs now name the file in
// the same kernel identity space. A live mapping holds its inode generation;
// unlink/rename cannot recycle it, even for a byte-identical replacement.
inline bool mapped_as(int fd, dev_t device, ino_t inode) {
    void* page = ::mmap(nullptr, 1, PROT_NONE, MAP_PRIVATE, fd, 0);
    if (page == MAP_FAILED) {
        if (errno == ENOMEM) throw std::bad_alloc();
        return false;
    }
    const auto unmap = [](void* p) { ::munmap(p, 1); };
    std::unique_ptr<void, decltype(unmap)> mapping(page, unmap);
    const auto address = reinterpret_cast<unsigned long>(page);
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        const auto m = parse_mapping(line);
        if (m.begin <= address && address < m.end)
            return m.device == device && m.inode == inode;
    }
    return false;
}

inline std::string image_digest(const char* path, dev_t device, ino_t inode) {
    const auto close = [](std::FILE* file) { std::fclose(file); };
    std::unique_ptr<std::FILE, decltype(close)> file(std::fopen(path, "rb"), close);
    if (!file && errno == ENOMEM) throw std::bad_alloc();
    struct stat st{};
    if (!file || ::fstat(::fileno(file.get()), &st) ||
        ((st.st_dev != device || st.st_ino != inode) && !mapped_as(::fileno(file.get()), device, inode)))
        throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                     "cannot identify a mapped build image");
    crypto::Sha256 hash;
    std::array<std::byte, 64 * 1024> buffer;
    while (const auto n = std::fread(buffer.data(), 1, buffer.size(), file.get()))
        hash.update(std::span(buffer).first(n));
    if (std::ferror(file.get()))
        throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                     "cannot read a mapped build image");
    return crypto::sha256_hex(hash.finish());
}

// Use the ELF identity even if installed under a different basename.
inline std::string_view library_name(const dl_phdr_info& image) {
    for (const auto& h : std::span(image.dlpi_phdr, image.dlpi_phnum)) {
        if (h.p_type != PT_DYNAMIC) continue;
        auto* entry = reinterpret_cast<const ElfW(Dyn)*>(image.dlpi_addr + h.p_vaddr);
        ElfW(Addr) strings = 0;
        std::size_t offset = 0;
        for (; entry->d_tag != DT_NULL; ++entry) {
            if (entry->d_tag == DT_STRTAB) strings = entry->d_un.d_ptr;
            if (entry->d_tag == DT_SONAME) offset = entry->d_un.d_val;
        }
        if (strings && offset) {
            // glibc normally relocates DT_STRTAB in place, unless the dynamic
            // section is read-only (e.g. a prelinked object).
            if (strings < image.dlpi_addr) strings += image.dlpi_addr;
            return reinterpret_cast<const char*>(strings + offset);
        }
    }
    const std::string_view path(image.dlpi_name);
    return path.substr(path.rfind('/') + 1);
}
} // namespace detail

// Hash files, not relocated memory or build labels. Verify the opened inode against
// the kernel's executable mapping so an on-disk package replacement cannot attest
// to code different from the code this process is running.
inline LoadedBuild loaded_build() {
    std::vector<detail::Mapping> mappings;
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        const auto m = detail::parse_mapping(line);
        if (m.inode) mappings.push_back(m);
    }
    if (!maps.eof())
        throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                     "cannot read executable mappings");
    struct Image { std::string name, path; unsigned long address; };
    struct Inventory {
        std::vector<Image> images;
        std::exception_ptr failure;
    } inventory;
    ::dl_iterate_phdr([](dl_phdr_info* image, std::size_t, void* data) noexcept {
        auto& inventory = *static_cast<Inventory*>(data);
        const bool executable = !*image->dlpi_name;
        if (!executable && image->dlpi_addr == ::getauxval(AT_SYSINFO_EHDR)) return 0;
        const auto name = executable ? std::string_view{} : detail::library_name(*image);
        if (!executable && !name.starts_with("libninfer_")) return 0;
        try {
            for (const auto& h : std::span(image->dlpi_phdr, image->dlpi_phnum)) {
                if (h.p_type != PT_LOAD || !h.p_filesz) continue;
                std::error_code error;
                auto path = executable ? std::filesystem::read_symlink("/proc/self/exe", error).string()
                                       : image->dlpi_name;
                if (error)
                    throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                                 "cannot locate the mapped executable");
                inventory.images.push_back({std::string(name), std::move(path),
                                            image->dlpi_addr + h.p_vaddr});
                return 0;
            }
            throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                         "mapped build image has no load segment");
        } catch (...) {
            inventory.failure = std::current_exception(); // Never unwind through the loader.
            return 1;
        }
    }, &inventory);
    if (inventory.failure) std::rethrow_exception(inventory.failure);
    LoadedBuild build;
    for (const auto& image : inventory.images) {
        const auto m = std::ranges::find_if(mappings, [&](const detail::Mapping& m) {
            return m.begin <= image.address && image.address < m.end;
        });
        if (m == mappings.end())
            throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                         "build image has no verified mapping");
        auto digest = detail::image_digest(image.path.c_str(), m->device, m->inode);
        if (image.name.empty()) build.executable = std::move(digest);
        else if (!build.libraries.emplace(image.name, std::move(digest)).second)
            throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                         "ambiguous mapped ninfer library");
    }
    if (build.executable.empty())
        throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedBuild,
                                     "cannot identify executable");
    return build;
}
} // namespace ninfer::models::speculative
