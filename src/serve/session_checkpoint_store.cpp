#include "serve/session_checkpoint_store.h"

#include "core/io/durable_file.h"
#include "runtime/platform/linux/io_uring_checkpoint_backend.h"

#include <sys/file.h>
#include <sys/random.h>

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>

namespace ninfer::serve {
namespace {
using io::DurableDirectory;
using io::DurableFile;
using Json = nlohmann::json;
using Reason = runtime::DurableReason;
using State = runtime::DurableExportState;
using Load = SessionCheckpointLoadState;
using File = runtime::DurablePayload;

constexpr const char* kIndex = "engine/index.cbor";
constexpr const char* kResponses = "responses.cbor";
constexpr const char* kChecksums = "checksums.json";

std::uint64_t unix_ms() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return static_cast<std::uint64_t>(std::max(ms, static_cast<decltype(ms)>(0)));
}

std::string nonce() {
    crypto::Sha256Digest noise;
    std::span<std::uint8_t> left(noise);
    while (!left.empty()) {
        const auto count = ::getrandom(left.data(), left.size_bytes(), 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::system_error(count ? errno : EIO, std::generic_category(),
                                                "allocate durable checkpoint name");
        left = left.subspan(static_cast<std::size_t>(count));
    }
    return crypto::sha256_hex(noise);
}

bool generation_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128) return false;
    bool first = true;
    for (const unsigned char byte : name) {
        const bool alpha = (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9');
        if (!alpha && (first || (byte != '-' && byte != '_'))) return false;
        first = false;
    }
    return true;
}

bool engine_data(std::string_view path) noexcept {
    constexpr std::string_view state = "engine/state/", pool = "engine/kv/";
    if (path.starts_with(state)) path.remove_prefix(state.size());
    else if (path.starts_with(pool)) path.remove_prefix(pool.size());
    else return false;
    if (!path.ends_with(".bin")) return false;
    path.remove_suffix(4);
    if (path.empty() || (path.size() > 1 && path.front() == '0')) return false;
    std::uint32_t id;
    const auto last = path.data() + path.size();
    const auto parsed = std::from_chars(path.data(), last, id);
    return parsed.ec == std::errc{} && parsed.ptr == last;
}

bool payload_path(std::string_view path) noexcept {
    return path == kResponses || path == kChecksums || path == kIndex || engine_data(path);
}

[[noreturn]] void refuse(Reason reason, const char* label) {
    throw CheckpointFailure(reason, label);
}

Reason active_reason() noexcept {
    try { throw; }
    catch (const CheckpointFailure& error) { return error.reason; }
    catch (const std::system_error& error) { return checkpoint_io_reason(error.code()); }
    catch (const std::bad_alloc&) { return Reason::Capacity; }
    catch (...) { return Reason::IoUnavailable; }
}

std::span<const std::byte> as_bytes(std::string_view value) {
    return std::as_bytes(std::span(value.data(), value.size()));
}

void add_bytes(std::uint64_t& sum, std::uint64_t bytes) {
    if (bytes > UINT64_MAX - sum) refuse(Reason::MetadataLimit, "checkpoint byte sum overflowed");
    sum += bytes;
}

std::uint64_t field(const Json& value, std::string_view key, std::uint64_t maximum = UINT64_MAX) {
    const auto& item = value.at(key);
    if (!item.is_number_unsigned() || item.get<std::uint64_t>() > maximum)
        refuse(Reason::InvalidManifest, "invalid checkpoint manifest integer");
    return item.get<std::uint64_t>();
}

std::uint64_t size_of(const struct stat& info) {
    if (!S_ISREG(info.st_mode) || info.st_size < 0)
        refuse(Reason::InvalidManifest, "checkpoint entry is not a regular file");
    return static_cast<std::uint64_t>(info.st_size);
}

DurableFile open_payload(const DurableDirectory& dir, const std::string& path) {
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? dir.open_read(path)
        : dir.directory(path.substr(0, slash)).open_read(path.substr(slash + 1));
}

template <typename Buffer>
Buffer read_bounded(const DurableFile& file, std::uint64_t limit,
                    std::optional<std::uint64_t> expected = {}) {
    const auto size = size_of(file.status());
    if (expected && size != *expected)
        refuse(Reason::PayloadSizeMismatch, "checkpoint payload changed size");
    if (size > limit || size > SIZE_MAX)
        refuse(Reason::MetadataLimit, "checkpoint metadata exceeds its bound");
    Buffer result(static_cast<std::size_t>(size), typename Buffer::value_type{});
    if (!file.read_exact(std::as_writable_bytes(std::span(result))) || size_of(file.status()) != size)
        refuse(Reason::PayloadSizeMismatch, "checkpoint payload changed size during read");
    return result;
}

void write_synced(const DurableDirectory& dir, const std::string& name, std::string_view value) {
    auto file = dir.create_file(name);
    file.write_exact(as_bytes(value));
    file.sync();
    file.close();
}

struct Current {
    std::string name;
    struct stat entry;
};

// Catalog evidence survives the last reader, without keeping its fds open or pinning storage.
struct Publication {
    Publication(Current current, struct stat directory)
        : current(std::move(current)), directory(directory) {}
    const Current current;
    const struct stat directory;
    std::atomic<Reason> corrupt{Reason::None};
    std::weak_ptr<CheckpointGeneration> pin;
};

std::optional<Current> read_current(const DurableDirectory& session) {
    auto info = session.entry("current");
    if (!info) return {};
    if (size_of(*info) > 129) refuse(Reason::InvalidManifest, "checkpoint pointer is oversized");
    auto file = session.open_read("current");
    if (!io::same_file_version(*info, file.status()))
        refuse(Reason::IoUnavailable, "checkpoint pointer changed during open");
    auto name = read_bounded<std::string>(file, 129);
    if (name.empty() || name.back() != '\n') refuse(Reason::InvalidManifest, "invalid checkpoint pointer");
    name.pop_back();
    if (!generation_name(name)) refuse(Reason::InvalidManifest, "invalid checkpoint pointer");
    return Current{std::move(name), *info};
}

Json file_json(const File& file) {
    return {{"alignment", file.alignment}, {"bytes", file.bytes}, {"path", file.path}, {"sha256", file.sha256}};
}

struct Manifest {
    std::vector<File> files;
    runtime::DurableCheckpointStats engine;
    std::uint64_t created_at = 0, records = 0, bytes = 0;
    std::string tag;
    bool replay_only = false, authenticated = false;
};

bool valid_engine_stats(const runtime::DurableCheckpointStats& stats) noexcept {
    return stats.restored_tokens > 0 && stats.restored_tokens <= stats.frontier_tokens &&
           stats.payload_bytes > 0;
}

Manifest manifest_shape(const Json& doc, const runtime::DurableLimits& limits) {
    const bool replay = doc.contains("mode");
    if (!(replay ? checkpoint_keys(doc, {"artifact_type", "schema_version", "session_sha256", "generation",
                    "created_at_unix_ms", "runtime_fingerprint", "latest_response_id", "response_records",
                    "frontier_tokens", "restored_tokens", "engine_payload_bytes", "payload_bytes", "files", "mode"})
                 : checkpoint_keys(doc, {"artifact_type", "schema_version", "session_sha256", "generation",
                    "created_at_unix_ms", "runtime_fingerprint", "latest_response_id", "response_records",
                    "frontier_tokens", "restored_tokens", "engine_payload_bytes", "payload_bytes", "files"})) ||
        doc.at("artifact_type") != "ninfer_session_checkpoint" ||
        (replay && doc.at("mode") != "responses_only") || !doc.at("files").is_array())
        refuse(Reason::InvalidManifest, "invalid checkpoint manifest shape");
    const auto& files = doc.at("files");
    if (files.size() > runtime::kDurableMaxFiles)
        refuse(Reason::InvalidManifest, "checkpoint manifest exceeds the file ceiling");
    if (files.size() > limits.max_files) refuse(Reason::MetadataLimit, "checkpoint exceeds the file budget");
    Manifest result{.engine = {
        .frontier_tokens = static_cast<std::uint32_t>(field(doc, "frontier_tokens", UINT32_MAX)),
        .restored_tokens = static_cast<std::uint32_t>(field(doc, "restored_tokens", UINT32_MAX)),
        .payload_bytes = field(doc, "engine_payload_bytes")},
        .created_at = field(doc, "created_at_unix_ms"), .records = field(doc, "response_records"),
        .bytes = field(doc, "payload_bytes"), .tag = doc.at("latest_response_id").get<std::string>(),
        .replay_only = replay};
    if (!checkpoint_response_id(result.tag) || result.records == 0)
        refuse(Reason::InvalidManifest, "invalid checkpoint Responses summary");
    std::uint64_t total = 0, engine = 0;
    bool has_responses = false, has_index = false, has_checksums = false, has_state = false;
    result.files.reserve(files.size());
    for (const auto& encoded : files) {
        if (!checkpoint_keys(encoded, {"alignment", "bytes", "path", "sha256"}))
            refuse(Reason::InvalidManifest, "invalid checkpoint file descriptor");
        File file{.path = encoded.at("path").get<std::string>(), .bytes = field(encoded, "bytes"),
            .sha256 = encoded.at("sha256").get<std::string>(),
            .alignment = static_cast<std::uint32_t>(field(encoded, "alignment", UINT32_MAX))};
        if (!payload_path(file.path) || !checkpoint_digest(file.sha256) ||
            !std::has_single_bit(file.alignment) || (!engine_data(file.path) && file.alignment != 1) ||
            (!result.files.empty() && result.files.back().path >= file.path))
            refuse(Reason::InvalidManifest, "invalid checkpoint file descriptor");
        if (!engine_data(file.path) && file.bytes > limits.staging_bytes)
            refuse(Reason::StagingLimit, "checkpoint metadata exceeds staging");
        add_bytes(total, file.bytes);
        if (file.path.starts_with("engine/")) add_bytes(engine, file.bytes);
        has_responses |= file.path == kResponses;
        has_index |= file.path == kIndex;
        has_checksums |= file.path == kChecksums;
        has_state |= file.path.starts_with("engine/state/");
        result.files.push_back(std::move(file));
    }
    if (total != result.bytes || engine != result.engine.payload_bytes || !has_responses || !has_checksums ||
        (replay ? files.size() != 2 || result.engine.frontier_tokens || result.engine.restored_tokens || engine
                : !has_index || !has_state || !valid_engine_stats(result.engine)))
        refuse(Reason::InvalidManifest, "checkpoint manifest has inconsistent inventory");
    return result;
}

Manifest read_manifest(const DurableDirectory& dir, const SessionCheckpointStoreOptions& options,
                       const CheckpointIdentity& identity, std::string_view digest, std::string_view generation) {
    const auto text = read_bounded<std::string>(dir.open_read("manifest.json"), options.limits.manifest_bytes);
    if (checkpoint_legacy_envelope(text)) refuse(Reason::IncompatibleSchema, "older checkpoint schema");
    const auto mac_info = dir.entry("manifest.mac");
    if (!mac_info && options.require_origin_auth) refuse(Reason::OriginRequired, "missing checkpoint origin");
    if (mac_info) {
        if (!options.origin_key) refuse(Reason::OriginKeyUnavailable, "checkpoint origin key unavailable");
        if (size_of(*mac_info) != 64 ||
            !checkpoint_mac_matches(*options.origin_key, text,
                read_bounded<std::string>(dir.open_read("manifest.mac"), 64, 64)))
            refuse(Reason::OriginMacMismatch, "checkpoint origin MAC differs");
    }
    try {
        const auto doc = parse_canonical_checkpoint_json(text);
        if (field(doc, "schema_version") != runtime::kDurableSessionSchemaVersion)
            refuse(Reason::IncompatibleSchema, "checkpoint schema differs");
        if (doc.at("runtime_fingerprint") != identity.json())
            refuse(Reason::FingerprintMismatch, "checkpoint runtime fingerprint differs");
        if (doc.at("session_sha256") != digest || doc.at("generation") != generation)
            refuse(Reason::InvalidManifest, "checkpoint manifest target differs");
        auto result = manifest_shape(doc, options.limits);
        if (result.replay_only && !mac_info)
            refuse(Reason::OriginRequired, "replay-only checkpoint requires origin");
        result.authenticated = mac_info.has_value();
        return result;
    } catch (const Json::exception&) {
        refuse(Reason::InvalidManifest, "invalid checkpoint manifest JSON");
    }
}

class CheckpointWriter final : public runtime::ContinuationCheckpointWriter {
public:
    CheckpointWriter(const DurableDirectory& root, const runtime::DurableLimits& limits, std::uint64_t quota)
        : root_(root), limits_(limits), quota_(quota), drain_([this] { drain(); }) {}
    ~CheckpointWriter() override { (void)finish(); }

    // Only the producer calls this, before the native exporter or after the drain joins.
    void metadata(const std::string& name, std::span<const std::byte> data) {
        write({name, 0, data.size(), 1}, data);
    }

    bool write_file(std::string_view path, std::uint64_t offset, std::uint64_t total,
                    std::span<const std::byte> bytes, std::uint32_t alignment) override {
        std::unique_lock lock(mutex_);
        if (closed_ || reason_ != Reason::None) return false;
        if (total > quota_) {
            reason_ = Reason::Quota;
            return false;
        }
        if (bytes.size() > limits_.write_buffer_bytes || bytes.size() > limits_.staging_bytes ||
            (path == kIndex && total > limits_.staging_bytes)) {
            reason_ = Reason::StagingLimit;
            space_.notify_all();
            return false;
        }
        if ((path != kIndex && !engine_data(path)) || !std::has_single_bit(alignment) ||
            (path == kIndex && alignment != 1) || offset > total || bytes.size() > total - offset ||
            (bytes.empty() && total)) {
            reason_ = Reason::InvalidIndex;
            space_.notify_all();
            return false;
        }
        // A bounded record count also covers queued zero-byte files.
        space_.wait(lock, [&] { return reason_ != Reason::None ||
            (queue_.size() < limits_.max_files && bytes.size() <= limits_.write_buffer_bytes - charged_);
        });
        if (reason_ != Reason::None) return false;
        try {
            queue_.push_back(Chunk{{std::string(path), offset, total, alignment},
                                   {bytes.begin(), bytes.end()}});
            charged_ += bytes.size();
        } catch (const std::bad_alloc&) {
            reason_ = Reason::Capacity;
            return false;
        }
        ready_.notify_one();
        return true;
    }

    bool finish() noexcept override {
        if (drain_.joinable()) {
            {
                std::lock_guard lock(mutex_);
                closed_ = true;
                ready_.notify_one();
            }
            drain_.join();
            if (reason_ != Reason::None) return false;
            try {
                for (const auto& [name, state] : files_) {
                    if (state.file || state.written != state.total)
                        refuse(Reason::InvalidIndex, "checkpoint payload coverage is incomplete");
                }
                for (auto at = dirty_dirs_.rbegin(); at != dirty_dirs_.rend(); ++at) at->second.sync();
            } catch (...) { reason_ = active_reason(); }
        }
        return reason_ == Reason::None;
    }

    [[nodiscard]] Reason reason() const noexcept { return reason_; }

    [[nodiscard]] Json files() const {
        auto list = Json::array();
        for (const auto& [name, state] : files_)
            list.push_back(file_json({name, state.total, state.digest, state.alignment}));
        return list;
    }

private:
    struct Write {
        std::string path;
        std::uint64_t offset, total;
        std::uint32_t alignment;
    };
    struct Chunk { Write write; std::vector<std::byte> bytes; };
    struct FileState {
        std::optional<DurableFile> file;
        crypto::Sha256 hash;
        std::string digest;
        std::uint64_t total = 0, written = 0;
        std::uint32_t alignment = 0;
    };

    void write(const Write& request, std::span<const std::byte> bytes) {
        const auto [at, inserted] = files_.try_emplace(request.path);
        auto& file = at->second;
        if (inserted) {
            // One additional slot must remain for the canonical checksum inventory.
            if (files_.size() + (request.path == kChecksums ? 0U : 1U) > limits_.max_files)
                refuse(Reason::MetadataLimit, "checkpoint file budget exhausted");
            if (request.total > quota_ - declared_bytes_)
                refuse(Reason::Quota, "declared checkpoint payloads exceed quota");
            if (request.total > INT64_MAX)
                refuse(Reason::MetadataLimit, "checkpoint file length is not representable");
            declared_bytes_ += request.total;
            if (request.offset != 0) refuse(Reason::InvalidIndex, "checkpoint file must start at zero");
            file.total = request.total;
            file.alignment = request.alignment;
            const auto slash = request.path.rfind('/');
            const auto* parent = &root_;
            if (slash != std::string::npos) {
                const auto prefix = request.path.substr(0, slash);
                auto dir = dirty_dirs_.find(prefix);
                if (dir == dirty_dirs_.end()) {
                    auto engine = dirty_dirs_.find("engine");
                    if (engine == dirty_dirs_.end())
                        engine = dirty_dirs_.emplace("engine", root_.directory("engine", true)).first;
                    dir = prefix == "engine" ? engine : dirty_dirs_.emplace(
                        prefix, engine->second.directory(prefix.substr(7), true)).first;
                }
                parent = &dir->second;
            }
            file.file = parent->create_file(request.path.substr(slash == std::string::npos ? 0 : slash + 1));
        }
        if (!file.file || file.total != request.total || file.alignment != request.alignment ||
            file.written != request.offset)
            refuse(Reason::InvalidIndex, "checkpoint file coverage or descriptor changed");
        file.file->write_exact(bytes);
        file.hash.update(bytes);
        file.written += bytes.size();
        if (file.written == file.total) {
            file.file->sync();
            file.file->close();
            file.file.reset();
            file.digest = crypto::sha256_hex(file.hash.finish());
        }
    }

    void drain() noexcept {
        for (;;) {
            Chunk chunk;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [&] { return closed_ || !queue_.empty(); });
                if (queue_.empty() || reason_ != Reason::None) return;
                chunk = std::move(queue_.front());
                queue_.pop_front();
            }
            Reason error = Reason::None;
            try { write(chunk.write, chunk.bytes); } catch (...) { error = active_reason(); }
            const auto count = chunk.bytes.size();
            std::vector<std::byte>().swap(chunk.bytes);
            {
                std::lock_guard lock(mutex_);
                charged_ -= count;
                if (error != Reason::None && reason_ == Reason::None) reason_ = error;
                space_.notify_one();
                if (reason_ != Reason::None) return;
            }
        }
    }

    const DurableDirectory& root_;
    const runtime::DurableLimits& limits_;
    const std::uint64_t quota_;
    std::map<std::string, FileState> files_;
    std::map<std::string, DurableDirectory> dirty_dirs_;
    std::uint64_t declared_bytes_ = 0;
    std::mutex mutex_;
    std::condition_variable ready_, space_;
    std::deque<Chunk> queue_;
    std::uint64_t charged_ = 0;
    Reason reason_ = Reason::None;
    bool closed_ = false;
    std::thread drain_;
};

} // namespace

class CheckpointGeneration {
public:
    CheckpointGeneration(std::shared_ptr<SessionCheckpointStore::Impl> owner, std::string digest,
                         std::shared_ptr<Publication> publication, DurableDirectory session, DurableDirectory dir)
        : owner(std::move(owner)), digest(std::move(digest)), publication(std::move(publication)),
          session(std::move(session)), dir(std::move(dir)) {}
    ~CheckpointGeneration();
    bool mark_corrupt(Reason reason) const noexcept {
        return publication->corrupt.exchange(reason) == Reason::None;
    }
    void announce_corruption() const noexcept;
    bool quota_observed = false; // set under catalog while holding a strong reference

    bool freeze() noexcept {
        unsigned idle = 0;
        return guards.compare_exchange_strong(idle, closed, std::memory_order_acq_rel);
    }
    void reopen() noexcept { guards.store(0, std::memory_order_release); }
    bool acquire() const noexcept {
        auto count = guards.load(std::memory_order_acquire);
        while (count < closed - 1 && publication->corrupt.load() == Reason::None) {
            if (guards.compare_exchange_weak(count, count + 1, std::memory_order_acq_rel)) return true;
        }
        return false;
    }
    static void release(const void* value) noexcept {
        static_cast<const CheckpointGeneration*>(value)->guards.fetch_sub(1, std::memory_order_release);
    }

    // Readers and version tokens can outlive the store facade; retain the catalog's root lease.
    const std::shared_ptr<SessionCheckpointStore::Impl> owner;
    const std::string digest;
    const std::shared_ptr<Publication> publication;
    const DurableDirectory session, dir;

private:
    static constexpr unsigned closed = 1U << 31U;
    mutable std::atomic<unsigned> guards{0};
};

namespace {

class DirectoryReader final : public runtime::ContinuationCheckpointReader {
public:
    using Inventory = std::map<std::string, File, std::less<>>;
    DirectoryReader(std::shared_ptr<CheckpointGeneration> generation,
                    std::shared_ptr<const Inventory> files,
                    std::shared_ptr<runtime::ContinuationCheckpointReadQueue> queue)
        : generation_(std::move(generation)), files_(std::move(files)), queue_(std::move(queue)) {}

    std::optional<std::uint64_t> file_size(std::string_view path) const override {
        const auto at = files_->find(path);
        if (at == files_->end()) return {};
        return at->second.bytes;
    }

    std::optional<File> file_descriptor(std::string_view path) const override {
        const auto at = files_->find(path);
        if (at == files_->end()) return {};
        return at->second;
    }

    bool read_file(std::string_view path, std::uint64_t offset,
                   std::span<std::byte> destination) const override {
        std::unique_lock lock(mutex_);
        if (read_locked(path, offset, destination)) return true;
        const auto reason = failure_.load();
        if ((reason == Reason::PayloadSizeMismatch || reason == Reason::PayloadDigestMismatch) &&
            generation_->mark_corrupt(reason)) {
            lock.unlock();
            generation_->announce_corruption();
        }
        return false;
    }

private:
    bool read_locked(std::string_view path, std::uint64_t offset, std::span<std::byte> destination) const {
        if (failure_.load() != Reason::None) return false;
        const auto at = files_->find(path);
        if (at == files_->end() || (destination.empty() && at->second.bytes) || offset > at->second.bytes ||
            destination.size() > at->second.bytes - offset)
            return fail(Reason::InvalidIndex);
        const auto& descriptor = at->second;
        try {
            auto& progress = progress_[at->first];
            if (progress.complete || progress.offset != offset) return fail(Reason::InvalidIndex);
            if (!queue_->available()) return fail(Reason::IoUnavailable);
            if (!progress.file) progress.file = open_payload(generation_->dir, at->first);
            auto& file = *progress.file;
            const auto before = file.status();
            if (size_of(before) != descriptor.bytes) return fail(Reason::PayloadSizeMismatch);
            if (progress.version && !io::same_file_version(*progress.version, before))
                return fail(Reason::IoUnavailable);
            progress.version = before;
            constexpr std::size_t batch_bytes = 32ULL << 20;
            const auto submit = [&](std::size_t start) {
                const auto count = std::min(batch_bytes, destination.size() - start);
                const runtime::ContinuationCheckpointReadRequest request{offset + start,
                                                                         destination.subspan(start, count)};
                auto complete = queue_->submit(file.fd(), std::span(&request, 1));
                if (!complete) refuse(Reason::IoUnavailable, "checkpoint read was not accepted");
                return complete;
            };
            if (!destination.empty()) {
                auto current = submit(0);
                for (std::size_t start = 0; start < destination.size();) {
                    const auto count = std::min(batch_bytes, destination.size() - start);
                    const auto next_start = start + count;
                    auto next = next_start < destination.size() ? submit(next_start) : nullptr;
                    current->wait();
                    progress.hash.update(destination.subspan(start, count));
                    current = std::move(next);
                    start = next_start;
                }
            }
            progress.offset += destination.size();
            const auto status = file.status();
            if (size_of(status) != descriptor.bytes) return fail(Reason::PayloadSizeMismatch);
            if (!io::same_file_version(before, status)) return fail(Reason::IoUnavailable);
            if (progress.offset == descriptor.bytes) {
                if (crypto::sha256_hex(progress.hash.finish()) != descriptor.sha256)
                    return fail(Reason::PayloadDigestMismatch);
                if (path == kIndex) index_read_ = status;
                progress.file.reset();
                progress.complete = true;
            }
            return true;
        } catch (...) {
            const auto cause = active_reason();
            // A read that failed because the file shrank has integrity evidence, unlike
            // a queue cancellation or short I/O with no observed change in file length.
            try {
                const auto at_progress = progress_.find(path);
                if (at_progress != progress_.end() && at_progress->second.file &&
                    size_of(at_progress->second.file->status()) != descriptor.bytes)
                    return fail(Reason::PayloadSizeMismatch);
            } catch (const std::system_error&) {}
            return fail(cause);
        }
    }

public:
    bool verify_complete() const override {
        std::lock_guard lock(mutex_);
        return complete_locked();
    }
    Reason failure_reason() const noexcept override { return failure_.load(); }
    std::shared_ptr<const runtime::ContinuationCheckpointReader> fresh_reader() const override {
        if (generation_->publication->corrupt.load() != Reason::None) return {};
        return std::make_shared<DirectoryReader>(generation_, files_, queue_);
    }

    bool attest_index() const {
        std::lock_guard lock(mutex_);
        if (!complete_locked() || !index_read_) return false;
        const auto index = open_payload(generation_->dir, kIndex);
        // Digest came from the delivered index bytes. A replacement, write or truncate
        // invalidates that proof, even when the enclosing generation name is unchanged.
        return io::same_file_version(*index_read_, index.status());
    }

private:
    bool fail(Reason reason) const noexcept {
        failure_.store(reason);
        return false;
    }
    bool complete_locked() const {
        return failure_.load() == Reason::None && generation_->publication->corrupt.load() == Reason::None &&
               index_read_ && progress_.size() == files_->size() &&
               std::all_of(progress_.begin(), progress_.end(), [](const auto& item) { return item.second.complete; });
    }
    struct Progress {
        std::optional<DurableFile> file;
        std::optional<struct stat> version;
        crypto::Sha256 hash;
        std::uint64_t offset = 0;
        bool complete = false;
    };
    std::shared_ptr<CheckpointGeneration> generation_;
    std::shared_ptr<const Inventory> files_;
    std::shared_ptr<runtime::ContinuationCheckpointReadQueue> queue_;
    mutable std::mutex mutex_;
    mutable std::map<std::string, Progress, std::less<>> progress_;
    mutable std::optional<struct stat> index_read_;
    mutable std::atomic<Reason> failure_{Reason::None};
};

std::shared_ptr<runtime::ContinuationCheckpointReadQueue>
native_queue(const DurableDirectory& root) {
    try { return runtime::make_io_uring_checkpoint_read_queue(root); }
    catch (const std::system_error& error) {
        const auto reason = error.code() == std::errc::operation_not_supported ? Reason::DurabilityUnsupported
            : checkpoint_io_reason(error.code());
        refuse(reason, "checkpoint filesystem or native read queue unavailable");
    } catch (const std::runtime_error&) {
        refuse(Reason::IoUnavailable, "checkpoint native read queue capability could not be proved");
    }
}

std::string pin_key(const std::string& digest, const std::string& name) { return digest + "/" + name; }

DurableDirectory own_root(const std::filesystem::path& path) {
    auto root = DurableDirectory::open_root(path, true);
    while (::flock(root.fd(), LOCK_EX | LOCK_NB) < 0) {
        if (errno == EINTR) continue;
        if (errno == EWOULDBLOCK) refuse(Reason::TransactionBusy, "checkpoint root already in use");
        throw std::system_error(errno, std::generic_category(), "lock checkpoint root");
    }
    return root;
}

} // namespace

void CheckpointTerminalSignal::listen(const Wake& listener) {
    std::lock_guard lock(mutex);
    if (listener_ || notifying_) throw std::logic_error("checkpoint catalog already has a coordinator");
    listener_ = &listener;
}

void CheckpointTerminalSignal::disconnect() noexcept {
    std::unique_lock lock(mutex);
    listener_ = nullptr;
    changed.wait(lock, [&] { return !notifying_; });
}

void CheckpointTerminalSignal::publish(Fact fact, std::uint64_t count) noexcept {
    const Wake* wake;
    {
        std::lock_guard lock(mutex);
        if (fact == Fact::Storage) ++storage_;
        if (fact == Fact::Publication) ++publication_;
        if (fact != Fact::Answer) revision_.fetch_add(count);
        wake = listener_;
        if (wake) ++notifying_;
        changed.notify_all();
    }
    if (wake) {
        try { (*wake)(); } catch (...) {}
        std::lock_guard lock(mutex);
        if (!--notifying_ && !listener_) changed.notify_all();
    }
}

class SessionCheckpointStore::Impl : public std::enable_shared_from_this<Impl> {
public:
    using Fact = CheckpointTerminalSignal::Fact;
    // Each catalog critical section delivers any reconciled proofs on unlock,
    // before a caller can block in an exporter, import preparation or receipt.
    struct Catalog {
        CheckpointTerminalSignal& terminal;
        std::mutex mutex;
        std::uint64_t proof_changes = 0;
        void lock() { mutex.lock(); }
        void unlock() noexcept {
            const auto count = std::exchange(proof_changes, 0);
            mutex.unlock();
            if (count) terminal.publish(Fact::Proof, count);
        }
    };
    // One retry credit for all old bytes reclaimed or committed by this
    // transaction. Its temporary staging cleanup is deliberately not credited.
    struct StorageMutation {
        CheckpointTerminalSignal& terminal;
        bool changed = false;
        bool withdrew_current = false;
        std::uint64_t reclaimed = 0, recycled = 0, retained = 0;
        ~StorageMutation() {
            // Recycled scratch can offset a replacement's footprint, never buy a probe.
            if (changed || reclaimed > retained - std::min(retained, recycled)) terminal.publish(Fact::Storage);
            else if (withdrew_current) terminal.publish(Fact::Proof);
        }
    };
    Impl(SessionCheckpointStoreOptions options, CheckpointIdentity identity,
         std::shared_ptr<runtime::ContinuationCheckpointReadQueue> selected)
        : options(std::move(options)), identity(std::move(identity)),
          root(own_root(this->options.root)),
          sessions(root.directory("sessions", true)), tombstones(root.directory(".tombstones", true)),
          queue(selected ? std::move(selected) : native_queue(root)) {
        if (!queue->available()) refuse(Reason::IoUnavailable, "checkpoint read queue unavailable");
        sessions.sync();
        tombstones.sync();
        root.sync();
    }

    struct Selection {
        std::shared_ptr<Publication> publication;
        DurableDirectory dir;
    };

    // Under the catalog lock, reconcile unknown selections (including absence after DELETE).
    // Neither a visible rename nor its apparent absence is a durability acknowledgement.
    std::optional<Selection> confirmed_current(const std::string& digest, const DurableDirectory& session) {
        auto current = read_current(session);
        if (!current) {
            session.sync();
            sessions.sync();
            return {};
        }
        auto dir = session.directory("generations").directory(current->name);
        const auto key = pin_key(digest, current->name);
        const auto directory = dir.status();
        auto at = publications.find(key);
        if (at == publications.end() || !io::same_file_version(at->second->current.entry, current->entry) ||
            !io::same_file(at->second->directory, directory)) {
            if (at != publications.end() && !at->second->pin.expired())
                refuse(Reason::IoUnavailable, "pinned checkpoint generation changed");
            session.sync();
            sessions.sync();
            at = publications.insert_or_assign(key,
                std::make_shared<Publication>(std::move(*current), directory)).first;
        }
        // Only this exact candidate gained proof. Unselected failed publications
        // retain their scratch provenance until they are reclaimed.
        if (scratch_generations.erase(key)) ++catalog.proof_changes;
        return Selection{at->second, std::move(dir)};
    }

    std::shared_ptr<CheckpointGeneration> pin(std::string digest) {
        std::lock_guard lock(catalog);
        if (!sessions.entry(digest)) return {};
        auto session = sessions.directory(digest);
        auto selected = confirmed_current(digest, session);
        if (!selected) return {};
        auto& publication = selected->publication;
        if (auto active = publication->pin.lock()) return active;
        auto result = std::make_shared<CheckpointGeneration>(
            shared_from_this(), std::move(digest), publication, std::move(session), std::move(selected->dir));
        publication->pin = result;
        ++revision;
        return result;
    }

    bool is_current(const CheckpointGeneration& generation) {
        if (!sessions.entry(generation.digest)) return false;
        const auto session = sessions.directory(generation.digest);
        if (!io::same_file(session.status(), generation.session.status())) return false;
        const auto selected = confirmed_current(generation.digest, session);
        return selected && selected->publication == generation.publication;
    }

    std::shared_ptr<CheckpointGeneration> pinned(const std::string& digest, const std::string& name) const {
        const auto at = publications.find(pin_key(digest, name));
        return at == publications.end() ? nullptr : at->second->pin.lock();
    }

    void failed_rename(const DurableDirectory& session, const std::shared_ptr<Publication>& previous,
                       const std::shared_ptr<CheckpointGeneration>& lease, bool attempted) noexcept {
        if (attempted) ++revision;
        try {
            if (!previous) return;
            if (lease) {
                if (!attempted || is_current(*lease)) { lease->reopen(); return; }
            } else {
                const auto pointer = session.entry("current");
                if (pointer && io::same_file_version(*pointer, previous->current.entry)) return;
            }
        } catch (...) {} // An uncertain pointer must stay closed.
        ++catalog.proof_changes;
    }

    bool remove_current(const DurableDirectory& session, const std::shared_ptr<Publication>& previous,
                        const std::shared_ptr<CheckpointGeneration>& lease, const std::string& tomb_name) {
        if (lease && !lease->freeze()) return false;
        bool attempted = false;
        try {
            session.rename("current", tombstones, tomb_name, false, &attempted);
            session.sync();
            tombstones.sync();
            ++revision;
            return true;
        } catch (...) {
            failed_rename(session, previous, lease, attempted);
            throw;
        }
    }

    enum class Kind : std::uint8_t { Tombstone, TemporaryPointer, Staging, Stale, ShortCurrent, Current };
    struct Candidate {
        Kind kind;
        std::string digest, name;
        std::uint64_t bytes, created_at;
    };
    struct Inventory {
        std::uint64_t bytes = 0;
        Reason unavailable = Reason::None;
        bool rejected_pin = false;
        bool pinned = false;
        std::vector<Candidate> candidates;
    };

    Inventory inventory(const std::string& protected_digest, bool watch_pins = false) {
        Inventory out;
        for (const auto& name : tombstones.entries()) {
            const auto entry = tombstones.entry(name);
            if (!entry) refuse(Reason::IoUnavailable, "checkpoint tombstone disappeared");
            const auto bytes = S_ISDIR(entry->st_mode) ? tombstones.directory(name).tree_bytes() : size_of(*entry);
            add_bytes(out.bytes, bytes);
            out.candidates.push_back({Kind::Tombstone, {}, name, bytes, 0});
        }
        for (const auto& digest : sessions.entries()) {
            if (!checkpoint_digest(digest)) refuse(Reason::IoUnavailable, "unexpected checkpoint directory entry");
            const auto session = sessions.directory(digest);
            std::optional<Selection> current;
            bool uncertain = false;
            try { current = confirmed_current(digest, session); }
            catch (const CheckpointFailure& error) {
                uncertain = true;
                if (error.reason == Reason::IoUnavailable) out.unavailable = error.reason;
            } catch (const std::system_error& error) {
                uncertain = true;
                out.unavailable = checkpoint_io_reason(error.code());
            }
            std::optional<DurableDirectory> generations;
            std::vector<std::string> names;
            if (session.entry("generations")) {
                generations.emplace(session.directory("generations"));
                names = generations->entries();
            } else if (current) {
                refuse(Reason::IoUnavailable, "checkpoint current has no generation directory");
            }
            // A temporary pointer is written before its output is named and kept until
            // that output loses its final name: across restart it marks that output scratch.
            std::unordered_map<std::string_view, std::uint64_t> marked;
            for (const auto& name : session.entries()) {
                if (name == "generations") continue;
                const auto entry = session.entry(name);
                if (!entry) refuse(Reason::IoUnavailable, "checkpoint session entry disappeared");
                const auto bytes = size_of(*entry);
                add_bytes(out.bytes, bytes);
                if (name.starts_with(".current-")) {
                    const auto suffix = std::string_view(name).substr(9);
                    if (!generation_name(suffix) || (digest == writing_digest && suffix == writing_name)) continue;
                    const auto output = std::ranges::find(names, suffix);
                    if (output != names.end()) marked.emplace(*output, bytes);
                    else out.candidates.push_back({Kind::TemporaryPointer, digest, name, bytes, 0});
                }
            }
            if (!generations) continue;
            for (const auto& name : names) {
                const auto dir = generations->directory(name);
                auto bytes = dir.tree_bytes();
                add_bytes(out.bytes, bytes);
                if (auto reader = pinned(digest, name)) {
                    if (watch_pins) {
                        reader->quota_observed = true;
                        out.pinned = true;
                    }
                    if (digest == protected_digest && reader->publication->corrupt.load() != Reason::None)
                        out.rejected_pin = true;
                    continue;
                }
                if (digest == writing_digest && (name == writing_name || name == ".staging-" + writing_name))
                    continue;
                if (name.starts_with(".staging-") && generation_name(std::string_view(name).substr(9))) {
                    out.candidates.push_back({Kind::Staging, digest, name, bytes, 0});
                } else if (generation_name(name) && !uncertain) {
                    const bool selected = current && current->publication->current.name == name;
                    if (selected && digest == protected_digest) continue;
                    const auto marker = marked.find(name);
                    if (!selected && (marker != marked.end() || scratch_generations.contains(pin_key(digest, name)))) {
                        // Private cleanup may already have unlinked its manifest.
                        if (marker != marked.end()) add_bytes(bytes, marker->second);
                        out.candidates.push_back({Kind::Staging, digest, name, bytes, 0});
                        continue;
                    }
                    try {
                        const auto manifest = read_manifest(dir, options, identity, digest, name);
                        if (selected) add_bytes(bytes, size_of(current->publication->current.entry));
                        const auto kind = !selected ? Kind::Stale
                            : manifest.engine.frontier_tokens < options.short_session_tokens
                                ? Kind::ShortCurrent : Kind::Current;
                        out.candidates.push_back({kind, digest, name, bytes, manifest.created_at});
                    } catch (const CheckpointFailure& error) {
                        // A corrupt generation which has lost its pointer is reclaimable.
                        // An incompatible/unknown generation is retained, never migrated or evicted.
                        if (!selected && checkpoint_integrity_failure(error.reason))
                            out.candidates.push_back({Kind::Stale, digest, name, bytes, 0});
                    } catch (const std::system_error&) {
                        // The footprint is known; an unreadable manifest still cannot be a victim.
                    }
                }
            }
        }
        std::sort(out.candidates.begin(), out.candidates.end(), [](const auto& a, const auto& b) {
            return std::tie(a.kind, a.created_at, a.digest, a.name) < std::tie(b.kind, b.created_at, b.digest, b.name);
        });
        return out;
    }

    bool cleanup(const Candidate& candidate, std::uint64_t& removed, bool& withdrew_current,
                 std::optional<std::uint64_t>& failed_marker) {
        try {
            if (candidate.kind == Kind::Tombstone)
                return tombstones.remove_tree(candidate.name, &removed);
            const auto session = sessions.directory(candidate.digest);
            if (candidate.kind == Kind::TemporaryPointer) {
                // Visible absence can follow a failed source-directory sync.
                session.directory("generations").sync();
                return session.remove_tree(candidate.name, &removed);
            }
            if (pinned(candidate.digest, candidate.name)) return false;
            const auto generations = session.directory("generations");
            const auto live = confirmed_current(candidate.digest, session);
            const auto key = pin_key(candidate.digest, candidate.name);
            const bool scratch = candidate.kind == Kind::Staging;
            const auto tomb_name = scratch ? ".staging-" + nonce() : nonce();
            if (live && live->publication->current.name == candidate.name) {
                if (candidate.kind < Kind::ShortCurrent ||
                    !remove_current(session, live->publication, {}, tomb_name + "-current")) return false;
                // It is no longer selected even if the physical unlink fails.
                withdrew_current = true;
                (void)tombstones.remove_tree(tomb_name + "-current", &removed);
            }
            generations.rename(candidate.name, tombstones, tomb_name, false);
            scratch_generations.erase(key);
            publications.erase(key);
            ++revision;
            generations.sync();
            tombstones.sync();
            // The synced tombstone carries scratch provenance independently of
            // the marker. Its disposal need not wait for the marker's unlink.
            if (scratch && generation_name(candidate.name)) {
                try { (void)session.remove_tree(".current-" + candidate.name, &removed); }
                catch (...) { failed_marker = removed; } // no current was withdrawn for scratch
            }
            return tombstones.remove_tree(tomb_name, &removed);
        } catch (...) { return false; }
    }

    bool reclaim(const Candidate& candidate, std::uint64_t& balance, StorageMutation& mutation, bool collecting,
                 std::uint64_t* unconfirmed = nullptr) {
        std::uint64_t removed = 0;
        std::optional<std::uint64_t> failed_marker;
        const bool complete = cleanup(candidate, removed, mutation.withdrew_current, failed_marker);
        // Debit even a partial unlink, never a rename or an estimated footprint.
        balance -= removed;
        const bool scratch = candidate.kind == Kind::Staging || candidate.kind == Kind::TemporaryPointer ||
                             (candidate.kind == Kind::Tombstone && candidate.name.starts_with(".staging-"));
        add_bytes(scratch && !collecting ? mutation.recycled : mutation.reclaimed, removed);
        if (unconfirmed) *unconfirmed += complete ? failed_marker.value_or(0) : removed;
        return complete && !failed_marker;
    }

    bool make_space(const std::string& saving, std::uint64_t incoming, std::uint64_t superseded,
                    bool previous_pinned, bool& pinned_quota, StorageMutation& mutation) {
        auto scan = inventory(saving, true);
        bool healthy = true;
        std::uint64_t unconfirmed = 0;
        for (const auto& candidate : scan.candidates) {
            if (candidate.kind >= Kind::ShortCurrent) break; // no authority withdrawn before ack
            if (!reclaim(candidate, scan.bytes, mutation, false, &unconfirmed)) healthy = false;
        }
        // Partial unlinks move the physical balance and can wake a retry; a
        // losing cleanup cannot establish a durable fit for this publication.
        if (scan.bytes <= options.quota_bytes && unconfirmed <= options.quota_bytes - scan.bytes) return true;
        // Only one incoming set may be transiently over quota; failed reclamation
        // never successively loses more victims or repeatedly grows physical usage.
        if (scan.unavailable != Reason::None) refuse(scan.unavailable, "checkpoint space could not be confirmed");
        if (!healthy) refuse(Reason::IoUnavailable, "checkpoint space could not be reclaimed");
        // A verifier can still own its rejected generation when invalidation wakes the retry.
        // Never spend another current or settle quota loss on that temporary obstruction.
        if (scan.rejected_pin) refuse(Reason::TransactionBusy, "rejected checkpoint still has a reader");
        pinned_quota = scan.pinned;
        auto excess = scan.bytes - options.quota_bytes;
        if (excess > incoming) return false;
        if (excess <= superseded) return true;
        // Unrelated authority is not a reserve for a still-live reader of the replaced bytes.
        if (previous_pinned) return false;
        excess -= superseded;
        for (const auto& candidate : scan.candidates) {
            if (candidate.kind < Kind::ShortCurrent) continue;
            if (excess <= candidate.bytes) return true;
            excess -= candidate.bytes;
        }
        return false;
    }

    void gc(const std::string& protect, StorageMutation& mutation) {
        auto scan = inventory(protect);
        bool healthy = scan.unavailable == Reason::None;
        for (const auto& candidate : scan.candidates) {
            if (candidate.kind >= Kind::ShortCurrent && (!healthy || scan.bytes <= options.quota_bytes)) break;
            if (!reclaim(candidate, scan.bytes, mutation, protect.empty())) healthy = false;
        }
    }

    const SessionCheckpointStoreOptions options;
    const CheckpointIdentity identity;
    const DurableDirectory root, sessions, tombstones;
    const std::shared_ptr<runtime::ContinuationCheckpointReadQueue> queue;
    CheckpointTerminalSignal terminal;
    Catalog catalog{terminal};
    std::set<std::string> scratch_generations;
    std::unordered_map<std::string, std::shared_ptr<Publication>> publications;
    std::string writing_digest, writing_name;
    std::uint64_t revision = 0;
};

void CheckpointGeneration::announce_corruption() const noexcept {
    owner->terminal.publish(CheckpointTerminalSignal::Fact::Proof);
}

CheckpointGeneration::~CheckpointGeneration() {
    if (quota_observed) {
        auto& signal = owner->terminal;
        std::lock_guard lock(signal.mutex);
        ++signal.pin_releases;
        signal.changed.notify_all();
    }
}

namespace {

class Proof final : public runtime::ReclaimableSessionProof {
public:
    Proof(std::shared_ptr<SessionCheckpointStore::Impl> owner, std::shared_ptr<CheckpointGeneration> generation,
          std::shared_ptr<const DirectoryReader> reader, runtime::DurableCheckpointStats stats, std::string tag)
        : owner_(std::move(owner)), generation_(std::move(generation)), reader_(std::move(reader)),
          stats_(stats), tag_(std::move(tag)) {}
    std::shared_ptr<const runtime::ContinuationCheckpointReader> reader() const noexcept override { return reader_; }
    const runtime::DurableCheckpointStats& expected_stats() const noexcept override { return stats_; }
    const runtime::DurableLimits& limits() const noexcept override { return owner_->options.limits; }
    const runtime::RuntimeFingerprintV2& fingerprint() const noexcept override { return owner_->identity.runtime(); }

    runtime::ProofStatus attest() noexcept override {
        using Status = runtime::ProofStatus;
        attested_.store(false);
        try {
            std::lock_guard lock(owner_->catalog);
            if (!owner_->is_current(*generation_)) return Status::Rejected;
            if (!reader_->attest_index()) return runtime::failed_proof(reader_->failure_reason());
            const auto manifest = read_manifest(generation_->dir, owner_->options, owner_->identity,
                                                generation_->digest, generation_->publication->current.name);
            if (!manifest.authenticated || manifest.replay_only || manifest.tag != tag_ ||
                manifest.engine.payload_bytes != stats_.payload_bytes ||
                manifest.engine.frontier_tokens != stats_.frontier_tokens ||
                manifest.engine.restored_tokens != stats_.restored_tokens)
                return Status::Rejected;
            const auto index = std::find_if(manifest.files.begin(), manifest.files.end(),
                                            [](const auto& f) { return f.path == kIndex; });
            if (index == manifest.files.end() || reader_->file_descriptor(kIndex) != *index) return Status::Rejected;
            attested_.store(true, std::memory_order_release);
            return Status::Available;
        } catch (...) { return runtime::failed_proof(active_reason()); }
    }
    runtime::CurrentGenerationGuard try_guard_current() const noexcept override {
        if (!attested_.load(std::memory_order_acquire) || !generation_->acquire()) return {};
        return {generation_, CheckpointGeneration::release};
    }

private:
    std::shared_ptr<SessionCheckpointStore::Impl> owner_;
    std::shared_ptr<CheckpointGeneration> generation_;
    std::shared_ptr<const DirectoryReader> reader_;
    runtime::DurableCheckpointStats stats_;
    std::string tag_;
    std::atomic<bool> attested_{false};
};

SessionCheckpointStoreOptions validate_options(SessionCheckpointStoreOptions options) {
    const auto& limits = options.limits;
    if (options.root.empty() || !options.quota_bytes || !limits.staging_bytes || !limits.write_buffer_bytes ||
        !limits.manifest_bytes || limits.manifest_bytes > runtime::kDurableManifestMaxBytes ||
        limits.max_files < 2 || limits.max_files > runtime::kDurableMaxFiles ||
        !limits.max_points || limits.max_points > runtime::kDurableMaxPoints || !options.max_response_records ||
        (options.require_origin_auth && !options.origin_key))
        throw std::invalid_argument("invalid checkpoint store options");
    return options;
}

} // namespace

SessionCheckpointStore::SessionCheckpointStore(SessionCheckpointStoreOptions options, CheckpointIdentity identity,
    std::shared_ptr<runtime::ContinuationCheckpointReadQueue> selected) try
    : impl_(std::make_shared<Impl>(validate_options(std::move(options)), std::move(identity), std::move(selected))) {}
catch (const std::system_error& error) {
    const auto reason = error.code() == std::errc::operation_not_supported ? Reason::DurabilityUnsupported
        : checkpoint_io_reason(error.code());
    refuse(reason, "checkpoint filesystem or native read queue unavailable");
}

const CheckpointIdentity& SessionCheckpointStore::identity() const noexcept { return impl_->identity; }
const runtime::DurableLimits& SessionCheckpointStore::limits() const noexcept { return impl_->options.limits; }
CheckpointTerminalSignal& SessionCheckpointStore::terminal() const noexcept { return impl_->terminal; }

SessionCheckpointSaveResult SessionCheckpointStore::save(const OpenAIResponseStoreSnapshot& responses,
    const ExportCheckpoint& exporter, const PublishExport& publish,
    std::optional<SessionCheckpointVersion> expected) const {
    auto& store = *impl_;
    const auto& options = store.options;
    const auto& digest = responses.client_session_sha256;
    if (!checkpoint_digest(digest) || !publish || (!responses.replay_only && !exporter))
        return {.reason = Reason::InvalidManifest};
    if (!options.origin_key) return {.reason = Reason::OriginKeyUnavailable};
    if (!store.queue->available()) return {.reason = Reason::IoUnavailable};
    SessionCheckpointSaveResult result;
    Impl::StorageMutation mutation{store.terminal};
    std::optional<DurableDirectory> session, generations;
    std::string name, staging, temporary;
    decltype(store.scratch_generations) scratch;
    bool owns_save = false, staged = false, renamed = false, pointer_attempted = false;
    const auto cleanup = [&] {
        if (!owns_save) return;
        std::lock_guard lock(store.catalog);
        const auto remove = [&](const auto& dir, const auto& path) noexcept {
            std::uint64_t removed = 0;
            bool complete = false;
            try {
                (void)dir.remove_tree(path, mutation.retained ? &removed : nullptr);
                complete = true;
            } catch (...) {}
            mutation.retained -= removed;
            return complete;
        };
        if (staged && !renamed) remove(*generations, staging);
        // The temporary pointer marks named output as scratch across restart.
        // Retire it only once that output has durably lost its final name.
        bool unnamed = !renamed;
        if (renamed && !pointer_attempted) {
            unnamed = remove(*generations, name);
            if (!unnamed) {
                // A failed sync can follow the final rmdir. Don't leak a key
                // for an absent name, but fail closed if stat itself fails.
                bool remains = true;
                try { remains = generations->entry(name).has_value(); } catch (...) {}
                if (remains) store.scratch_generations.merge(scratch);
            }
        }
        if (session && unnamed) remove(*session, temporary);
        store.writing_digest.clear();
        store.writing_name.clear();
    };

    try {
        name = nonce();
        staging = ".staging-" + name;
        temporary = ".current-" + name;
        std::optional<DurableDirectory> stage;
        std::shared_ptr<Publication> previous;
        {
            std::lock_guard lock(store.catalog);
            if (!store.writing_digest.empty()) return {.reason = Reason::TransactionBusy};
            store.writing_digest = digest;
            owns_save = true;
            store.writing_name = name;
            session.emplace(store.sessions.directory(digest, true));
            const auto selected = store.confirmed_current(digest, *session);
            if (selected) previous = selected->publication;
            if (expected && (expected->generation_ ? expected->generation_->digest != digest ||
                                    !io::same_file(expected->generation_->session.status(), session->status()) ||
                                    expected->generation_->publication != previous : bool(previous)))
                refuse(Reason::StaleRevision, "checkpoint survivor revision changed");
            generations.emplace(session->directory("generations", true));
            if (previous) {
                // Never overwrite an incompatible or unverified current in another release's root.
                (void)read_manifest(selected->dir, options, store.identity, digest, previous->current.name);
            }
            stage.emplace(generations->create_exclusive(staging));
            staged = true;
        }
        const auto encoded = encode_response_store_snapshot(responses,
            {static_cast<std::size_t>(options.limits.staging_bytes), options.max_response_records});
        CheckpointWriter writer(*stage, options.limits, options.quota_bytes);
        writer.metadata(kResponses, std::as_bytes(std::span(encoded)));
        // Retain export-space victim pins until after quota cleanup on every return.
        runtime::DurableExportResult exported{.state = State::Exported, .reason = Reason::None};
        if (!responses.replay_only) exported = exporter(writer);
        result.reclaim = exported.reclaim;
        (void)writer.finish();
        if (exported.state != State::Exported || exported.reason != Reason::None) {
            result.state = exported.state == State::Stale ? State::Stale : State::Refused;
            const auto write_reason = writer.reason();
            result.reason = write_reason != Reason::None && write_reason != Reason::InvalidIndex
                ? write_reason : (exported.reason == Reason::None ? Reason::InvalidIndex : exported.reason);
            cleanup();
            return result;
        }
        if (writer.reason() != Reason::None) refuse(writer.reason(), "native checkpoint stream write refused");
        const auto checksums = writer.files().dump();
        if (checksums.size() > options.limits.staging_bytes)
            refuse(Reason::StagingLimit, "checkpoint checksums exceed staging");
        writer.metadata(kChecksums, as_bytes(checksums));
        auto files = writer.files();
        std::uint64_t total = 0, native_bytes = 0;
        for (const auto& file : files) {
            const auto count = field(file, "bytes");
            add_bytes(total, count);
            if (file.at("path").get_ref<const std::string&>().starts_with("engine/")) add_bytes(native_bytes, count);
        }
        const auto& stats = exported.stats;
        if (!responses.replay_only && (!valid_engine_stats(stats) || !stats.points ||
            stats.points > options.limits.max_points || stats.frontier_tokens > store.identity.runtime().engine.max_context ||
            stats.payload_bytes != native_bytes))
            refuse(Reason::InvalidIndex, "checkpoint export statistics differ");
        Json doc{{"artifact_type", "ninfer_session_checkpoint"}, {"schema_version", runtime::kDurableSessionSchemaVersion},
            {"session_sha256", digest}, {"generation", name}, {"created_at_unix_ms", unix_ms()},
            {"runtime_fingerprint", store.identity.json()}, {"latest_response_id", responses.latest_response_id},
            {"response_records", responses.records.size()}, {"frontier_tokens", stats.frontier_tokens},
            {"restored_tokens", stats.restored_tokens}, {"engine_payload_bytes", stats.payload_bytes},
            {"payload_bytes", total}, {"files", std::move(files)}};
        if (responses.replay_only) doc["mode"] = "responses_only";
        (void)manifest_shape(doc, options.limits);
        const auto manifest = doc.dump();
        if (manifest.size() > options.limits.manifest_bytes)
            refuse(Reason::MetadataLimit, "checkpoint manifest exceeds bound");
        write_synced(*stage, "manifest.json", manifest);
        write_synced(*stage, "manifest.mac", checkpoint_manifest_mac(*options.origin_key, manifest));
        stage->sync();
        const auto incoming = stage->tree_bytes();
        if (incoming > options.quota_bytes) refuse(Reason::Quota, "checkpoint exceeds store quota");
        write_synced(*session, temporary, name + "\n");
        session->sync(); // the pointer marks the output as scratch before it is named
        const auto staged_current = session->entry(temporary);
        if (!staged_current) refuse(Reason::IoUnavailable, "temporary checkpoint pointer disappeared");
        const auto staged_dir_id = stage->status();
        auto transient = incoming;
        add_bytes(transient, size_of(*staged_current));
        mutation.retained = transient; // private cleanup subtracts only successful unlinks

        std::uint64_t plan_revision;
        {
            std::lock_guard lock(store.catalog);
            const auto now = store.confirmed_current(digest, *session);
            if (previous != (now ? now->publication : nullptr))
                refuse(Reason::StalePublication, "checkpoint current changed during export");
            const auto previous_pin = previous ? previous->pin.lock() : nullptr;
            auto superseded = previous ? size_of(previous->current.entry) : 0;
            if (previous && !previous_pin)
                add_bytes(superseded, now->dir.tree_bytes());
            bool pinned_quota = false;
            if (!store.make_space(digest, transient, superseded, bool(previous_pin), pinned_quota, mutation)) {
                result.pinned_quota = pinned_quota;
                refuse(Reason::Quota, "checkpoint storage quota refused");
            }
            // Reserve provenance before the output loses its staging name.
            scratch.emplace(pin_key(digest, name));
            generations->rename(staging, *generations, name, false);
            renamed = true;
            generations->sync();
            plan_revision = store.revision;
        }
        // Preallocate the success response before the epoch gate.
        result.generation = name;
        bool invoked = false, ack = false;
        Reason failure = Reason::None;
        const auto publication = publish(std::move(exported.captured_epoch), [&] {
            std::lock_guard lock(store.catalog);
            if (invoked) return false;
            invoked = true;
            if (store.revision != plan_revision) {
                failure = Reason::TransactionBusy;
                return false;
            }
            const auto actual_session = store.sessions.entry(digest);
            const auto actual_generations = session->entry("generations");
            const auto actual_stage = generations->entry(name);
            const auto actual_temp = session->entry(temporary);
            if (!actual_session || !io::same_file(*actual_session, session->status()) ||
                !actual_generations || !io::same_file(*actual_generations, generations->status()) ||
                !actual_stage || !io::same_file(*actual_stage, staged_dir_id) ||
                !actual_temp || !io::same_file_version(*actual_temp, *staged_current)) {
                failure = Reason::StalePublication;
                return false;
            }
            std::shared_ptr<CheckpointGeneration> prior;
            if (previous) {
                const auto actual = session->entry("current");
                if (!actual || !io::same_file_version(*actual, previous->current.entry)) {
                    failure = Reason::StalePublication;
                    return false;
                }
                prior = previous->pin.lock();
                if (prior && !prior->freeze()) {
                    failure = Reason::TransactionBusy;
                    return false;
                }
            } else if (session->entry("current")) {
                failure = Reason::StalePublication;
                return false;
            }
            try {
                session->rename(temporary, *session, "current", true, &pointer_attempted);
                session->sync();
                store.sessions.sync();
                ++store.revision;
                mutation.changed = true;
                ack = true;
            } catch (...) {
                failure = active_reason();
                if (pointer_attempted) {
                    store.scratch_generations.merge(scratch);
                    if (previous) {
                        // A failed replace can still have consumed the marker
                        // and unlinked the predecessor's pointer. Credit only
                        // the observed displacement, never publication itself.
                        try {
                            const auto current = session->entry("current");
                            if (current && io::same_file(*current, *staged_current))
                                add_bytes(mutation.reclaimed, size_of(previous->current.entry));
                        } catch (...) {} // Unknown displacement earns no credit.
                    }
                }
                store.failed_rename(*session, previous, prior, pointer_attempted);
            }
            return ack;
        });
        if (ack && publication.state == State::Exported && publication.reason == Reason::None) {
            result.state = State::Exported;
            result.reason = Reason::None;
            result.engine = stats;
            try { std::lock_guard lock(store.catalog); store.gc(digest, mutation); } catch (...) {}
        } else {
            result.state = publication.state == State::Stale || failure == Reason::StalePublication
                ? State::Stale : State::Refused;
            result.reason = failure != Reason::None ? failure : publication.reason != Reason::None
                ? publication.reason : result.state == State::Stale ? Reason::StalePublication : Reason::IoUnavailable;
            result.generation.clear();
        }
        cleanup();
        return result;
    } catch (...) {
        result.reason = active_reason();
        result.state = result.reason == Reason::StalePublication || result.reason == Reason::StaleRevision
            ? State::Stale : State::Refused;
        result.generation.clear();
        cleanup();
        return result;
    }
}

SessionCheckpointLoadResult SessionCheckpointStore::load(
    std::string_view digest, std::optional<std::string_view> required) const {
    return read_checkpoint(digest, required, false);
}

SessionCheckpointLoadResult SessionCheckpointStore::load_exact(std::string_view digest, std::string_view tag) const {
    return read_checkpoint(digest, tag, true);
}

SessionCheckpointLoadResult SessionCheckpointStore::read_checkpoint(
    std::string_view digest, std::optional<std::string_view> required, bool exact) const {
    if (!checkpoint_digest(digest) || (required && !checkpoint_response_id(*required))) return {};
    auto& store = *impl_;
    SessionCheckpointVersion version;
    try {
        version.generation_ = store.pin(std::string(digest));
        if (!version.generation_) return {};
        const auto& gen = *version.generation_;
        const auto& name = gen.publication->current.name;
        auto manifest = read_manifest(gen.dir, store.options, store.identity, digest, name);
        if (const auto known = gen.publication->corrupt.load(); known != Reason::None)
            refuse(known, "checkpoint generation was proved corrupt");
        if (manifest.engine.frontier_tokens > store.identity.runtime().engine.max_context)
            refuse(Reason::InvalidIndex, "checkpoint frontier exceeds active context");
        // The manifest already answers an exact-latest query: no payload can add that
        // coverage, and a payload I/O failure must not hide this refusal.
        if (exact && (manifest.replay_only || manifest.tag != *required))
            return {.state = Load::Missing, .reason = Reason::RequiredResponseMissing};
        if (exact && !manifest.authenticated) return {.state = Load::Incompatible, .reason = Reason::OriginRequired};
        if (!manifest.replay_only && !store.queue->available())
            refuse(Reason::IoUnavailable, "checkpoint read queue unavailable");
        DirectoryReader::Inventory native;
        Json inventory = Json::array();
        OpenAIResponseStoreSnapshot snapshot;
        const auto snapshot_limits = ResponseSnapshotLimits{
            static_cast<std::size_t>(store.options.limits.staging_bytes), store.options.max_response_records};
        for (auto& file : manifest.files) {
            auto opened = open_payload(gen.dir, file.path);
            if (size_of(opened.status()) != file.bytes) refuse(Reason::PayloadSizeMismatch, "checkpoint length differs");
            if (file.path != kChecksums) inventory.push_back(file_json(file));
            if (file.path == kResponses) {
                const auto bytes = read_bounded<std::vector<std::byte>>(opened, snapshot_limits.bytes, file.bytes);
                if (checkpoint_sha256(bytes) != file.sha256)
                    refuse(Reason::PayloadDigestMismatch, "Responses payload digest differs");
                snapshot = decode_response_store_snapshot(bytes, snapshot_limits);
            } else if (file.path.starts_with("engine/")) {
                auto key = file.path;
                native.emplace(std::move(key), std::move(file));
            }
        }
        const auto checksum = std::find_if(manifest.files.begin(), manifest.files.end(),
                                           [](const auto& file) { return file.path == kChecksums; });
        const auto checksums = read_bounded<std::string>(gen.dir.open_read(kChecksums),
                                                        store.options.limits.staging_bytes, checksum->bytes);
        if (checkpoint_sha256(as_bytes(checksums)) != checksum->sha256)
            refuse(Reason::PayloadDigestMismatch, "checkpoint checksums digest differs");
        if (checksums != inventory.dump()) refuse(Reason::InvalidManifest, "checkpoint checksums inventory differs");
        if (snapshot.replay_only != manifest.replay_only || snapshot.client_session_sha256 != digest ||
            snapshot.latest_response_id != manifest.tag || snapshot.records.size() != manifest.records)
            refuse(Reason::InvalidManifest, "checkpoint Responses and manifest summaries differ");
        if (required && std::none_of(snapshot.records.begin(), snapshot.records.end(),
                                      [&](const auto& record) { return record.id == *required; }))
            return {.state = Load::Missing, .reason = Reason::RequiredResponseMissing};
        VerifiedSessionCheckpoint available{.responses = std::move(snapshot), .expected_engine = manifest.engine,
            .version = version, .generation = name, .created_at_unix_ms = manifest.created_at,
            .bytes = gen.dir.tree_bytes(), .origin_authenticated = manifest.authenticated};
        if (!manifest.replay_only)
            available.engine = std::make_shared<DirectoryReader>(version.generation_,
                std::make_shared<const DirectoryReader::Inventory>(std::move(native)), store.queue);
        return {.state = Load::Available, .reason = Reason::None, .checkpoint = std::move(available)};
    } catch (...) {
        const auto reason = active_reason();
        // A key rotation is indistinguishable from a damaged MAC. Refuse access, not ownership.
        if (reason == Reason::OriginMacMismatch) return {.state = Load::Corrupt, .reason = reason};
        if (checkpoint_integrity_failure(reason)) {
            quarantine(version, reason);
            return {.state = Load::Corrupt, .reason = reason};
        }
        if (reason == Reason::OriginRequired || reason == Reason::IncompatibleSchema ||
            reason == Reason::FingerprintMismatch || reason == Reason::StagingLimit ||
            reason == Reason::MetadataLimit || reason == Reason::UnsupportedCodec)
            return {.state = Load::Incompatible, .reason = reason};
        return {.state = Load::Unavailable, .reason = reason};
    }
}

Json SessionCheckpointStore::status(std::string_view digest) const {
    const auto loaded = load(digest);
    std::string_view state;
    switch (loaded.state) {
    case Load::Available: state = "available"; break;
    case Load::Missing: state = "missing"; break;
    case Load::Incompatible: state = "incompatible"; break;
    case Load::Corrupt: state = "corrupt"; break;
    case Load::Unavailable: state = "disabled"; break; // closed client status vocabulary
    }
    Json result{{"artifact_type", "ninfer_session_checkpoint_status"},
        {"schema_version", runtime::kDurableSessionSchemaVersion}, {"read_backend", impl_->queue->backend_name()},
        {"dir_sync", "fsync"}, {"state", state}};
    if (const auto& entry = loaded.checkpoint) {
        result["generation"] = entry->generation;
        result["created_at_unix_ms"] = entry->created_at_unix_ms;
        result["bytes"] = entry->bytes;
        result["frontier_tokens"] = entry->expected_engine.frontier_tokens;
        result["restored_tokens"] = entry->expected_engine.restored_tokens;
        result["response_records"] = entry->responses.records.size();
    }
    return result;
}

bool SessionCheckpointStore::may_hold(std::string_view digest) const noexcept {
    if (!checkpoint_digest(digest)) return false;
    try {
        const auto key = std::string(digest);
        return impl_->sessions.entry(key) && impl_->sessions.directory(key).entry("current");
    } catch (...) { return true; }
}

SessionCheckpointEraseResult SessionCheckpointStore::erase(std::string_view digest,
                                                            const SessionCheckpointVersion& expected) const {
    if (!checkpoint_digest(digest)) return {};
    auto& store = *impl_;
    Impl::StorageMutation mutation{store.terminal};
    try {
        const auto key = std::string(digest);
        const auto tomb = nonce() + "-current";
        std::lock_guard lock(store.catalog);
        if (!expected.generation_) {
            if (store.sessions.entry(key) && store.confirmed_current(key, store.sessions.directory(key)))
                return {false, Reason::StaleRevision};
            return {};
        }
        if (expected.generation_->digest != digest || !store.is_current(*expected.generation_))
            return {false, Reason::StaleRevision};
        if (!store.remove_current(expected.generation_->session, expected.generation_->publication, expected.generation_, tomb))
            return {false, Reason::TransactionBusy};
        mutation.changed = true;
        return {true, Reason::None};
    } catch (...) { return {false, active_reason()}; }
}

void SessionCheckpointStore::quarantine(const SessionCheckpointVersion& version, Reason reason) const noexcept {
    if (!version.generation_ || !checkpoint_integrity_failure(reason)) return;
    auto& store = *impl_;
    try {
        if (version.generation_->mark_corrupt(reason)) version.generation_->announce_corruption();
        const auto tomb = nonce() + "-corrupt-current";
        Impl::StorageMutation mutation{store.terminal};
        std::lock_guard lock(store.catalog);
        if (store.is_current(*version.generation_))
            mutation.changed = store.remove_current(version.generation_->session, version.generation_->publication,
                                                    version.generation_, tomb);
    } catch (...) {}
}

runtime::ProofLookup
SessionCheckpointStore::pin_recoverable(std::string_view digest, std::string_view tag) const noexcept {
    try {
        auto loaded = load_exact(digest, tag);
        if (const auto reason = loaded.native_coverage(tag); reason != Reason::None)
            return {runtime::failed_proof(reason)};
        auto& found = *loaded.checkpoint;
        return {runtime::ProofStatus::Available, std::make_unique<Proof>(impl_, found.version.generation_,
            std::static_pointer_cast<const DirectoryReader>(found.engine), found.expected_engine,
            std::move(found.responses.latest_response_id))};
    } catch (...) { return {runtime::failed_proof(active_reason())}; }
}

void SessionCheckpointStore::collect_garbage() const {
    Impl::StorageMutation mutation{impl_->terminal};
    std::lock_guard lock(impl_->catalog);
    impl_->gc({}, mutation);
}

} // namespace ninfer::serve
