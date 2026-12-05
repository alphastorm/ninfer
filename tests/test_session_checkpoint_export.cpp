#include "fixtures/durable/store_test.h"

using namespace durable_test;

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--contract-values") return run([] {
        Temp temp;
        sv::SessionCheckpointStore store(store_options(temp.path), identity(), std::make_shared<FileReadQueue>());
        const auto saved = save(store, snapshot());
        check(saved.committed(), "save for contract envelope failed");
        const auto dir = generations(temp.path) / saved.generation;
        const Json canonical{{"a", std::string("\t\n\0\xc3\xb1", 5)},
                            {"z", {INT64_MIN, nullptr, UINT64_MAX}}};
        const Json fixture{{"canonical", canonical.dump()},
            {"origin_key", ninfer::crypto::sha256_hex(sv::derive_checkpoint_origin_key(bearer))},
            {"manifest", read(dir / "manifest.json")}, {"mac", read(dir / "manifest.mac")}};
        std::cout << fixture.dump() << '\n';
    });
    return run([] {
        Temp temp;
        auto options = store_options(temp.path);
        options.limits.write_buffer_bytes = 32;
        sv::SessionCheckpointStore store(options, identity(), std::make_shared<FileReadQueue>());
        auto result = store.save(snapshot(), [&](auto& writer) {
            std::string data = "immutable-state!";
            check(writer.write_file("engine/state/0.bin", 0, data.size(), bytes(data), 2),
                  "bounded write not accepted");
            data.assign(data.size(), 'x');
            check(writer.write_file("engine/index.cbor", 0, index_bytes.size(), bytes(index_bytes), 1),
                  "index write not accepted");
            return rt::DurableExportResult{.state = rt::DurableExportState::Exported, .reason = Reason::None,
                .stats = {.frontier_tokens = 2, .restored_tokens = 1,
                          .payload_bytes = index_bytes.size() + data.size(), .points = 1, .states = 1}};
        }, publish);
        check(result.committed(), "valid partial-frontier export was refused");
        validate(*store.load(session).checkpoint->engine);
        for (const auto failure : {0, 1, 2, 3, 4}) {
            bool called = false;
            const auto refused = store.save(snapshot(session, "resp-new"), [&](auto& writer) {
                if (failure == 0) {
                    (void)writer.write_file("engine/state/00.bin", 0, 1, bytes("x"), 1);
                } else if (failure == 1) {
                    (void)writer.write_file("engine/state/0.bin", 0, 2, bytes("x"), 1);
                } else if (failure == 2) {
                    (void)writer.write_file("engine/state/0.bin", 0, 33, bytes(std::string(33, 'x')), 1);
                } else if (failure == 3) {
                    auto exported = stream(writer);
                    ++exported.stats.payload_bytes;
                    return exported;
                } else {
                    check(!writer.write_file("engine/state/0.bin", 0, options.quota_bytes + 1, bytes("x"), 1),
                          "a single impossible file was admitted to the drain");
                }
                return rt::DurableExportResult{.state = rt::DurableExportState::Exported,
                    .reason = Reason::None, .stats = {.frontier_tokens = 1, .restored_tokens = 1, .points = 1}};
            }, [&](auto epoch, const auto& commit) { called = true; return publish(epoch, commit); });
            check(!refused.committed() && !called && read(current(temp.path)) == result.generation + "\n",
                  "incomplete, unbounded or inconsistent stream reached pointer publication");
            if (failure == 4) check(refused.reason == Reason::Quota, "declared oversize did not report quota");
        }
        const auto stale = store.save(snapshot(session, "resp-stale"), [](auto& writer) { return stream(writer); },
            [](auto, const auto&) { return rt::DurablePublicationResult{rt::DurableExportState::Stale,
                                                                       Reason::StalePublication}; });
        check(stale.state == rt::DurableExportState::Stale && read(current(temp.path)) == result.generation + "\n",
              "epoch refusal changed prior authority");
    });
}
