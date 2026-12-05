#pragma once

#include "core/sha256.h"
#include "runtime/contract/continuation_checkpoint.h"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <map>

namespace ninfer::test::durable {
using namespace runtime;
using Json = nlohmann::json;
namespace fs = std::filesystem;

inline void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
inline Json load(const fs::path& p) { std::ifstream f(p); return Json::parse(f); }
inline void save(const fs::path& p, const Json& data) {
    std::ofstream f(p); f << data; f.close(); require(f.good(), "writing gate metadata failed");
}

class Writer : public ContinuationCheckpointWriter {
public:
    explicit Writer(fs::path root = {}) : root_(std::move(root)) {}
    bool write_file(std::string_view name, std::uint64_t offset, std::uint64_t size,
                    std::span<const std::byte> chunk, std::uint32_t align) override {
        auto [it, first] = files_.try_emplace(std::string(name));
        auto& f = it->second;
        if (first) {
            f.size = size; f.align = align;
            if (!root_.empty()) {
                fs::create_directories((root_ / name).parent_path());
                f.out.open(root_ / name, std::ios::binary);
            }
        }
        if (size != f.size || align != f.align || offset != f.pos || offset > size ||
            chunk.size() > size - offset) return false;
        if (!root_.empty() && !f.out.write(reinterpret_cast<const char*>(chunk.data()), chunk.size()))
            return false;
        f.hash.update(chunk); f.pos += chunk.size(); return true;
    }
    bool finish() override {
        for (auto& [path, f] : files_) {
            if (f.size != f.pos) return false;
            if (!root_.empty()) { f.out.close(); if (!f.out) return false; }
            inventory[path] = {f.size, f.align, crypto::sha256_hex(f.hash.finish())};
        }
        if (!root_.empty()) save(root_ / "inventory.json", inventory);
        return true;
    }
    Json inventory;
private:
    struct File {
        std::ofstream out;
        crypto::Sha256 hash;
        std::uint64_t pos = 0, size = 0;
        std::uint32_t align = 0;
    };
    std::map<std::string, File> files_;
    fs::path root_;
};

class Reader : public ContinuationCheckpointReader {
public:
    explicit Reader(fs::path root) : root_(std::move(root)) {
        for (const auto& [path, value] : load(root_ / "inventory.json").get<Json::object_t>()) {
            auto& f = files_[path];
            f.desc = {path, value.at(0), value.at(2), value.at(1)};
            f.in.open(root_ / path, std::ios::binary);
            require(f.in.good() && fs::file_size(root_ / path) == f.desc.bytes,
                    "gate payload missing or truncated");
        }
    }
    std::optional<std::uint64_t> file_size(std::string_view name) const override {
        const auto p = file_descriptor(name);
        return p ? std::optional{p->bytes} : std::nullopt;
    }
    std::optional<DurablePayload> file_descriptor(std::string_view name) const override {
        const auto it = files_.find(name);
        return it == files_.end() ? std::nullopt : std::optional{it->second.desc};
    }
    bool read_file(std::string_view name, std::uint64_t offset,
                   std::span<std::byte> chunk) const override {
        auto& f = files_.at(std::string(name));
        if (f.pos != offset || f.pos > f.desc.bytes || chunk.size() > f.desc.bytes - f.pos)
            return fail(DurableReason::PayloadSizeMismatch);
        if (!f.in.read(reinterpret_cast<char*>(chunk.data()), chunk.size()))
            return fail(DurableReason::IoUnavailable);
        f.hash.update(chunk); f.pos += chunk.size();
        if (f.pos == f.desc.bytes && crypto::sha256_hex(f.hash.finish()) != f.desc.sha256)
            return fail(DurableReason::PayloadDigestMismatch);
        return true;
    }
    bool verify_complete() const override {
        for (const auto& [_, f] : files_)
            if (f.pos != f.desc.bytes) return fail(DurableReason::PayloadSizeMismatch);
        return failure_ == DurableReason::None;
    }
    DurableReason failure_reason() const noexcept override { return failure_; }
    std::shared_ptr<const ContinuationCheckpointReader> fresh_reader() const override {
        return std::make_shared<Reader>(root_);
    }
private:
    struct File {
        DurablePayload desc;
        std::ifstream in;
        crypto::Sha256 hash;
        std::uint64_t pos = 0;
    };
    bool fail(DurableReason r) const { failure_ = r; return false; }
    fs::path root_;
    mutable std::map<std::string, File, std::less<>> files_;
    mutable DurableReason failure_ = DurableReason::None;
};
} // namespace ninfer::test::durable
